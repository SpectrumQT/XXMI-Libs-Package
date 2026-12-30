#include "../vk/shim/VkShimBridge.h"
#include "Bridge.h"
#include "../desktop/RenderDiagnostics.h"

#include <algorithm>
#include <array>
#include <deque>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <wrl/client.h>

#include "DeviceRemoved.h"
#include "Dx12CommandList.h"
#include "Dx12CommandQueue.h"
#include "Dx12Device.h"
#include "Dx12GpuTiming.h"
#include "DrawPath.h"
#include "ShimContext.h"
#include "ShimDevice.h"
#include "ShimPipeline.h"
#include "HashDump.h"
#include "PipelineRegistry.h"
#include "FrameDriver.h"
#include "ResourceTracker.h"

#include "util.h"

#include "../globals.h"
#include "../HackerContext.h"
#include "../HackerDevice.h"
#include "../IniHandler.h"
#include "../profiling.h"

Dx12Shim *dx12_shim;
std::atomic<bool> dx12_unloading;
std::atomic<bool> dx12_d3d11_presented;

// dx12_shim for Dx12IsD3D11Game, which is called without the shim's lock
static std::atomic<bool> shim_created;
static bool reload_host_resources;

bool Dx12IsD3D11Game()
{
	return dx12_d3d11_presented && !shim_created;
}
UINT dx12_shim_epoch = 1;
UINT dx12_shim_view_increment;

static Dx12Shim shim;

struct Allocator {
	ID3D12CommandAllocator *allocator;
	// Of the last submission recorded with it
	UINT64 fence;
};

static std::vector<Allocator> allocators;
static size_t current_allocator;
static ID3D12GraphicsCommandList *shim_list;
static bool list_open;
// Read without the lock by Dx12ShimFlush
static volatile bool list_used;
// Of transitions, recorded to the list in one call before whatever is recorded
// next (Dx12ShimList), or before it is closed
static std::vector<D3D12_RESOURCE_BARRIER> pending_barriers;

static void add_barrier(const D3D12_RESOURCE_BARRIER &barrier);

static ID3D12Resource* barrier_resource(const D3D12_RESOURCE_BARRIER &barrier)
{
	return barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV ? barrier.UAV.pResource : barrier.Transition.pResource;
}

// See Dx12ShimEarlyList
static ID3D12GraphicsCommandList *early_list;
static std::vector<Allocator> early_allocators;
static size_t current_early_allocator;
static bool early_open;
static void (*before_submit)();

static ID3D12Fence *fence;
static UINT64 fence_signalled;
static UINT64 last_shim_signal;
static HANDLE fence_event;
// Mods are off after the first, so there are few
static std::vector<UINT64> discarded;

struct Retired {
	IUnknown *object;
	UINT64 fence;
};
static std::deque<Retired> retired;

// What the lists executed on another queue than ours pinned is held until a
// fence of our own that queue signals says they are done with it
struct ForeignQueue {
	ID3D12CommandQueue *queue;
	ID3D12Fence *fence = nullptr;
	UINT64 signalled = 0;
	std::atomic<bool> gone{false};
	bool owns_queue = false;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> retry_queue;
	ULONGLONG retry_signal_after = 0;
	std::vector<IUnknown*> unsignalled;
	std::deque<Retired> retired;
	// Not referenced, each is in retired with the same value: what its
	// lists use of our resources until it is done with them, see game_uses
	struct Use {
		IUnknown *object;
		UINT64 fence, order;
	};
	std::deque<Use> uses;
	// The value of our own fence it was last made to wait for
	UINT64 waited = 0;
	// Whether the queue is unordered, the frame until which
	// it stays one at least, for how many frames it was made one the last
	// time, and the frame it stopped being one, see UNORDERED_FRAMES
	bool unordered = false;
	UINT unordered_until = 0;
	UINT unordered_frames = 0;
	UINT ordered_since = 0;
};
static std::vector<ForeignQueue*> foreign_queues;
static ForeignQueue* foreign_queue(ID3D12CommandQueue *queue);
static SRWLOCK unordered_queues_lock = SRWLOCK_INIT;
static std::unordered_map<ID3D12CommandQueue*, ForeignQueue*> unordered_queues;
static std::atomic<bool> have_unordered_queues{false};
static void release_retired();
static bool reclaim_foreign_pins(ForeignQueue *foreign);

static std::vector<ShimResource*> touched;

// How many unexecuted lists of the game use each D3D12 resource of ours,
// counting only what Dx12ShimUseOnGameList pinned. An execution on another
// queue than ours counts too until that queue is done with it: what we write
// after handing it the list is not after it for the GPU.
struct GameUses {
	UINT pending;
	UINT foreign;
	bool written;
};
static std::unordered_map<IUnknown*, GameUses> game_uses;

// With the lock held
static void end_game_use(IUnknown *object, UINT GameUses::*kind)
{
	auto found = game_uses.find(object);

	if (found == game_uses.end() || !(found->second.*kind))
		return;
	--(found->second.*kind);
	if (!found->second.pending && !found->second.foreign)
		game_uses.erase(found);
}

static void end_game_uses(const std::vector<IUnknown*> *pins, UINT GameUses::*kind)
{
	for (IUnknown *object : *pins)
		end_game_use(object, kind);
}

bool Dx12DeferredWrites::Contains(ID3D12Resource *resource) const
{
	return std::ranges::contains(renames, resource, &Rename::after);
}

// Pins hold both backings until reset. A later independent overwrite takes
// precedence, even if the old command list is replayed.
void Dx12DeferredWrites::SelectBackings(bool execute)
{
	if (published)
		return;
	for (auto &change : renames) {
		auto *resource = ShimResourceOf(change.owner.Get());
		auto *from = execute ? change.before : change.after;
		auto *to = execute ? change.after : change.before;
		if (resource->resource != from || resource->version != change.version)
			continue;
		auto &spares = resource->spares;
		auto spare = std::ranges::find(spares, to, &ShimResource::Spare::resource);
		if (spare != spares.end()) {
			*spare = {from, GetTickCount64()};
		} else {
			to->AddRef();
			from->Release();
		}
		resource->resource = to;
		resource->game_write_frame = execute ? UINT64(G->frame_no.load()) + 1 : change.prior_frame;
		change.version = ++resource->version;
		for (auto *view : resource->views)
			ShimRecreateView(view);
	}
	published = execute;
}

// The WARP harness exercises the queue Wait failure path through the Release PDB.
__declspec(noinline) void Dx12DeferredWrites::Submit(ID3D12CommandQueue *queue)
{
	Dx12ShimLock();
	bool execute = true;
	for (const auto &dependency : dependencies) {
		auto *source = dependency.fence.Get();
		const auto completed = source->GetCompletedValue();
		if (completed == UINT64_MAX) {
			DesktopDiagnostics::Record(G->frame_no, {"queue", "device_removed", list, nullptr, queue, source, dependency.value, completed});
			execute = false;
			break;
		}
		if (completed >= dependency.value) {
			DesktopDiagnostics::Record(G->frame_no, {"dependency", "completed", list, nullptr, queue, source, dependency.value, completed}, true);
			continue;
		}
		auto writer = std::ranges::find(foreign_queues, source, &ForeignQueue::fence);
		if (writer == foreign_queues.end() || (*writer)->gone || (*writer)->unordered) {
			const char *reason = writer == foreign_queues.end() ? "writer_unknown" : (*writer)->gone ? "writer_gone" : "writer_unordered";
			DesktopDiagnostics::Record(G->frame_no, {"queue", reason, list, writer == foreign_queues.end() ? nullptr : (*writer)->queue,
				queue, source, dependency.value, completed});
			execute = false;
			break;
		}
		auto *producer = (*writer)->queue;
		if (producer == queue) {
			DesktopDiagnostics::Record(G->frame_no, {"dependency", "same_queue", list, producer, queue, source, dependency.value, completed}, true);
			continue;
		}
		if (!Dx12QueueCanWait(queue, source, dependency.value, Dx12WaitIntent::Submit)) {
			execute = false;
			break;
		}
		if (FAILED(Dx12QueueWait(queue, source, dependency.value, producer, list))) {
			execute = false;
			break;
		}
		DesktopDiagnostics::Record(G->frame_no, {"dependency", "wait_submitted", list, producer, queue, source, dependency.value, completed}, true);
		Dx12GpuTimingWaited(queue, source, dependency.value, true);
	}
	DesktopDiagnostics::Record(G->frame_no, {execute ? "dependency" : "queue", execute ? "published" : "rolled_back", list, nullptr, queue}, execute);
	*enabled = execute;
	SelectBackings(execute);
	Dx12ShimUnlock();
}

void Dx12GraphicsCommandList::DiscardWrites()
{
	if (!mDeferredWrites)
		return;
	Dx12ShimLock();
	mDeferredWrites->SelectBackings(false);
	mDeferredWrites.reset();
	Dx12ShimUnlock();
}

static bool game_list_uses(IUnknown *object, const Dx12GraphicsCommandList *list = nullptr,
	ID3D12CommandQueue *reader = nullptr, std::vector<Dx12DeferredWrites::Dependency> *dependencies = nullptr)
{
	auto found = game_uses.find(object);
	if (found == game_uses.end())
		return false;
	if (found->second.pending && (!list || list->mExecuted
	    || found->second.pending > std::count(list->mPins.begin(), list->mPins.end(), object)))
		return true;
	if (!found->second.foreign)
		return false;
	for (ForeignQueue *foreign : foreign_queues) {
		if (!foreign->uses.empty())
			reclaim_foreign_pins(foreign);
		if (!reader && !dependencies)
			continue;
		if (std::find(foreign->unsignalled.begin(), foreign->unsignalled.end(), object) != foreign->unsignalled.end())
			return true;
		const auto &uses = foreign->uses;
		if (uses.empty())
			continue;
		// A wait can cover this resource but precede a later, unrelated submission.
		const bool ordered = !foreign->gone && !foreign->unordered;
		if (reader && ordered && Dx12QueueAfter(reader, foreign->queue, uses.back().order))
			continue;
		auto last = std::find_if(uses.rbegin(), uses.rend(), [object](const auto &use) { return use.object == object; });
		if (last == uses.rend())
			continue;
		if (!ordered)
			return true;
		if (dependencies)
			dependencies->push_back({foreign->fence, last->fence});
		else if (last->order == uses.back().order || !Dx12QueueAfter(reader, foreign->queue, last->order))
			return true;
	}
	if (reader || dependencies)
		return false;
	found = game_uses.find(object);
	return found != game_uses.end() && found->second.foreign;
}

static bool pending_game_write(IUnknown *object, const Dx12GraphicsCommandList *list = nullptr,
	ID3D12CommandQueue *reader = nullptr, std::vector<Dx12DeferredWrites::Dependency> *dependencies = nullptr)
{
	auto found = game_uses.find(object);
	return found != game_uses.end() && found->second.written && game_list_uses(object, list, reader, dependencies);
}

static CRITICAL_SECTION shim_lock;
static INIT_ONCE shim_lock_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK init_shim_lock(PINIT_ONCE once, PVOID parameter, PVOID *context)
{
	// Held for a draw of the game at a time by the threads recording its
	// command lists, which is short enough to wait out without sleeping
	InitializeCriticalSectionAndSpinCount(&shim_lock, 4000);
	return TRUE;
}

// Threads blocked on the lock, see wait_for_value
static volatile LONG shim_lock_waiters;

Dx12LockAcquisition Dx12ShimLock()
{
	InitOnceExecuteOnce(&shim_lock_once, init_shim_lock, NULL, NULL);
	if (TryEnterCriticalSection(&shim_lock))
		return Dx12LockAcquisition::Immediate;
	InterlockedIncrement(&shim_lock_waiters);
	// Only a contended lock is worth the cost of timing it
	if (Profiling::Spike::threshold) {
		Profiling::Spike::Scope spike(Profiling::Spike::LOCK_WAIT, L"the D3D12 shim's");
		EnterCriticalSection(&shim_lock);
	} else {
		EnterCriticalSection(&shim_lock);
	}
	InterlockedDecrement(&shim_lock_waiters);
	return Dx12LockAcquisition::Contended;
}

void Dx12ShimUnlock()
{
	LeaveCriticalSection(&shim_lock);
}

bool Dx12ShimLockHeld()
{
	return shim_lock.OwningThread == (HANDLE)(ULONG_PTR)GetCurrentThreadId();
}

void Dx12ShimNotImplemented(const char *method, bool *reported)
{
	if (*reported)
		return;
	*reported = true;
	if (ShimNative())
		VkLogInfo("*** %s is not implemented on the native Vulkan shim\n", method);
	else
		Dx12LogInfo("*** %s is not implemented on D3D12\n", method);
}

void Dx12LogCloseFailure(ID3D12GraphicsCommandList *list, HRESULT hr)
{
	static std::atomic<unsigned> logged;
	wchar_t name[128] = {};
	UINT size = sizeof(name) - sizeof(wchar_t);

	if (SUCCEEDED(hr) || logged++ >= 100)
		return;
	list->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, name);
	Dx12DumpNote("*** Command list %p '%S' failed to close: 0x%x, executing it removes the device\n", list, name, hr);
}

static void log_debug_message(D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id, const char *description)
{
	static const char *const severities[] = { "corruption", "error", "warning", "info", "message" };
	static SRWLOCK lock = SRWLOCK_INIT;
	static unsigned logged;
	static std::unordered_map<int, unsigned> noted;
	char line[2048];
	bool wanted;

	// A warning repeated every frame would fill the disk, and one kind of
	// them is not to keep the others out. Errors are all kept: the one that
	// removes the device may be of a kind seen many times before it.
	AcquireSRWLockExclusive(&lock);
	if (severity <= D3D12_MESSAGE_SEVERITY_ERROR)
		wanted = true;
	else if (severity == D3D12_MESSAGE_SEVERITY_WARNING)
		wanted = noted[id]++ < 8;
	else
		wanted = logged++ < 1000;
	ReleaseSRWLockExclusive(&lock);
	if (!wanted)
		return;

	if (severity > D3D12_MESSAGE_SEVERITY_WARNING) {
		Dx12LogInfo("debug layer %s %d: %s\n", severities[min(severity, 4)], id, description);
		return;
	}
	if (_snprintf_s(line, _TRUNCATE, "*** debug layer %s %d: %s\n", severities[min(severity, 4)], id, description) < 0)
		line[sizeof(line) - 2] = '\n';
	Dx12LogInfo("%s", line);
	// The log may be off where the report is on. The thread may be one
	// writing the report, which takes the call to the debug layer.
	Dx12DumpReportLineIfFree(line);
}

static void __stdcall debug_message_callback(D3D12_MESSAGE_CATEGORY category, D3D12_MESSAGE_SEVERITY severity,
		D3D12_MESSAGE_ID id, LPCSTR description, void *context)
{
	log_debug_message(severity, id, description);
}

void Dx12LogDebugMessages()
{
	static bool said, callback;
	ID3D12InfoQueue *queue;
	ID3D12InfoQueue1 *queue1;
	D3D12_MESSAGE *message;
	std::vector<BYTE> storage;
	UINT64 count, i;
	SIZE_T length;
	DWORD cookie;

	if (!G->dx12_debug_layer)
		return;
	if (FAILED(shim.device->QueryInterface(IID_PPV_ARGS(&queue)))) {
		if (!said)
			Dx12DumpNote("*** dx12_debug_layer: the device has no debug layer, which comes with the Graphics Tools optional feature of Windows\n");
		said = true;
		return;
	}

	count = queue->GetNumStoredMessages();
	if (!said) {
		said = true;
		// What the queue holds from before is still taken from it below
		if (SUCCEEDED(queue->QueryInterface(IID_PPV_ARGS(&queue1)))) {
			callback = SUCCEEDED(queue1->RegisterMessageCallback(debug_message_callback,
					D3D12_MESSAGE_CALLBACK_FLAG_NONE, NULL, &cookie));
			queue1->Release();
		}
		Dx12DumpNote("dx12_debug_layer: the debug layer is on, its errors and warnings follow %s\n",
				callback ? "as each call is made" : "at each present");
	} else if (callback) {
		count = 0;
	}

	for (i = 0; i < count; i++) {
		length = 0;
		queue->GetMessage(i, NULL, &length);
		storage.resize(length);
		message = (D3D12_MESSAGE*)storage.data();
		if (SUCCEEDED(queue->GetMessage(i, message, &length)))
			log_debug_message(message->Severity, message->ID, message->pDescription);
	}
	queue->ClearStoredMessages();
	queue->Release();
}

// -----------------------------------------------------------------------------
// Upload memory

const UINT64 UPLOAD_PAGE_SIZE = 4 << 20;
// Pages the GPU is still reading are kept whatever their number, as letting
// go of them frees nothing until it is done. Of those it is done with, the
// ones beyond UPLOAD_PAGES_KEPT go once unused for UPLOAD_PAGE_IDLE_MS, so a
// frame uploading more than the kept pages hold takes the pages of the frames
// before it instead of making new ones.
const size_t UPLOAD_PAGES_KEPT = 8;
const ULONGLONG UPLOAD_PAGE_IDLE_MS = 1000;

struct UploadPage {
	ID3D12Resource *buffer;
	BYTE *cpu;
	UINT64 va;
	UINT64 used;
	UINT64 fence;
	// Of a big one, see upload_big_idle, and when it was last retired
	UINT64 capacity;
	ULONGLONG retired_time;
};
static std::vector<UploadPage> upload_active;
static std::vector<UploadPage> upload_idle;
// Large uploads share page tails within a submission. Keep completed pages
// for bursts of characters switched in a menu: creating an upload buffer
// can block on residency for tens of milliseconds.
const UINT64 UPLOAD_BIG_KEPT = 512 << 20;
const ULONGLONG UPLOAD_BIG_IDLE_MS = 15000;
// Big ones are this much apart in size: rounding up to powers of two made
// 128 MB of a 100 MB texture
const UINT64 UPLOAD_BIG_STEP = 16 << 20;
static std::vector<UploadPage> upload_big_active;
static std::vector<UploadPage> upload_big_idle;
static UINT64 upload_big_idle_bytes;
static std::atomic<bool> upload_not_zeroed_refused;

// not_zeroed only for a buffer whose every byte the GPU reads is written
// first, which the copies out of a big upload buffer are
static bool create_upload_buffer(UINT64 size, UploadPage *page, bool not_zeroed = false)
{
	D3D12_HEAP_PROPERTIES heap = {};
	D3D12_RESOURCE_DESC desc = {};
	D3D12_RANGE no_read = {};
	HRESULT hr = E_FAIL;

	heap.Type = D3D12_HEAP_TYPE_UPLOAD;
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = size;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

	*page = {};
	Profiling::Spike::Scope spike(Profiling::Spike::DX12_UPLOAD_PAGE, L"upload page", size);
	spike.add_bytes(size);

	// Saves the clearing of the memory. Windows before 10 2004 refuses the
	// flag.
	if (not_zeroed && !upload_not_zeroed_refused.load(std::memory_order_relaxed)) {
		hr = shim.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &desc,
			D3D12_RESOURCE_STATE_GENERIC_READ, NULL, IID_PPV_ARGS(&page->buffer));
		if (FAILED(hr))
			upload_not_zeroed_refused.store(true, std::memory_order_relaxed);
	}
	if (FAILED(hr) && FAILED(shim.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_GENERIC_READ, NULL, IID_PPV_ARGS(&page->buffer)))) {
		Dx12LogInfo("*** Failed to create a %llu byte upload buffer\n", size);
		return false;
	}
	if (FAILED(page->buffer->Map(0, &no_read, (void**)&page->cpu))) {
		page->buffer->Release();
		return false;
	}
	page->va = page->buffer->GetGPUVirtualAddress();
	return true;
}

UINT64 Dx12ShimZeroConstantBufferAddress()
{
	// Root CBVs require a valid GPU address even when the D3D11 slot is unbound.
	static Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
	if (!buffer) {
		constexpr UINT size = D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
		UploadPage page;
		if (!create_upload_buffer(size, &page))
			return 0;
		memset(page.cpu, 0, size);
		page.buffer->Unmap(0, nullptr);
		buffer.Attach(page.buffer);
	}
	return buffer->GetGPUVirtualAddress();
}

BYTE* Dx12ShimUpload(UINT64 size, UINT64 alignment, ID3D12Resource **buffer, UINT64 *offset, UINT64 *va)
{
	const bool big = size > UPLOAD_PAGE_SIZE / 4;
	auto &active = big ? upload_big_active : upload_active;
	auto &idle = big ? upload_big_idle : upload_idle;
	UploadPage *page = nullptr;
	UINT64 start = 0;

	for (auto it = active.rbegin(); it != active.rend(); ++it) {
		const UINT64 aligned = (it->used + alignment - 1) & ~(alignment - 1);
		if (aligned <= it->capacity && size <= it->capacity - aligned) {
			page = &*it;
			start = aligned;
			break;
		}
		if (!big)
			break;
	}

	if (!page) {
		const UINT64 completed = fence->GetCompletedValue();
		auto best = idle.end();
		for (auto it = idle.begin(); it != idle.end(); ++it) {
			if (it->fence <= completed && it->capacity >= size
					&& (best == idle.end() || it->capacity < best->capacity)) {
				best = it;
				if (!big || it->capacity == size)
					break;
			}
		}
		if (best != idle.end()) {
			if (big)
				upload_big_idle_bytes -= best->capacity;
			active.push_back(*best);
			idle.erase(best);
		} else {
			UINT64 capacity = UPLOAD_PAGE_SIZE;
			while (capacity < size && capacity < UPLOAD_BIG_STEP)
				capacity *= 2;
			if (capacity < size)
				capacity = (size + UPLOAD_BIG_STEP - 1) / UPLOAD_BIG_STEP * UPLOAD_BIG_STEP;
			UploadPage fresh;
			if (!create_upload_buffer(capacity, &fresh, big))
				return NULL;
			fresh.capacity = capacity;
			active.push_back(fresh);
			if (!big)
				InterlockedIncrement64(&dx12_stats.upload_pages_created);
		}
		page = &active.back();
	}

	page->used = start + size;
	if (buffer)
		*buffer = page->buffer;
	if (offset)
		*offset = start;
	if (va)
		*va = page->va + start;
	return page->cpu + start;
}

// Also called at every present, as nothing may be submitted for a while
static void release_idle_upload_buffers(UINT64 completed, ULONGLONG now)
{
	// Over UPLOAD_BIG_KEPT, the oldest go first
	for (size_t i = 0; i < upload_big_idle.size(); ) {
		UploadPage &page = upload_big_idle[i];
		if (page.fence > completed || (upload_big_idle_bytes <= UPLOAD_BIG_KEPT
				&& now - page.retired_time < UPLOAD_BIG_IDLE_MS)) {
			i++;
			continue;
		}
		upload_big_idle_bytes -= page.capacity;
		page.buffer->Release();
		upload_big_idle.erase(upload_big_idle.begin() + i);
	}
}

// At every submission, and at present for when none follows a burst of uploads
static void release_idle_upload_pages(UINT64 completed, ULONGLONG now)
{
	size_t i, done;

	if (upload_idle.size() <= UPLOAD_PAGES_KEPT)
		return;
	done = (size_t)std::count_if(upload_idle.begin(), upload_idle.end(), [=](const UploadPage &page) { return page.fence <= completed; });
	for (i = upload_idle.size(); i-- > 0 && done > UPLOAD_PAGES_KEPT;) {
		if (upload_idle[i].fence > completed || now - upload_idle[i].retired_time < UPLOAD_PAGE_IDLE_MS)
			continue;
		upload_idle[i].buffer->Release();
		upload_idle.erase(upload_idle.begin() + i);
		done--;
		InterlockedIncrement64(&dx12_stats.upload_pages_released);
	}
}

static void retire_upload_pages()
{
	UINT64 completed = fence->GetCompletedValue();
	ULONGLONG now = GetTickCount64();
	size_t i, keep = 0;

	// Keep filling the last page where this submission left off, or every
	// submission with something small to upload would take a page of its
	// own. It gets the fence value of the last submission that used it
	// when it is retired.
	if (!upload_active.empty() && upload_active.back().used < UPLOAD_PAGE_SIZE)
		keep = 1;

	for (i = 0; i + keep < upload_active.size(); i++) {
		upload_active[i].fence = fence_signalled;
		upload_active[i].retired_time = now;
		upload_idle.push_back(upload_active[i]);
	}
	upload_active.erase(upload_active.begin(), upload_active.end() - keep);

	for (UploadPage &page : upload_big_active) {
		page.fence = fence_signalled;
		page.retired_time = now;
		upload_big_idle.push_back(page);
		upload_big_idle_bytes += page.capacity;
	}
	upload_big_active.clear();
	release_idle_upload_buffers(completed, now);
	release_idle_upload_pages(completed, now);
}

// -----------------------------------------------------------------------------
// Descriptors shaders can use

const UINT VIEW_PAGE_SIZE = 4096;
const UINT SAMPLER_PAGE_SIZE = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;

struct DescriptorPage {
	ID3D12DescriptorHeap *heap;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu;
	D3D12_GPU_DESCRIPTOR_HANDLE gpu;
	UINT used;
	UINT64 fence;
};

struct DescriptorPages {
	D3D12_DESCRIPTOR_HEAP_TYPE type;
	UINT size;
	UINT increment;
	// heap is NULL until the first allocation
	DescriptorPage current;
	std::vector<DescriptorPage> idle;
	UINT64 generation;
};
static DescriptorPages view_pages = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, VIEW_PAGE_SIZE };
static DescriptorPages sampler_pages = { D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, SAMPLER_PAGE_SIZE };

using SamplerTableKey = std::pair<UINT, std::array<SIZE_T, SHIM_SAMPLER_SLOTS>>;
static std::map<SamplerTableKey, UINT> sampler_tables;
static ID3D12DescriptorHeap *bound_view_heap;
static ID3D12DescriptorHeap *bound_sampler_heap;
static ID3D12RootSignature *bound_compute_signature;
static ID3D12PipelineState *bound_pipeline;

static bool next_descriptor_page(DescriptorPages *pages)
{
	UINT64 completed = fence->GetCompletedValue();
	D3D12_DESCRIPTOR_HEAP_DESC desc = {};
	DescriptorPage page = {};
	size_t i;

	pages->generation++;

	if (pages->current.heap) {
		pages->current.fence = Dx12ShimPendingFence();
		pages->idle.push_back(pages->current);
		pages->current = {};
	}

	for (i = 0; i < pages->idle.size(); i++) {
		if (pages->idle[i].fence <= completed) {
			pages->current = pages->idle[i];
			pages->current.used = 0;
			pages->idle.erase(pages->idle.begin() + i);
			return true;
		}
	}

	desc.Type = pages->type;
	desc.NumDescriptors = pages->size;
	desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	if (FAILED(shim.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&page.heap)))) {
		Dx12LogInfo("*** Failed to create a shader visible descriptor heap of type %d\n", pages->type);
		return false;
	}
	page.cpu = page.heap->GetCPUDescriptorHandleForHeapStart();
	page.gpu = page.heap->GetGPUDescriptorHandleForHeapStart();
	pages->current = page;
	return true;
}

static bool reserve_descriptors(DescriptorPages *pages, UINT count)
{
	if (pages->current.heap && pages->current.used + count <= pages->size)
		return true;
	return count <= pages->size && next_descriptor_page(pages);
}

D3D12_CPU_DESCRIPTOR_HANDLE Dx12ShimAllocViews(UINT count, D3D12_GPU_DESCRIPTOR_HANDLE *gpu)
{
	D3D12_CPU_DESCRIPTOR_HANDLE cpu = {};

	*gpu = {};
	if (!reserve_descriptors(&view_pages, count))
		return cpu;

	cpu.ptr = view_pages.current.cpu.ptr + (SIZE_T)view_pages.current.used * view_pages.increment;
	gpu->ptr = view_pages.current.gpu.ptr + (UINT64)view_pages.current.used * view_pages.increment;
	view_pages.current.used += count;
	return cpu;
}

UINT64 Dx12ShimViewHeapGeneration()
{
	return view_pages.generation;
}

bool Dx12ShimReserveSamplers(UINT count)
{
	ID3D12DescriptorHeap *heap = sampler_pages.current.heap;

	bool reserved = !count || reserve_descriptors(&sampler_pages, count);
	if (sampler_pages.current.heap != heap)
		sampler_tables.clear();
	return reserved;
}

D3D12_GPU_DESCRIPTOR_HANDLE Dx12ShimSamplerTable(const D3D12_CPU_DESCRIPTOR_HANDLE *samplers, UINT count)
{
	DescriptorPage *page = &sampler_pages.current;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu;
	D3D12_GPU_DESCRIPTOR_HANDLE gpu = {};
	SamplerTableKey key = {count, {}};
	UINT i, start;

	if (!page->heap || count > key.second.size() || page->used + count > sampler_pages.size)
		return gpu;

	for (i = 0; i < count; i++)
		key.second[i] = samplers[i].ptr;

	auto found = sampler_tables.find(key);
	if (found != sampler_tables.end()) {
		start = found->second;
	} else {
		start = page->used;
		page->used += count;
		cpu.ptr = page->cpu.ptr + (SIZE_T)start * sampler_pages.increment;
		shim.device->CopyDescriptors(1, &cpu, &count, count, samplers, NULL, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
		sampler_tables.emplace(key, start);
	}

	gpu.ptr = page->gpu.ptr + (UINT64)start * sampler_pages.increment;
	return gpu;
}

void Dx12ShimBindHeaps()
{
	ID3D12DescriptorHeap *heaps[2];
	UINT count = 0;

	if (view_pages.current.heap == bound_view_heap && sampler_pages.current.heap == bound_sampler_heap)
		return;

	bound_view_heap = view_pages.current.heap;
	bound_sampler_heap = sampler_pages.current.heap;
	if (bound_view_heap)
		heaps[count++] = bound_view_heap;
	if (bound_sampler_heap)
		heaps[count++] = bound_sampler_heap;
	if (count)
		Dx12ShimList()->SetDescriptorHeaps(count, heaps);
}

// -----------------------------------------------------------------------------
// Descriptors of views and samplers

struct DescriptorPool {
	UINT chunk;
	UINT increment;
	std::vector<ID3D12DescriptorHeap*> heaps;
	std::vector<SIZE_T> free;
};
static DescriptorPool pools[D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES] = { { 4096 }, { 256 }, { 256 }, { 64 } };

D3D12_CPU_DESCRIPTOR_HANDLE Dx12ShimAllocDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE type)
{
	DescriptorPool *pool = &pools[type];
	D3D12_DESCRIPTOR_HEAP_DESC desc = {};
	D3D12_CPU_DESCRIPTOR_HANDLE handle = {};
	ID3D12DescriptorHeap *heap;
	SIZE_T start;
	UINT i;

	if (pool->free.empty()) {
		desc.Type = type;
		desc.NumDescriptors = pool->chunk;
		if (FAILED(shim.device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)))) {
			Dx12LogInfo("*** Failed to create a descriptor heap of type %d\n", type);
			return handle;
		}
		pool->heaps.push_back(heap);
		start = heap->GetCPUDescriptorHandleForHeapStart().ptr;
		for (i = pool->chunk; i-- > 0;)
			pool->free.push_back(start + (SIZE_T)i * pool->increment);
	}

	handle.ptr = pool->free.back();
	pool->free.pop_back();
	return handle;
}

void Dx12ShimFreeDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE type, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
	if (!handle.ptr)
		return;

	pools[type].free.push_back(handle.ptr);
	// The next sampler to get this descriptor must not be taken for the
	// one that had it
	if (type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
		sampler_tables.clear();
}

// -----------------------------------------------------------------------------
// Resource states

const D3D12_RESOURCE_STATES READ_STATES = D3D12_RESOURCE_STATE_GENERIC_READ
	| D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_RESOLVE_SOURCE;

static bool read_only(D3D12_RESOURCE_STATES state)
{
	return state && !(state & ~READ_STATES);
}

bool ShimPrepareAccess(ShimResource *resource, bool write, bool overwrite, bool *retry)
{
	if (resource->write_pending && !ShimFlushWrite(resource)) {
		if (retry)
			*retry = true;
		return false;
	}
	// What is about to be written is in use by lists of the game that
	// were recorded before and will be executed after: they keep it as it
	// is, see Bridge.h
	if (!ShimNative() && write && !resource->foreign && game_list_uses(resource->resource)
	    && !ShimRenameResource(resource, !overwrite)) {
		if (retry)
			*retry = true;
		return false;
	}
	if (write)
		resource->version++;
	return true;
}

// The states D3D12 promotes a resource to out of the common state on its first
// use in an ExecuteCommandLists, without a barrier. Depth states are left out
// of both, and a texture without simultaneous access only goes to these.
const D3D12_RESOURCE_STATES BUFFER_PROMOTION_STATES = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER
	| D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS
	| D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE
	| D3D12_RESOURCE_STATE_STREAM_OUT | D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_COPY_DEST
	| D3D12_RESOURCE_STATE_COPY_SOURCE | D3D12_RESOURCE_STATE_RESOLVE_DEST | D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
const D3D12_RESOURCE_STATES TEXTURE_PROMOTION_STATES = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
	| D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_COPY_SOURCE;

static bool is_buffer(const ShimResource *resource)
{
	return resource->dimension == D3D11_RESOURCE_DIMENSION_BUFFER;
}

// Whether the barrier from before to state can be left to promotion: from the
// common state, or from read states promotion took the resource to, to more
// read states. Only for resources the end of the submission returns to the
// common state (touched), as the next one takes them to start there. Not for
// depth-stencil textures, which the D3D12 documentation says are never
// promoted.
static bool promotes(const ShimResource *resource, UINT index, D3D12_RESOURCE_STATES before,
		D3D12_RESOURCE_STATES state)
{
	if (index != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || resource->foreign
	    || resource->touched_epoch != dx12_shim_epoch)
		return false;
	if (!is_buffer(resource) && (resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
		return false;
	if (state & ~(is_buffer(resource) ? BUFFER_PROMOTION_STATES : TEXTURE_PROMOTION_STATES))
		return false;
	return before == D3D12_RESOURCE_STATE_COMMON
		|| (resource->promoted && read_only(before) && read_only(state));
}

// Whether the resource is back in the common state once the GPU has executed
// the submission: a buffer whatever took it out of it, a texture only if
// promotion alone took it to read states
static bool decays(const ShimResource *resource)
{
	if (!resource->subresource_states.empty())
		return false;
	return is_buffer(resource) || (resource->promoted && read_only(resource->state));
}

static bool prepare_transition(ShimResource *resource, bool write, bool overwrite, bool *retry = nullptr,
		bool on_game_list = false)
{
	if (resource->present_queue && resource->present_queue != shim.queue)
		return false;
	// Outside the present pass the game may have the buffer in any state,
	// and nothing puts back what we leave it in before it is presented
	if (resource->present_queue && !Dx12ShimPresentBufferUsable(resource)) {
		static bool reported;
		if (!reported) {
			reported = true;
			Dx12LogInfo("*** On D3D12 only the [Present] command lists can use a swap chain buffer, and only the one being presented; other uses are ignored\n");
		}
		return false;
	}
	if (!resource->resource || !Dx12ShimUseResource(resource)
	    || (!resource->deferred_writes.empty() && !ShimApplyDeferredWrites(resource))) {
		if (retry)
			*retry = ShimNotReady(resource);
		return false;
	}
	// A shim command would execute before a game list that is still
	// recording its writes, even when both lists use the same queue.
	if (!on_game_list && !(write && overwrite) && pending_game_write(resource->resource)) {
		if (retry)
			*retry = true;
		return false;
	}

	if (!ShimPrepareAccess(resource, write, overwrite, retry))
		return false;

	if ((!resource->foreign || resource->present_queue) && resource->touched_epoch != dx12_shim_epoch) {
		resource->touched_epoch = dx12_shim_epoch;
		if (resource->present_queue)
			Dx12ShimDeferRelease(resource->resource);
		else
			touched.push_back(resource);
	}
	return true;
}

static void uav_barrier(ShimResource *resource)
{
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barrier.UAV.pResource = resource->resource;
	add_barrier(barrier);
}

static bool transition_state(ShimResource *resource, UINT index, D3D12_RESOURCE_STATES &before,
		D3D12_RESOURCE_STATES state)
{
	D3D12_RESOURCE_BARRIER barrier = {};

	if (read_only(before) && read_only(state))
		state |= before;
	if (before == state)
		return state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	if (promotes(resource, index, before, state)) {
		resource->promoted = true;
		before = state;
		return false;
	}

	resource->promoted = false;
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = resource->resource;
	barrier.Transition.Subresource = index;
	barrier.Transition.StateBefore = before;
	barrier.Transition.StateAfter = state;
	add_barrier(barrier);
	before = state;
	return false;
}

void Dx12ShimSetState(ShimResource *resource, D3D12_RESOURCE_STATES state)
{
	auto &states = resource->subresource_states;
	bool uav = false;
	if (states.empty()) {
		uav = transition_state(resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, resource->state, state);
	} else {
		for (UINT i = 0; i < states.size(); i++)
			uav |= transition_state(resource, i, states[i], state);
		if (std::all_of(states.begin(), states.end(), [&](auto entry) { return entry == states.front(); })) {
			resource->state = states.front();
			states.clear();
		}
	}
	if (uav)
		uav_barrier(resource);
}

static UINT texture_plane_size(const ShimResource *resource)
{
	return resource->desc.MipLevels * ShimTextureArraySize(resource->desc);
}

static void split_states(ShimResource *resource, UINT count)
{
	if (resource->subresource_states.empty())
		resource->subresource_states.assign(count, resource->state);
}

bool Dx12ShimTransition(ShimResource *resource, D3D12_RESOURCE_STATES state, bool overwrite)
{
	if (!prepare_transition(resource, !!(state & ~READ_STATES), overwrite))
		return false;
	Dx12ShimSetState(resource, state);
	return true;
}

bool Dx12ShimTransitionSubresource(ShimResource *resource, UINT subresource, D3D12_RESOURCE_STATES state, bool overwrite)
{
	UINT count = texture_plane_size(resource) * ShimPlaneCount(resource);
	if (subresource >= count)
		return false;
	if (count == 1)
		return Dx12ShimTransition(resource, state, overwrite);
	if (!prepare_transition(resource, !!(state & ~READ_STATES), false))
		return false;
	split_states(resource, count);
	if (transition_state(resource, subresource, resource->subresource_states[subresource], state))
		uav_barrier(resource);
	return true;
}

static void transition_view(ShimResource *resource, const ShimView::Range &range, UINT planes, D3D12_RESOURCE_STATES state)
{
	UINT plane_size = texture_plane_size(resource);
	UINT plane_count = ShimPlaneCount(resource);
	if (range.mips * range.slices == plane_size && planes == (1u << plane_count) - 1) {
		Dx12ShimSetState(resource, state);
		return;
	}
	split_states(resource, plane_size * plane_count);
	bool uav = false;
	for (UINT plane = 0; plane < plane_count; plane++) {
		if (!(planes & (1u << plane)))
			continue;
		for (UINT slice = range.slice; slice < range.slice + range.slices; slice++) {
			for (UINT mip = range.mip; mip < range.mip + range.mips; mip++) {
				UINT index = plane * plane_size + slice * resource->desc.MipLevels + mip;
				uav |= transition_state(resource, index, resource->subresource_states[index], state);
			}
		}
	}
	if (uav)
		uav_barrier(resource);
}

bool Dx12ShimTransitionView(const ShimView *view, D3D12_RESOURCE_STATES state, UINT planes, bool *retry)
{
	ShimResource *resource = view->resource;
	planes &= view->range.planes;
	if (!planes || !view->range.mips || !view->range.slices)
		return false;
	if (!prepare_transition(resource, !!(state & ~READ_STATES), false, retry))
		return false;
	if (resource->dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
		Dx12ShimSetState(resource, state);
	else
		transition_view(resource, view->range, planes, state);
	return true;
}

bool Dx12ShimTransitionDepthStencil(const ShimView *view)
{
	UINT writable = view->range.planes & ~view->read_only_planes;
	if (!view->read_only_planes)
		return Dx12ShimTransitionView(view, D3D12_RESOURCE_STATE_DEPTH_WRITE);
	if (!writable)
		return Dx12ShimTransitionView(view, D3D12_RESOURCE_STATE_DEPTH_READ);
	if (!Dx12ShimTransitionView(view, D3D12_RESOURCE_STATE_DEPTH_WRITE, writable))
		return false;
	transition_view(view->resource, view->range, view->read_only_planes, D3D12_RESOURCE_STATE_DEPTH_READ);
	return true;
}

void Dx12ShimForgetResource(ShimResource *resource)
{
	size_t i;

	for (i = 0; i < touched.size(); i++) {
		if (touched[i] == resource) {
			touched.erase(touched.begin() + i);
			return;
		}
	}
}

// -----------------------------------------------------------------------------
// Residency

// Smaller resources are not worth the time it takes to make them resident
const UINT64 EVICTED_BYTES_MIN = 1 << 20;
const ULONGLONG EVICT_INTERVAL_MS = 1000;

static std::vector<ShimResource*> residents;
// GetTickCount64 at the last present, for Dx12ShimUseResource
static ULONGLONG present_time;
static ULONGLONG evicted_time;
// Counts the presents, and the one after which making a resource resident
// again last failed
static UINT presents = 1, failed_present;

void Dx12ShimTrackResidency(ShimResource *resource, bool tracked)
{
	if (ShimNative())
		return;
	if (tracked) {
		resource->residency_index = residents.size();
		resource->used_time = present_time;
		residents.push_back(resource);
		return;
	}

	residents.back()->residency_index = resource->residency_index;
	residents[resource->residency_index] = residents.back();
	residents.pop_back();
	if (resource->evicted) {
		resource->evicted = false;
		dx12_memory.evicted--;
		dx12_memory.evicted_bytes -= resource->allocated;
	}
}

bool Dx12ShimProcessMemory(DXGI_QUERY_VIDEO_MEMORY_INFO *info)
{
	if (ShimNative())
		return false;
	static IDXGIAdapter3 *adapter;
	static bool failed;
	IDXGIFactory4 *factory;

	if (!adapter && !failed) {
		failed = true;
		if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
			failed = FAILED(factory->EnumAdapterByLuid(shim.device->GetAdapterLuid(), IID_PPV_ARGS(&adapter)));
			factory->Release();
		}
	}
	return adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, info));
}

static void describe_resource(char *text, size_t size, const ShimResource *resource)
{
	if (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
		sprintf_s(text, size, "a buffer of the mods, %llu bytes%s", resource->desc.Width,
			resource->evicted ? ", evicted" : "");
	else
		sprintf_s(text, size, "a texture of the mods, %llu x %u, %u mips, format %d%s", resource->desc.Width,
			resource->desc.Height, resource->desc.MipLevels, resource->desc.Format,
			resource->evicted ? ", evicted" : "");
}

static bool buffer_at(ID3D12Resource *buffer, UINT64 va)
{
	UINT64 start = buffer->GetGPUVirtualAddress();

	return start && va >= start && va < start + buffer->GetDesc().Width;
}

void Dx12ShimNoteFault(UINT64 va, const std::vector<const void*> &objects, void (*note)(const char *format, ...))
{
	const std::vector<UploadPage> *pages[] = { &upload_active, &upload_idle, &upload_big_active, &upload_big_idle };
	char text[256];
	UINT found = 0;
	bool locked = false;

	// Called on a thread of its own once the device is gone. Whoever has
	// the lock may be waiting for the GPU, which the removal ends.
	InitOnceExecuteOnce(&shim_lock_once, init_shim_lock, NULL, NULL);
	for (int waited = 0; waited < 2000 && !(locked = TryEnterCriticalSection(&shim_lock)); waited += 10)
		Sleep(10);
	if (!locked) {
		note("    what of the mods is there is not known: the lock of the D3D12 shim stayed taken\n");
		return;
	}

	for (const ShimResource *resource : residents) {
		if (!resource->resource)
			continue;
		if (std::find(objects.begin(), objects.end(), resource->resource) != objects.end()) {
			describe_resource(text, sizeof(text), resource);
			note("    among the allocations there: %p, %s\n", resource->resource, text);
			found++;
		}
		if (resource->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
			continue;
		if (buffer_at(resource->resource, va)) {
			describe_resource(text, sizeof(text), resource);
			note("    at the address: %p, %s\n", resource->resource, text);
			found++;
		}
		for (const ShimResource::Spare &spare : resource->spares) {
			if (buffer_at(spare.resource, va)) {
				describe_resource(text, sizeof(text), resource);
				note("    at the address: %p, a resource kept for renaming %s\n", spare.resource, text);
				found++;
			}
		}
	}
	for (const std::vector<UploadPage> *list : pages) {
		for (const UploadPage &page : *list) {
			if (buffer_at(page.buffer, va)) {
				note("    at the address: %p, an upload buffer of the mods\n", page.buffer);
				found++;
			}
		}
	}
	if (!found)
		note("    nothing of the mods there\n");
	LeaveCriticalSection(&shim_lock);
}

// Nothing recorded or executed, or yet to be, uses it: none of our
// submissions since the GPU finished the last that did, nothing recorded on
// our list since (touched in this epoch is not enough: the fence also moves
// on for the game's lists while ours stays empty), and no list of the game,
// which keeps a reference until it has been executed (Dx12ShimPin), as does
// whatever else is yet to use it
static bool resource_idle(ShimResource *resource, ULONGLONG idle_since)
{
	if (resource->evicted || resource->foreign || !resource->resource || resource->allocated < EVICTED_BYTES_MIN
	    || resource->used_time > idle_since || !Dx12ShimFenceReached(resource->used_fence)
	    || (resource->touched_epoch == dx12_shim_epoch
		&& (list_used || !resource->subresource_states.empty() || resource->state != D3D12_RESOURCE_STATE_COMMON)))
		return false;
	resource->resource->AddRef();
	return resource->resource->Release() == 1;
}

// Evicts the resources idle since then, oldest first, until that many bytes
// are freed. Whether any was.
static bool evict(UINT64 bytes, ULONGLONG idle_since, bool emergency = false)
{
	std::vector<std::pair<ULONGLONG, ShimResource*>> idle;
	std::vector<ID3D12Pageable*> pageables;
	UINT64 freed = 0;

	for (ShimResource *resource : residents) {
		if (!emergency && resource->restored_time && present_time - resource->restored_time < 60000)
			continue;
		if (resource_idle(resource, idle_since))
			idle.push_back({ resource->used_time, resource });
	}
	std::sort(idle.begin(), idle.end());
	for (auto &entry : idle) {
		if (freed >= bytes)
			break;
		pageables.push_back(entry.second->resource);
		freed += entry.second->allocated;
	}
	if (pageables.empty() || FAILED(shim.device->Evict((UINT)pageables.size(), pageables.data())))
		return false;
	for (size_t i = 0; i < pageables.size(); ++i) {
		ShimResource *resource = idle[i].second;
		// Its transition to the common state at the next submission
		// has nothing to do, and would make it resident again
		if (resource->touched_epoch == dx12_shim_epoch) {
			Dx12ShimForgetResource(resource);
			resource->touched_epoch = 0;
		}
		resource->evicted = true;
	}
	dx12_memory.evicted += (LONG)pageables.size();
	dx12_memory.evicted_bytes += freed;
	dx12_memory.evictions += (LONG)pageables.size();
	dx12_memory.eviction_bytes += freed;
	return true;
}

static void evict_idle()
{
	DXGI_QUERY_VIDEO_MEMORY_INFO memory;
	ULONGLONG idle_ms = (ULONGLONG)G->dx12_evict_idle_seconds * 1000;
	UINT64 limit;

	if (present_time - evicted_time < EVICT_INTERVAL_MS)
		return;
	evicted_time = present_time;
	if (!G->dx12_evict_idle)
		return;
	if (!Dx12ShimProcessMemory(&memory) || !memory.Budget)
		return;
	limit = memory.Budget / 100 * G->dx12_evict_budget_percent;
	if (memory.CurrentUsage > limit && present_time >= idle_ms) {
		const UINT64 headroom = std::min<UINT64>(memory.Budget / 50, limit / 10);
		evict(std::min<UINT64>(memory.CurrentUsage - limit + headroom, 128ull << 20), present_time - idle_ms);
	}
}

// CreateCommittedResource waits on the CPU until what it made is resident,
// a millisecond or two for a texture of a few tens of MB, and so does
// MakeResident for an evicted one. Instead a resource of a mod is made
// resident on the GPU's time, and a queue about to execute what uses resources
// of the mods waits there for the last that was asked for. NULL where that
// cannot be done:
static ID3D12Device3 *residency_device;
static ID3D12Fence *residency_fence;
static std::mutex residency_lock;
static std::atomic<UINT64> residency_asked;

static HRESULT enqueue_make_resident(ID3D12Pageable *pageable, Dx12ResourceCreationTiming *timing = nullptr,
		D3D12_RESIDENCY_FLAGS flags = D3D12_RESIDENCY_FLAG_NONE)
{
	LARGE_INTEGER start, acquired, end;

	if (timing)
		QueryPerformanceCounter(&start);
	// The fence is signalled in the order of the values
	std::lock_guard<std::mutex> lock(residency_lock);
	if (timing)
		QueryPerformanceCounter(&acquired);
	UINT64 value = residency_asked + 1;
	HRESULT hr = residency_device->EnqueueMakeResident(flags, 1, &pageable, residency_fence, value);
	if (timing) {
		QueryPerformanceCounter(&end);
		timing->residency_lock_ticks += acquired.QuadPart - start.QuadPart;
		timing->residency_request_ticks += end.QuadPart - acquired.QuadPart;
		timing->residency_requested = true;
	}

	if (SUCCEEDED(hr))
		residency_asked = value;
	return hr;
}

static void residency_init()
{
	if (FAILED(shim.device->QueryInterface(IID_PPV_ARGS(&residency_device))))
		return;
	if (FAILED(shim.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&residency_fence)))) {
		residency_device->Release();
		residency_device = NULL;
	}
}

static HRESULT create_committed_default_resource(const D3D12_HEAP_PROPERTIES &heap, D3D12_HEAP_FLAGS flags,
		const D3D12_RESOURCE_DESC *desc, ID3D12Resource **resource, Dx12ResourceCreationTiming *timing)
{
	LARGE_INTEGER start, end;

	if (timing)
		QueryPerformanceCounter(&start);
	HRESULT hr = shim.device->CreateCommittedResource(&heap, flags, desc,
			D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(resource));
	if (timing) {
		QueryPerformanceCounter(&end);
		timing->create_ticks += end.QuadPart - start.QuadPart;
		timing->create_calls++;
	}
	return hr;
}

HRESULT Dx12ShimCreateResource(const D3D12_RESOURCE_DESC *desc, ID3D12Resource **resource,
		Dx12ResourceCreationTiming *timing)
{
	D3D12_HEAP_PROPERTIES heap = {};
	HRESULT hr;

	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	if (residency_device && SUCCEEDED(create_committed_default_resource(heap, D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT,
			desc, resource, timing))) {
		hr = enqueue_make_resident(*resource, timing);
		if (SUCCEEDED(hr))
			return hr;
		(*resource)->Release();
		*resource = NULL;
	}

	return create_committed_default_resource(heap, D3D12_HEAP_FLAG_NONE, desc, resource, timing);
}

// Every use of an evicted resource is recorded after this and executed by a
// queue that calls Dx12ShimResidencyWait first, so it need not be resident
// before then. MakeResident would hold the draw up until it is, which with a
// party of a few characters' mods switched in is many of them in a row.
static HRESULT make_resident_again(ID3D12Pageable *pageable)
{
	if (residency_device)
		return enqueue_make_resident(pageable);
	return shim.device->MakeResident(1, &pageable);
}

bool Dx12ShimReadGameResource(ID3D12Resource *resource)
{
	if (ShimNative())
		return false;
	static unsigned noted;
	Dx12GameReadResult result = Dx12GameRead(resource, GetTickCount64(), Dx12ShimPendingFence(), make_resident_again);
	D3D12_RESOURCE_DESC desc;

	// The fence of the read is signalled with the next submission even if
	// the caller records nothing after all, which would otherwise hold its
	// Evict calls back for good
	if (result != DX12_GAME_READ_FAILED)
		Dx12ShimList();
	if (result == DX12_GAME_READ_RESIDENT)
		return true;
	if (result == DX12_GAME_READ_RESTORED)
		dx12_memory.game_restores++;
	else
		dx12_memory.game_restore_failures++;
	if (noted < 20) {
		noted++;
		desc = resource->GetDesc();
		Dx12LogInfo("A resource of the game that it had evicted was to be read by a list of ours (%s, %llu x %u, format %u): %s\n",
			desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? "buffer" : "texture", desc.Width, desc.Height, desc.Format,
			result == DX12_GAME_READ_RESTORED ? "made resident again" : "making it resident failed, the read is left out");
	}
	return result == DX12_GAME_READ_RESTORED;
}

static void trim_spares()
{
	static ULONGLONG trimmed_time;

	if (present_time - trimmed_time < EVICT_INTERVAL_MS)
		return;
	trimmed_time = present_time;
	ShimTrimSpares();
}

// Passes on the Evict calls of the game held back for reads of lists of ours
// that are over, see Dx12GameEvict
static void release_held_evictions()
{
	static ULONGLONG released_time;
	std::vector<Dx12HeldEviction> expired;
	ID3D12Pageable *pageable;

	if (present_time - released_time < EVICT_INTERVAL_MS)
		return;
	released_time = present_time;
	Dx12TakeExpiredEvictions(present_time - DX12_GAME_READ_HOLD_MS, Dx12ShimFenceReached, &expired);
	for (Dx12HeldEviction &held : expired) {
		pageable = held.resource;
		InterlockedAdd(&dx12_memory.game_evictions_passed, held.count);
		for (; held.count; held.count--)
			shim.device->Evict(1, &pageable);
		held.resource->Release();
	}
}

void Dx12ShimResidencyWait(ID3D12CommandQueue *queue)
{
	UINT64 value = residency_asked;

	if (value && residency_fence->GetCompletedValue() < value && SUCCEEDED(queue->Wait(residency_fence, value)))
		Dx12GpuTimingWaited(queue, residency_fence, value, true);
}

static void restored(ShimResource *resource)
{
	resource->evicted = false;
	resource->restored_time = present_time;
	dx12_memory.evicted--;
	dx12_memory.evicted_bytes -= resource->allocated;
	dx12_memory.restores++;
	dx12_memory.restore_bytes += resource->allocated;
}

static void prefetch_companion(ULONGLONG last, ULONGLONG previous)
{
	static UINT checked;
	if (!previous || !last || !residency_device || !G->dx12_evict_idle || checked == presents)
		return;
	checked = presents;
	DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
	if (!Dx12ShimProcessMemory(&memory) || !memory.Budget)
		return;
	const UINT64 limit = memory.Budget / 100 * std::min<UINT>(75, G->dx12_evict_budget_percent);
	if (memory.CurrentUsage >= limit)
		return;
	// One small allocation used in both of the same preceding frames.
	// Speculation must never trigger the synchronous fallback or evict others.
	for (auto *other : residents) {
		if (!other->evicted || other->used_time != last || other->previous_use != previous
				|| other->allocated > std::min<UINT64>(32ull << 20, limit - memory.CurrentUsage))
			continue;
		if (SUCCEEDED(enqueue_make_resident(other->resource, nullptr, D3D12_RESIDENCY_FLAG_DENY_OVERBUDGET))) {
			restored(other);
			Dx12DumpNote("Prefetched %llu bytes used with a restored resource in both previous uses\n", other->allocated);
		}
		break;
	}
}

bool Dx12ShimUseResource(ShimResource *resource)
{
	if (ShimNative())
		return resource && resource->vk;
	static bool failed;
	LARGE_INTEGER start, end;
	ID3D12Pageable *pageable = resource->resource;
	HRESULT hr;

	const auto last = resource->used_time, previous = resource->previous_use;
	if (last != present_time) {
		resource->previous_use = last;
		resource->used_time = present_time;
	}
	resource->used_fence = Dx12ShimPendingFence();
	if (!resource->evicted)
		return true;
	// Each try takes long, and a frame has many uses: once one failed,
	// the rest wait for the next present
	if (failed_present == presents) {
		dx12_memory.restore_failures++;
		return false;
	}

	QueryPerformanceCounter(&start);
	hr = make_resident_again(pageable);
	// With room made by evicting whatever else is not in use, short of
	// what was used since the last present
	if (FAILED(hr) && evict(resource->allocated, present_time - 1, true))
		hr = make_resident_again(pageable);
	QueryPerformanceCounter(&end);
	dx12_memory.restore_ticks += end.QuadPart - start.QuadPart;
	if (FAILED(hr)) {
		if (!failed)
			Dx12LogInfo("*** Failed to make a resource of a mod resident again, what uses it is left out until it can be: 0x%x\n", hr);
		failed = true;
		failed_present = presents;
		dx12_memory.restore_failures++;
		return false;
	}
	restored(resource);
	prefetch_companion(last, previous);
	return true;
}

// -----------------------------------------------------------------------------
// Game lists

const UINT64 GAME_UPLOAD_BLOCK_SIZE = 1 << 20;

// For how long the lists of a queue go without the mods the first time it
// could not be made to wait for them. Each time again it is twice as long,
// unless the queue could wait for this many times as long as the last time.
const UINT UNORDERED_FRAMES = 30;
const UINT UNORDERED_FORGET_TIMES = 4;
const ULONGLONG FOREIGN_SIGNAL_RETRY_MS = 100;

const size_t GAME_UPLOAD_BLOCKS_KEPT = 8;

// The upload buffer being handed out for game lists. Those that are full are
// kept alive by the lists and buffers using them, and a few of them by a
// reference of ours as well: once that is the only one left, the lists have
// been executed and the buffers have their contents elsewhere, and the block
// is handed out again.
static UploadPage game_upload;
static std::vector<UploadPage> game_upload_full;

static bool next_game_upload(UploadPage *page)
{
	size_t i;

	for (i = 0; i < game_upload_full.size(); i++) {
		game_upload_full[i].buffer->AddRef();
		if (game_upload_full[i].buffer->Release() != 1)
			continue;
		*page = game_upload_full[i];
		page->used = 0;
		game_upload_full.erase(game_upload_full.begin() + i);
		return true;
	}
	return create_upload_buffer(GAME_UPLOAD_BLOCK_SIZE, page);
}

static bool reserve_game_upload(UINT64 bytes, UINT64 &start)
{
	// Preserve constant-buffer alignment when predicates and buffer shadows share a page.
	bytes = (bytes + 255) & ~UINT64(255);
	if (!game_upload.buffer || game_upload.used + bytes > GAME_UPLOAD_BLOCK_SIZE) {
		UploadPage page;
		if (!next_game_upload(&page))
			return false;
		if (game_upload.buffer) {
			if (game_upload_full.size() == GAME_UPLOAD_BLOCKS_KEPT) {
				game_upload_full.front().buffer->Release();
				game_upload_full.erase(game_upload_full.begin());
			}
			game_upload_full.push_back(game_upload);
		}
		game_upload = page;
	}
	start = game_upload.used;
	game_upload.used += bytes;
	return true;
}

bool Dx12ShimPin(Dx12GraphicsCommandList *list, IUnknown *object)
{
	if (ShimNative())
		return false;
	IUnknown **pinned = &list->mPinned[((UINT64)(uintptr_t)object * 0x9e3779b97f4a7c15ull) >> 59];

	// What was done to the object for the list is in the submission being
	// recorded, if not in one before it
	list->mShimFence = Dx12ShimPendingFence();
	if (*pinned == object)
		return false;
	*pinned = object;
	object->AddRef();
	list->mPins.push_back(object);
	return true;
}

static HRESULT signal_shim_queue(UINT64 value)
{
	Dx12QueueLock(shim.queue);
	HRESULT hr = shim.queue->Signal(fence, value);
	if (SUCCEEDED(hr)) {
		last_shim_signal = value;
		Dx12QueueSignalled(shim.queue, fence, value);
	}
	Dx12QueueUnlock(shim.queue);
	if (FAILED(hr)) {
		if (DesktopDiagnostics::active.load(std::memory_order_relaxed))
			DesktopDiagnostics::Record(G->frame_no, {"queue", "signal_failed", nullptr, shim.queue, nullptr, fence, value, fence->GetCompletedValue()});
		Dx12LogInfo("*** Shim queue could not signal fence %llu (0x%x)\n", value, hr);
	}
	return hr;
}

static void set_queue_unordered(ForeignQueue *foreign, bool unordered, const char *why = "");

static bool submit_foreign_signal(ForeignQueue *foreign, UINT64 *order)
{
	if (!foreign->fence) {
		ID3D12Device *device;
		if (FAILED(foreign->queue->GetDevice(IID_PPV_ARGS(&device))))
			return false;
		HRESULT hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&foreign->fence));
		device->Release();
		if (FAILED(hr))
			return false;
	}
	UINT64 next = foreign->signalled + 1;
	Dx12QueueLock(foreign->queue);
	*order = Dx12QueueExecutes(foreign->queue);
	HRESULT hr = foreign->queue->Signal(foreign->fence, next);
	if (SUCCEEDED(hr))
		Dx12QueueSignalled(foreign->queue, foreign->fence, next);
	Dx12QueueUnlock(foreign->queue);
	if (FAILED(hr))
		return false;
	foreign->signalled = next;
	return true;
}

static bool signal_foreign_queue(ForeignQueue *foreign)
{
	if (foreign->unsignalled.empty())
		return true;
	UINT64 order;
	if (!submit_foreign_signal(foreign, &order)) {
		if (DesktopDiagnostics::active.load(std::memory_order_relaxed))
			DesktopDiagnostics::Record(G->frame_no, {"queue", "foreign_signal_failed", nullptr, foreign->queue, nullptr,
				foreign->fence, foreign->signalled + 1, foreign->fence ? foreign->fence->GetCompletedValue() : 0});
		// Only the original queue can signal completion of those executions.
		foreign->retry_queue = foreign->queue;
		foreign->retry_signal_after = GetTickCount64() + FOREIGN_SIGNAL_RETRY_MS;
		return false;
	}
	for (IUnknown *object : foreign->unsignalled) {
		foreign->uses.push_back({object, foreign->signalled, order});
		foreign->retired.push_back({object, foreign->signalled});
	}
	foreign->unsignalled.clear();
	return true;
}

void Dx12ShimPinsExecuted(ID3D12CommandQueue *queue, std::vector<IUnknown*> *pins, std::vector<IUnknown*> *first)
{
	if (ShimNative())
		return;
	Dx12ShimLock();
	if (dx12_shim && queue == shim.queue) {
		end_game_uses(first, &GameUses::pending);
		// What another thread recorded since the queue proxy had our
		// list executed was promised the value signalled next
		Dx12ShimSubmit();
		signal_shim_queue(++fence_signalled);
		InterlockedIncrement64(&dx12_stats.pin_signals);
		for (IUnknown *object : *pins)
			retired.push_back({ object, fence_signalled });
	} else {
		ForeignQueue *foreign = foreign_queue(queue);

		InterlockedIncrement64(&dx12_stats.pin_lates);
		for (IUnknown *object : *pins) {
			game_uses[object].foreign++;
			foreign->unsignalled.push_back(object);
		}
		end_game_uses(first, &GameUses::pending);
		if (!signal_foreign_queue(foreign)) {
			if (!foreign->unordered) {
				foreign->unordered_frames = UNORDERED_FRAMES;
				set_queue_unordered(foreign, true, "the queue could not signal a fence for its pins");
			}
			foreign->unordered_until = dx12_frame + foreign->unordered_frames;
		}
	}
	pins->clear();
	Dx12ShimUnlock();
}

bool Dx12ShimQueueUnordered(ID3D12CommandQueue *queue)
{
	if (ShimNative())
		return true;
	if (!queue || !have_unordered_queues.load())
		return false;
	AcquireSRWLockShared(&unordered_queues_lock);
	auto found = unordered_queues.find(queue);
	bool unordered = found != unordered_queues.end() && !found->second->gone.load();
	ReleaseSRWLockShared(&unordered_queues_lock);
	return unordered;
}

static void set_queue_unordered(ForeignQueue *foreign, bool unordered, const char *why)
{
	if (foreign->unordered == unordered)
		return;
	AcquireSRWLockExclusive(&unordered_queues_lock);
	if (unordered) {
		unordered_queues[foreign->queue] = foreign;
	} else {
		auto found = unordered_queues.find(foreign->queue);
		if (found != unordered_queues.end() && found->second == foreign)
			unordered_queues.erase(found);
	}
	have_unordered_queues = !unordered_queues.empty();
	ReleaseSRWLockExclusive(&unordered_queues_lock);
	foreign->unordered = unordered;
	dx12_draw_generation++;
	if (foreign->gone.load())
		return;
	if (unordered) {
		Dx12LogInfo("*** ID3D12CommandQueue %p cannot safely use mod resources for at least %u frames: %s\n",
			foreign->queue, foreign->unordered_frames, why);
		Dx12DumpNote("*** Frame %u: ID3D12CommandQueue %p cannot safely use mod resources for at least %u frames: %s\n",
			dx12_frame, foreign->queue, foreign->unordered_frames, why);
	} else {
		Dx12LogInfo("ID3D12CommandQueue %p can be made to wait for the mods again\n", foreign->queue);
	}
}

void Dx12ShimQueueWaits(ID3D12CommandQueue *queue, UINT64 needed, bool uses_mods)
{
	if (ShimNative())
		return;
	ForeignQueue *foreign;
	bool ordered = true;
	char why[512] = "";

	Dx12ShimLock();
	if (dx12_shim && queue != shim.queue) {
		foreign = foreign_queue(queue);
		if (!signal_foreign_queue(foreign)) {
			ordered = false;
			strcpy_s(why, "the queue could not signal a fence for its pins");
		}
		// Nothing was recorded since for a value not signalled yet
		needed = needed ? min(needed, fence_signalled) : fence_signalled;
		if (ordered && foreign->waited < needed && fence->GetCompletedValue() < needed) {
			// Our queue may be behind a wait for what this one is
			// yet to be handed, and would then never get to it
			if (last_shim_signal < needed)
				signal_shim_queue(fence_signalled);
			if (!Dx12QueueCanWait(queue, fence, needed, uses_mods ? Dx12WaitIntent::Submit : Dx12WaitIntent::Probe,
					foreign->unordered ? NULL : why, sizeof(why))) {
				ordered = false;
			} else if (uses_mods) {
				HRESULT hr = Dx12QueueWait(queue, fence, needed, shim.queue);
				if (SUCCEEDED(hr)) {
					Dx12GpuTimingWaited(queue, fence, needed, true);
					foreign->waited = needed;
					InterlockedIncrement64(&dx12_stats.queue_waits);
				} else {
					ordered = false;
					_snprintf_s(why, sizeof(why), _TRUNCATE, "ID3D12CommandQueue::Wait failed with 0x%x", hr);
				}
			}
		}

		if (!ordered) {
			if (uses_mods)
				InterlockedIncrement64(&dx12_stats.queue_waits_skipped);
			if (!foreign->unordered) {
				if (!foreign->unordered_frames
				    || dx12_frame - foreign->ordered_since >= foreign->unordered_frames * UNORDERED_FORGET_TIMES)
					foreign->unordered_frames = UNORDERED_FRAMES;
				else
					foreign->unordered_frames = min(foreign->unordered_frames * 2, 1u << 20);
				set_queue_unordered(foreign, true, why);
			}
			foreign->unordered_until = dx12_frame + foreign->unordered_frames;
		} else if (foreign->unordered && (int)(dx12_frame - foreign->unordered_until) >= 0) {
			set_queue_unordered(foreign, false);
			foreign->ordered_since = dx12_frame;
		}
	}
	Dx12ShimUnlock();
}

void Dx12ShimPinsInherited(Dx12GraphicsCommandList *list, Dx12GraphicsCommandList *bundle)
{
	if (ShimNative())
		return;
	Dx12ShimLock();
	for (IUnknown *object : bundle->mPins) {
		ID3D12Resource *resource;

		if (!Dx12ShimPin(list, object))
			continue;
		// A resource is in use by the list now, see game_uses. The
		// bundle's own uses stay until it is reset: it may be
		// executed again by another list, with what it was recorded
		// with.
		if (SUCCEEDED(object->QueryInterface(IID_PPV_ARGS(&resource)))) {
			game_uses[object].pending++;
			if (bundle->mShimReads.contains(resource))
				list->mShimReads.insert(resource);
			resource->Release();
		}
	}
	Dx12ShimUnlock();
}

void Dx12ShimPinsAbandoned(std::vector<IUnknown*> *pins, bool executed)
{
	if (ShimNative())
		return;
	if (!executed) {
		Dx12ShimLock();
		end_game_uses(pins, &GameUses::pending);
		Dx12ShimUnlock();
	}
	for (IUnknown *object : *pins)
		object->Release();
	pins->clear();
}

void Dx12ShimFramePresented()
{
	if (ShimNative())
		return;
	Dx12ReleaseRetiredRootSignatures();
	release_retired();
	present_time = GetTickCount64();
	if (!upload_big_idle.empty())
		release_idle_upload_buffers(fence->GetCompletedValue(), present_time);
	release_idle_upload_pages(fence->GetCompletedValue(), present_time);
	presents++;
	evict_idle();
	release_held_evictions();
	trim_spares();
}

static void pin_game_resource(Dx12GraphicsCommandList *list, ID3D12Resource *resource)
{
	if (Dx12ShimPin(list, resource))
		game_uses[resource].pending++;
}

static void pin_game_read(Dx12GraphicsCommandList *list, ID3D12Resource *resource)
{
	// The list still owns the first pin even if another object displaced it
	// in mPinned. Work recorded since that read may need a later fence.
	if (list->mShimReads.insert(resource).second)
		pin_game_resource(list, resource);
	else
		list->mShimFence = Dx12ShimPendingFence();
}

bool Dx12ShimUseOnGameList(ShimResource *resource, Dx12GraphicsCommandList *list)
{
	if (ShimNative() || !resource->resource || resource->foreign || pending_game_write(resource->resource, list, shim.queue)
	    || !prepare_transition(resource, false, false, nullptr, true))
		return false;
	if (auto &batch = list->mDeferredWrites; batch && batch->Contains(resource->resource)) {
		if (list->mBundle || list->mInRenderPass || list->mRays.predicated)
			return false;
		++batch->guarded_reads;
	}
	Dx12ShimSetState(resource, D3D12_RESOURCE_STATE_COMMON);
	pin_game_read(list, resource->resource);
	return true;
}

bool Dx12GameListResources::ReuseDepthCopy(const ShimTexture2D *source, const ShimResource *destination) const
{
	const auto &copy = list->mDepthCopy;
	return copy.source && copy.source == source->dhash_source && copy.serial == source->dhash_serial
		&& copy.destination == destination->resource && copy.version == destination->version
		&& !destination->incomplete_count && !ShimNotReady(destination)
		&& destination->game_write_frame == (UINT64)G->frame_no.load() + 1
		&& !game_list_uses(copy.destination, list);
}

// A saved ref is a weak key. Only a binding or a transition on this recording
// proves the game still needs the resource and establishes its state here.
ID3D12Resource *Dx12GameListResources::TransitionGameTexture(ID3D11Resource *texture, D3D12_RESOURCE_STATES state)
{
	auto *resource = ShimResourceOf(texture);
	if (!resource->foreign || resource->dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D ||
	    list->mBundle || list->mInRenderPass || resource->desc.MipLevels != 1 || resource->desc.DepthOrArraySize != 1)
		return nullptr;
	auto *image = static_cast<ShimTexture2D*>(texture);
	auto *native = resource->present_queue ? resource->resource : image->dhash_source;
	Dx12ResourceInfo info;
	if (!native || (resource->present_queue ? resource->present_queue != shim.queue :
	    !Dx12GetResourceInfo(native, &info) || info.serial != image->dhash_serial))
		return nullptr;

	for (const auto &access : accesses)
		if (access.resource == native)
			return access.state == state && read_only(state) ? native : nullptr;
	const auto &bindings = list->mState;
	const UINT planes = ShimPlaneCount(resource);
	LONG before[2] = {DX12_STATE_UNKNOWN, DX12_STATE_UNKNOWN};
	if (!planes || planes > ARRAYSIZE(before))
		return nullptr;
	const auto &transitions = list->TextureTransitions(native, planes, image->dhash_placed);
	for (UINT plane = 0; plane < planes; plane++) {
		if (transitions.recorded & (1u << plane)) {
			before[plane] = transitions.states[plane];
		} else if (!bindings.targets_aliased || !image->dhash_placed) {
			if (bindings.has_depth_stencil && bindings.depth_stencil.resource == native &&
			    !(bindings.depth_stencil.size & (1u << plane)))
				before[plane] = D3D12_RESOURCE_STATE_DEPTH_WRITE;
			for (UINT i = 0; i < bindings.render_target_count; i++)
				if (bindings.render_targets[i].resource == native && bindings.render_targets[i].target.plane == plane)
					before[plane] = D3D12_RESOURCE_STATE_RENDER_TARGET;
		}
		if (before[plane] < 0)
			return nullptr;
	}
	if (state == D3D12_RESOURCE_STATE_DEPTH_WRITE)
		list->mDepthCopy.Invalidate(native);
	accesses.push_back({native, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state});
	if (!resource->present_queue)
		Dx12ShimPin(list, native);
	const bool whole = planes == 1 || before[0] == before[1];
	for (UINT plane = 0; plane < (whole ? 1u : planes); plane++) {
		if ((before[plane] & state) == state)
			continue;
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Transition = {native, whole ? D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES : plane, (D3D12_RESOURCE_STATES)before[plane], state};
		list->mOrig->ResourceBarrier(1, &barrier);
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		restores.push_back(barrier);
	}
	return native;
}

void Dx12GameListResources::GuardWrites()
{
	auto &batch = *list->mDeferredWrites;
	if (!batch.bound) {
		list->mOrig->SetPredication(batch.predicate, batch.offset, D3D12_PREDICATION_OP_EQUAL_ZERO);
		guarded = batch.bound = true;
	}
}

Dx12GameListResources::~Dx12GameListResources()
{
	if (guarded) {
		list->mOrig->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
		list->mDeferredWrites->bound = false;
	}
	if (!restores.empty())
		list->mOrig->ResourceBarrier((UINT)restores.size(), restores.data());
	for (const auto &access : accesses) {
		if (!access.restore_common)
			continue;
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition = { access.resource, access.subresource, access.state, D3D12_RESOURCE_STATE_COMMON };
		list->mOrig->ResourceBarrier(1, &barrier);
	}
}

bool Dx12GameListResources::Prepare(ShimResource *resource, D3D12_RESOURCE_STATES state, bool overwrite)
{
	const auto fail = [this](const char *reason) {
		DesktopDiagnostics::Record(G->frame_no, {"prepare", reason, list});
		return false;
	};
	const bool write = !read_only(state);
	if (std::find(writes.begin(), writes.end(), resource) != writes.end()) {
		if (!write)
			list->mShimReads.insert(resource->resource);
		return true;
	}
	auto &batch = list->mDeferredWrites;
	const bool can_guard = !list->mBundle && !list->mInRenderPass && !list->mRays.predicated;
	if (batch && batch->Contains(resource->resource)) {
		if (!can_guard)
			return fail("guard_unavailable");
		GuardWrites();
	}
	if (!write)
		return Dx12ShimUseOnGameList(resource, list) || fail("read_unavailable");
	std::vector<Dx12DeferredWrites::Dependency> dependencies;
	if (resource->foreign)
		return fail("foreign_write");
	if (!overwrite) {
		if (pending_game_write(resource->resource, list, nullptr, can_guard && is_buffer(resource) ? &dependencies : nullptr))
			return fail("pending_write");
		if (!ShimUploadShadow(resource, 0, UINT64_MAX))
			return fail("shadow_upload");
	}
	if (!prepare_transition(resource, false, false, nullptr, true))
		return fail("transition");

	ID3D12Resource *old = resource->resource;
	if (std::any_of(accesses.begin(), accesses.end(), [&](const auto &access) { return access.resource == old; }))
		return fail("conflicting_access");

	// Promoted texture reads allow a preserving copy. Depth reads instead
	// transition back to COMMON on this list and cannot rely on promotion
	// for a preserving copy across lists.
	const bool depth = resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	if ((!depth && list->mShimReads.contains(old)) || game_list_uses(old, list)) {
		UINT64 offset = 0;
		if (!dependencies.empty() && !batch && !reserve_game_upload(sizeof(UINT64), offset))
			return fail("predicate_upload");
		if (depth && !overwrite)
			return fail("depth_preserve");
		if (!ShimRenameResource(resource, false))
			return fail("rename");
		if (!dependencies.empty()) {
			if (!batch) {
				batch = std::make_unique<Dx12DeferredWrites>();
				batch->list = list;
				batch->predicate = game_upload.buffer;
				batch->offset = offset;
				batch->enabled = reinterpret_cast<UINT64*>(game_upload.cpu + offset);
				Dx12ShimPin(list, batch->predicate);
			}
			for (auto &dependency : dependencies) {
				auto found = std::ranges::find_if(batch->dependencies, [&](const auto &d) {
					return d.fence.Get() == dependency.fence.Get();
				});
				if (found == batch->dependencies.end())
					batch->dependencies.push_back(std::move(dependency));
				else
					found->value = max(found->value, dependency.value);
			}
			GuardWrites();
		}
		if (batch && batch->bound) {
			auto prior = std::ranges::find(batch->renames, old, &Dx12DeferredWrites::Rename::after);
			if (prior == batch->renames.end()) {
				batch->renames.push_back({resource->owner, old, resource->resource,
					resource->game_write_frame, resource->version});
				if (overwrite)
					Dx12ShimPin(list, old);
			} else {
				prior->after = resource->resource;
			}
		}
		if (!overwrite) {
			pin_game_read(list, old);
			D3D12_RESOURCE_BARRIER barrier = {};
			barrier.Transition = { resource->resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
				D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON };
			if (batch && batch->bound) {
				// A predicated copy may not perform implicit promotion.
				std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
				list->mOrig->ResourceBarrier(1, &barrier);
				std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
			}
			list->mOrig->CopyResource(resource->resource, old);
			list->mOrig->ResourceBarrier(1, &barrier);
		}
	}
	Dx12ShimSetState(resource, D3D12_RESOURCE_STATE_COMMON);
	pin_game_resource(list, resource->resource);
	if (resource->resource != old && !overwrite)
		game_uses[resource->resource].written = true;
	writes.push_back(resource);
	return true;
}

bool Dx12GameListResources::TransitionResource(ShimResource *backing, UINT subresource, D3D12_RESOURCE_STATES state)
{
	auto *resource = backing->resource;
	const bool promote = read_only(state) && !(backing->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
	for (auto &access : accesses) {
		if (access.resource != resource || access.subresource != subresource)
			continue;
		if (access.state == state || (promote && !access.restore_common))
			return true;
		// A read-only DSV plane can also be sampled by the draw.
		if (!(access.state & D3D12_RESOURCE_STATE_DEPTH_READ) || !read_only(state))
			return false;
		if ((access.state & state) != state) {
			D3D12_RESOURCE_BARRIER barrier = {};
			barrier.Transition = { resource, subresource, access.state, access.state | state };
			list->mOrig->ResourceBarrier(1, &barrier);
			access.state |= state;
		}
		return true;
	}

	if (!promote) {
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition = { resource, subresource, D3D12_RESOURCE_STATE_COMMON, state };
		list->mOrig->ResourceBarrier(1, &barrier);
	}
	accesses.push_back({ resource, subresource, state, !promote });
	return true;
}

bool Dx12GameListResources::Transition(ShimResource *resource, D3D12_RESOURCE_STATES state, bool overwrite)
{
	return Prepare(resource, state, overwrite)
		&& TransitionResource(resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, state);
}

bool Dx12GameListResources::TransitionView(const ShimView *view, D3D12_RESOURCE_STATES state)
{
	ShimResource *resource = view->resource;
	if (resource->foreign) {
		const bool color = state == D3D12_RESOURCE_STATE_RENDER_TARGET && view->kind == ShimView::RTV &&
			(resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
		const bool depth = state == D3D12_RESOURCE_STATE_DEPTH_WRITE && view->kind == ShimView::DSV &&
			(resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
		if ((!color && !depth) || !view->handle.ptr || view->read_only_planes)
			return false;
		auto *native = TransitionGameTexture(view->resource11, state);
		if (!native)
			return false;
		if (color)
			shim.device->CreateRenderTargetView(native, &view->desc12.rtv, view->handle);
		else
			shim.device->CreateDepthStencilView(native, &view->desc12.dsv, view->handle);
		return true;
	}
	if (is_buffer(resource))
		return Transition(resource, state);
	const auto &range = view->range;
	if (view->read_only_planes && !(range.planes & ~view->read_only_planes))
		state = D3D12_RESOURCE_STATE_DEPTH_READ;
	if (!range.planes || !range.slices || !range.mips || !Prepare(resource, state, false))
		return false;
	for (UINT plane = 0; plane < ShimPlaneCount(resource); plane++) {
		if (!(range.planes & (1u << plane)))
			continue;
		const auto plane_state = view->read_only_planes & (1u << plane) ? D3D12_RESOURCE_STATE_DEPTH_READ : state;
		for (UINT slice = range.slice; slice < range.slice + range.slices; slice++) {
			UINT first = plane * texture_plane_size(resource) + slice * resource->desc.MipLevels + range.mip;
			for (UINT mip = 0; mip < range.mips; mip++)
				if (!TransitionResource(resource, first + mip, plane_state))
					return false;
		}
	}
	return true;
}

void Dx12GameListResources::CommitWrites()
{
	const UINT64 frame = (UINT64)G->frame_no.load() + 1;
	for (ShimResource *resource : writes) {
		game_uses[resource->resource].written = true;
		resource->version++;
		resource->game_write_frame = frame;
		if (auto &batch = list->mDeferredWrites; batch && batch->bound) {
			auto change = std::ranges::find(batch->renames, resource->resource, &Dx12DeferredWrites::Rename::after);
			if (change != batch->renames.end())
				change->version = resource->version;
		}
	}
}

// Copies the shadow of a cpu_only buffer to where the game's lists can read
// it, bytes of it with the padding. alone is for a buffer of its own, where
// the contents start at the start of a resource.
static bool upload_for_game_lists(ShimResource *resource, UINT64 bytes, bool alone)
{
	UploadPage page;
	UINT64 start;
	BYTE *cpu;

	if (alone || bytes > GAME_UPLOAD_BLOCK_SIZE / 4) {
		if (!create_upload_buffer(bytes, &page))
			return false;
		start = 0;
	} else {
		if (!reserve_game_upload(bytes, start))
			return false;
		page = game_upload;
		page.buffer->AddRef();
	}

	cpu = page.cpu + start;
	ShimReadShadow(resource);
	memcpy(cpu, resource->shadow.data(), resource->shadow.size());
	memset(cpu + resource->shadow.size(), 0, bytes - resource->shadow.size());

	if (resource->game_upload)
		resource->game_upload->Release();
	resource->game_upload = page.buffer;
	resource->game_upload_va = page.va + start;
	resource->game_upload_version = resource->version;
	return true;
}

// The shader-scope harness calls this through the Release PDB.
__declspec(noinline) UINT64 Dx12ShimGameBufferAddress(ID3D11Buffer *buffer, Dx12GraphicsCommandList *list, UINT *size)
{
	if (ShimNative())
		return 0;
	ShimResource *resource = ShimResourceOf(buffer);
	UINT64 bytes;

	if (!resource->cpu_only) {
		if (!Dx12ShimUseOnGameList(resource, list))
			return 0;
		*size = (UINT)min(resource->desc.Width, (UINT64)UINT_MAX);
		return resource->resource->GetGPUVirtualAddress();
	}

	bytes = (resource->shadow.size() + 255) & ~(UINT64)255;
	*size = (UINT)bytes;
	if (!bytes)
		return 0;

	if ((!resource->game_upload || resource->game_upload_version != resource->version)
	    && !upload_for_game_lists(resource, bytes, false))
		return 0;

	Dx12ShimPin(list, resource->game_upload);
	return resource->game_upload_va;
}

bool Dx12ShimGameBufferView(ID3D11Buffer *buffer, Dx12GraphicsCommandList *list, UINT stride, ID3D12Resource **view_resource,
		UINT64 *offset, UINT *size)
{
	if (ShimNative())
		return false;
	ShimResource *resource = ShimResourceOf(buffer);
	D3D11_BUFFER_DESC desc;
	UINT64 bytes;

	if (!stride)
		return false;

	if (!resource->cpu_only) {
		if (!Dx12ShimUseOnGameList(resource, list))
			return false;
		buffer->GetDesc(&desc);
		*view_resource = resource->resource;
		*offset = 0;
		*size = desc.ByteWidth;
		return true;
	}

	bytes = (resource->shadow.size() + 255) & ~(UINT64)255;
	if (!bytes)
		return false;

	if (!resource->game_upload || resource->game_upload_version != resource->version
	    || (resource->game_upload_va - resource->game_upload->GetGPUVirtualAddress()) % stride) {
		if (!upload_for_game_lists(resource, bytes, true))
			return false;
	}

	Dx12ShimPin(list, resource->game_upload);
	*view_resource = resource->game_upload;
	*offset = resource->game_upload_va - resource->game_upload->GetGPUVirtualAddress();
	*size = (UINT)resource->shadow.size();
	return true;
}

// -----------------------------------------------------------------------------
// Command list and fence

void Dx12ShimDeferRelease(IUnknown *object)
{
	object->AddRef();
	retired.push_back({ object, Dx12ShimPendingFence() });
}

static bool release_completed(std::deque<Retired> &entries, UINT64 completed)
{
	bool released = false;
	while (!entries.empty() && entries.front().fence <= completed) {
		IUnknown *object = entries.front().object;
		entries.pop_front();
		object->Release();
		released = true;
	}
	return released;
}

static bool release_foreign_pins(ForeignQueue *foreign, UINT64 completed)
{
	while (!foreign->uses.empty() && foreign->uses.front().fence <= completed) {
		end_game_use(foreign->uses.front().object, &GameUses::foreign);
		foreign->uses.pop_front();
	}
	return release_completed(foreign->retired, completed);
}

static bool reclaim_foreign_pins(ForeignQueue *foreign)
{
	if (!foreign->fence || foreign->retired.empty())
		return false;
	UINT64 completed = foreign->fence->GetCompletedValue();
	return completed != UINT64_MAX && completed >= foreign->retired.front().fence
		&& release_foreign_pins(foreign, completed);
}

bool Dx12ShimReclaimRetired()
{
	bool released = false;
	if (!retired.empty() && retired.front().fence <= last_shim_signal) {
		UINT64 completed = fence->GetCompletedValue();
		if (completed != UINT64_MAX)
			released = release_completed(retired, completed);
	}
	for (ForeignQueue *foreign : foreign_queues)
		released |= reclaim_foreign_pins(foreign);
	return released;
}

static void release_retired()
{
	UINT64 completed = fence->GetCompletedValue();

	release_completed(retired, completed);

	bool device_removed = completed == UINT64_MAX;
	for (auto entry = foreign_queues.begin(); entry != foreign_queues.end();) {
		ForeignQueue *foreign = *entry;
		bool gone = foreign->gone.load();
		if (!device_removed && foreign->retry_queue && !foreign->unsignalled.empty()
		    && GetTickCount64() >= foreign->retry_signal_after)
			signal_foreign_queue(foreign);
		UINT64 finished = device_removed ? UINT64_MAX
			: foreign->fence && !foreign->retired.empty() ? foreign->fence->GetCompletedValue() : 0;
		release_foreign_pins(foreign, finished);
		if (device_removed) {
			end_game_uses(&foreign->unsignalled, &GameUses::foreign);
			for (IUnknown *object : foreign->unsignalled)
				object->Release();
			foreign->unsignalled.clear();
		}
		// Releasing the last queue reference can wait for pending GPU work.
		if (foreign->unsignalled.empty() && foreign->retired.empty())
			foreign->retry_queue.Reset();
		if (gone || device_removed)
			set_queue_unordered(foreign, false);
		if ((!gone && !(foreign->owns_queue && !foreign->unordered))
		    || !foreign->retired.empty() || !foreign->unsignalled.empty()) {
			++entry;
			continue;
		}
		entry = foreign_queues.erase(entry);
		if (foreign->fence)
			foreign->fence->Release();
		if (foreign->owns_queue)
			foreign->queue->Release();
		delete foreign;
	}
}

static const GUID foreign_queue_guid = {0x6e272c1c, 0xd74b, 0x4c39, {0x93, 0x3e, 0xf9, 0x35, 0x81, 0x76, 0x7e, 0x60}};

static void foreign_queue_destroyed(void *context)
{
	auto *foreign = static_cast<ForeignQueue *>(context);
	Dx12ForgetQueueOrdering(foreign->queue);
	foreign->gone.store(true);
	dx12_draw_generation++;
}

static ForeignQueue* foreign_queue(ID3D12CommandQueue *queue)
{
	for (ForeignQueue *known : foreign_queues) {
		if (known->queue == queue && !known->gone.load())
			return known;
	}

	auto *foreign = new ForeignQueue();
	foreign->queue = queue;
	if (!Dx12NotifyDestruction(queue, foreign_queue_guid, foreign_queue_destroyed, foreign)) {
		queue->AddRef();
		foreign->owns_queue = true;
	}
	foreign_queues.push_back(foreign);
	return foreign;
}

UINT64 Dx12ShimPendingFence()
{
	if (ShimNative())
		return VkShimPendingValue();
	return fence_signalled + 1;
}

bool Dx12ShimFenceReached(UINT64 value)
{
	if (ShimNative())
		return VkShimValueReached(value);
	return fence->GetCompletedValue() >= value;
}

bool Dx12ShimSubmissionDiscarded(UINT64 value)
{
	return std::find(discarded.begin(), discarded.end(), value) != discarded.end();
}

// A wait the queue is not known to get past with what the queues were handed
// (Dx12QueueCanWait) is given up after this long with threads blocked on the
// lock: the signal it is behind may be one of theirs to hand. Without them
// it is a fence signalled where that is not seen, as by the CPU, and waited
// for as any other.
const DWORD UNREACHABLE_WAIT_MS = 100;
const DWORD UNREACHABLE_SLICE_MS = 10;

// With the lock held: waits for the fence of the shim to reach value, for up
// to 10 s, see UNREACHABLE_WAIT_MS
static HRESULT wait_for_value(UINT64 value, DWORD unreachable_ms, const wchar_t *what)
{
	static ULONGLONG last_logged;
	static unsigned given_up;
	char why[512] = "";
	HRESULT hr;

	UINT64 completed = fence->GetCompletedValue();
	if (completed == UINT64_MAX)
		return DXGI_ERROR_DEVICE_REMOVED;
	if (completed >= value)
		return S_OK;

	bool reachable = Dx12QueueCanWait(NULL, fence, value, Dx12WaitIntent::Probe);
	Profiling::Spike::Scope spike(Profiling::Spike::DX12_GPU_WAIT, what);
	hr = fence->SetEventOnCompletion(value, fence_event);
	if (SUCCEEDED(hr)) {
		const ULONGLONG deadline = GetTickCount64() + 10000;
		DWORD remaining = 10000, stuck = 0;
		for (;;) {
			DWORD slice = reachable ? remaining : min(remaining, UNREACHABLE_SLICE_MS);
			DWORD result = WaitForSingleObject(fence_event, slice);
			if (result != WAIT_OBJECT_0 && result != WAIT_TIMEOUT) {
				hr = HRESULT_FROM_WIN32(GetLastError());
				break;
			}

			// A registration from an earlier timed-out wait can still signal this event.
			if (fence->GetCompletedValue() >= value)
				break;
			ULONGLONG now = GetTickCount64();
			if (now >= deadline)
				break;
			remaining = (DWORD)(deadline - now);
			if (result == WAIT_TIMEOUT && !reachable && !(reachable = Dx12QueueCanWait(NULL, fence, value, Dx12WaitIntent::Probe))
			    && shim_lock_waiters && (stuck += slice) >= unreachable_ms) {
				given_up++;
				if (GetTickCount64() - last_logged >= 10000) {
					Dx12QueueCanWait(NULL, fence, value, Dx12WaitIntent::Probe, why, sizeof(why));
					Dx12LogInfo("*** Gave up waiting %u times for the shim queue with threads waiting for its lock, "
						"which it may be behind: %s\n", given_up, why);
					last_logged = GetTickCount64();
					given_up = 0;
				}
				break;
			}
		}
	}
	completed = fence->GetCompletedValue();
	if (completed == UINT64_MAX || (FAILED(hr) && FAILED(shim.device->GetDeviceRemovedReason())))
		return DXGI_ERROR_DEVICE_REMOVED;
	if (completed >= value)
		return S_OK;
	DesktopDiagnostics::Record(G->frame_no, {"queue", SUCCEEDED(hr) ? "cpu_wait_timeout" : "cpu_wait_failed",
		nullptr, shim.queue, nullptr, fence, value, completed});
	return SUCCEEDED(hr) ? HRESULT_FROM_WIN32(ERROR_TIMEOUT) : hr;
}

// An allocator of the pool the GPU is done with, reset
static size_t free_allocator(std::vector<Allocator> *pool)
{
	UINT64 completed = fence->GetCompletedValue();
	Allocator allocator;
	size_t i;

	for (i = 0; i < pool->size(); i++) {
		if ((*pool)[i].fence <= completed)
			break;
	}
	if (i == pool->size()) {
		allocator.fence = 0;
		HRESULT hr = shim.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator.allocator));
		if (SUCCEEDED(hr)) {
			pool->push_back(allocator);
		} else {
			// Recording to the allocator of an executing list is not an
			// option: the one the GPU gets to first is waited for. All
			// of them were submitted: the list that records to this pool
			// is not open.
			Dx12LogInfo("*** Failed to create a command allocator (0x%x), waiting for the GPU to finish with one\n", hr);
			size_t oldest = 0;
			for (i = 1; i < pool->size(); i++) {
				if ((*pool)[i].fence < (*pool)[oldest].fence)
					oldest = i;
			}
			if (pool->empty() || FAILED(hr = wait_for_value((*pool)[oldest].fence, 10000, L"for a command allocator to be free"))) {
				Dx12LogInfo("*** No command allocator to record to (0x%x)\n", hr);
				return SIZE_MAX;
			}
			i = oldest;
		}
	}
	(*pool)[i].allocator->Reset();
	return i;
}

static void open_list()
{
	list_used = true;
	if (list_open)
		return;

	current_allocator = free_allocator(&allocators);
	// Every caller records to the list it is given
	if (current_allocator == SIZE_MAX)
		DoubleBeepExit();
	shim_list->Reset(allocators[current_allocator].allocator, NULL);
	list_open = true;
	bound_view_heap = NULL;
	bound_sampler_heap = NULL;
	bound_compute_signature = NULL;
	bound_pipeline = NULL;
}

static void flush_barriers()
{
	if (pending_barriers.empty())
		return;
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_D3D12_BARRIER);
	shim_list->ResourceBarrier((UINT)pending_barriers.size(), pending_barriers.data());
	pending_barriers.clear();
}

static void add_barrier(const D3D12_RESOURCE_BARRIER &barrier)
{
	open_list();
	// Two of one resource go to separate calls, not to rely on one call
	// applying its barriers in order
	for (const D3D12_RESOURCE_BARRIER &pending : pending_barriers) {
		if (barrier_resource(pending) == barrier_resource(barrier)) {
			flush_barriers();
			break;
		}
	}
	pending_barriers.push_back(barrier);
}

ID3D12GraphicsCommandList* Dx12ShimList()
{
	open_list();
	Dx12GpuTimingShimLine(shim_list);
	flush_barriers();
	return shim_list;
}

void Dx12ShimSetComputeRootSignature(ID3D12RootSignature *signature)
{
	if (bound_compute_signature != signature) {
		shim_list->SetComputeRootSignature(signature);
		bound_compute_signature = signature;
	}
}

void Dx12ShimSetPipelineState(ID3D12PipelineState *pipeline)
{
	if (bound_pipeline != pipeline) {
		shim_list->SetPipelineState(pipeline);
		bound_pipeline = pipeline;
	}
}

ID3D12GraphicsCommandList* Dx12ShimEarlyList()
{
	if (early_open)
		return early_list;

	// Which is what submits it
	Dx12ShimList();
	current_early_allocator = free_allocator(&early_allocators);
	if (current_early_allocator == SIZE_MAX)
		return NULL;
	if (early_list) {
		early_list->Reset(early_allocators[current_early_allocator].allocator, NULL);
	} else if (FAILED(shim.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
			early_allocators[current_early_allocator].allocator, NULL, IID_PPV_ARGS(&early_list)))) {
		early_list = NULL;
		return NULL;
	} else {
		early_list->SetName(L"3DMigoto mods, early");
	}
	early_open = true;
	return early_list;
}

// A list that failed to close cannot be reset either. If no new one can be
// made, the old one keeps failing to close and is never executed.
static void replace_list(ID3D12GraphicsCommandList **list, ID3D12CommandAllocator *allocator, const wchar_t *name)
{
	ID3D12GraphicsCommandList *replacement;

	if (FAILED(shim.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL, IID_PPV_ARGS(&replacement)))) {
		Dx12LogInfo("*** Failed to create a command list to replace '%S'\n", name);
		return;
	}
	replacement->Close();
	replacement->SetName(name);
	(*list)->Release();
	*list = replacement;
}

void Dx12ShimBeforeSubmit(void (*callback)())
{
	before_submit = callback;
}

// Fences of other devices the next submission waits for, see Dx12ShimWaitFence
static std::vector<std::pair<ID3D12Fence*, UINT64>> fence_waits;

void Dx12ShimWaitFence(ID3D12Fence *fence, UINT64 value)
{
	for (auto &wait : fence_waits) {
		if (wait.first == fence) {
			wait.second = max(wait.second, value);
			return;
		}
	}
	fence->AddRef();
	fence_waits.push_back({ fence, value });
}

static void release_fence_waits(bool wait)
{
	for (auto &entry : fence_waits) {
		if (wait && SUCCEEDED(shim.queue->Wait(entry.first, entry.second)))
			Dx12GpuTimingWaited(shim.queue, entry.first, entry.second, true);
		entry.first->Release();
	}
	fence_waits.clear();
}

void Dx12ShimSubmit()
{
	if (ShimNative())
		return VkShimSubmit();
	// With room on both sides for Dx12TimedExecution
	ID3D12CommandList *room[4], **lists = room + 1;
	UINT count = 0;
	HRESULT hr = S_OK, shim_hr;

	if (before_submit)
		before_submit();

	if (!list_used) {
		// Nothing recorded since the last submission can be using
		// what was retired since
		if (!retired.empty() && fence->GetCompletedValue() >= fence_signalled) {
			for (Retired &entry : retired)
				entry.object->Release();
			retired.clear();
		}
		release_retired();
		return;
	}

	Profiling::Spike::Scope spike(Profiling::Spike::DX12_SUBMIT);

	// By index: the first transition of a resource in a submission is
	// what adds it, which none of these is
	for (size_t i = 0; i < touched.size(); i++) {
		ShimResource *resource = touched[i];
		if (decays(resource))
			resource->state = D3D12_RESOURCE_STATE_COMMON;
		else
			Dx12ShimSetState(resource, D3D12_RESOURCE_STATE_COMMON);
		resource->promoted = false;
	}
	touched.clear();
	flush_barriers();

	if (early_open) {
		hr = early_list->Close();
		Dx12LogCloseFailure(early_list, hr);
		lists[count++] = early_list;
	}
	Dx12GpuTimingShimClose(shim_list, shim.queue, fence, fence_signalled + 1);
	shim_hr = shim_list->Close();
	Dx12LogCloseFailure(shim_list, shim_hr);
	lists[count++] = shim_list;
	if (FAILED(hr) || FAILED(shim_hr)) {
		// Executing a list that failed to close removes the device. The
		// shim list was recorded after the early one, so neither runs;
		// the fence is still signalled for what waits on it.
		Dx12ModsFaulted(FAILED(hr) ? hr : shim_hr);
		discarded.push_back(fence_signalled + 1);
		Dx12GpuTimingShimDiscarded(fence_signalled + 1);
		if (FAILED(hr))
			replace_list(&early_list, early_allocators[current_early_allocator].allocator, L"3DMigoto mods, early");
		if (FAILED(shim_hr))
			replace_list(&shim_list, allocators[current_allocator].allocator, L"3DMigoto mods");
		release_fence_waits(false);
	} else {
		Dx12ShimResidencyWait(shim.queue);
		release_fence_waits(true);
		Dx12TimedExecution timed(shim.queue, true, lists, count);
		shim.queue->ExecuteCommandLists(timed.count, timed.lists);
	}
	signal_shim_queue(++fence_signalled);
	allocators[current_allocator].fence = fence_signalled;
	if (early_open)
		early_allocators[current_early_allocator].fence = fence_signalled;
	early_open = false;
	list_open = false;
	list_used = false;
	dx12_shim_epoch++;

	retire_upload_pages();
	release_retired();
}

void Dx12ShimFlush()
{
	// Whatever the lists about to be executed depend on was recorded
	// before they were closed, by the threads the game had them from
	if (!list_used)
		return;

	Dx12ShimLock();
	if (dx12_shim)
		Dx12ShimSubmit();
	Dx12ShimUnlock();
}

HRESULT Dx12ShimSubmitAndWait()
{
	if (ShimNative())
		return VkShimSubmitAndWait();
	Dx12ShimSubmit();

	UINT64 completed = fence->GetCompletedValue();
	if (completed == UINT64_MAX)
		return DXGI_ERROR_DEVICE_REMOVED;
	if (completed >= fence_signalled)
		return S_OK;

	HRESULT hr = last_shim_signal < fence_signalled ? signal_shim_queue(fence_signalled) : S_OK;
	if (SUCCEEDED(hr))
		hr = wait_for_value(fence_signalled, UNREACHABLE_WAIT_MS, L"for a mod to read back or a swap chain to resize");
	else if (fence->GetCompletedValue() == UINT64_MAX || FAILED(shim.device->GetDeviceRemovedReason()))
		hr = DXGI_ERROR_DEVICE_REMOVED;
	release_retired();
	if (SUCCEEDED(hr) || hr == DXGI_ERROR_DEVICE_REMOVED)
		return hr;
	Dx12LogInfo("*** Gave up waiting for the GPU to reach fence value %llu (0x%x)\n", fence_signalled, hr);
	return hr;
}

HRESULT Dx12ShimWait(UINT64 value, const wchar_t *what)
{
	return wait_for_value(min(value, fence_signalled), UNREACHABLE_WAIT_MS, what);
}

ID3D12Fence* Dx12ShimFence(UINT64 *signalled)
{
	if (signalled)
		*signalled = fence_signalled;
	return fence;
}

bool Dx12ShimSetQueue(ID3D12CommandQueue *queue)
{
	if (ShimNative())
		return false;
	if (shim.queue == queue)
		return true;

	Dx12ShimSubmit();
	UINT64 completed = fence->GetCompletedValue();
	if (completed == UINT64_MAX)
		return false;
	ForeignQueue *foreign = foreign_queue(queue);
	if (!signal_foreign_queue(foreign))
		return false;
	if (completed < fence_signalled) {
		if (last_shim_signal < fence_signalled && FAILED(signal_shim_queue(fence_signalled)))
			return false;
		if (!Dx12QueueCanWait(queue, fence, fence_signalled, Dx12WaitIntent::Submit))
			return false;
		if (FAILED(Dx12QueueWait(queue, fence, fence_signalled, shim.queue)))
			return false;
		Dx12GpuTimingWaited(queue, fence, fence_signalled, true);
	}

	set_queue_unordered(foreign, false);
	queue->AddRef();
	ID3D12CommandQueue *previous = shim.queue;
	shim.queue = queue;
	if (completed < fence_signalled)
		retired.push_back({previous, fence_signalled});
	else
		previous->Release();
	return true;
}

static bool create_engine_host()
{
	shim.shim_device = new ShimDevice();
	shim.shim_context = new ShimContext();

	shim.hacker_device = new HackerDevice(shim.shim_device, shim.shim_context);
	// Not HackerContextFactory: frame analysis reads back what the game
	// renders in ways the shim has no answer to yet
	shim.hacker_context = new HackerContext(shim.shim_device, shim.shim_context);
	shim.hacker_device->SetHackerContext(shim.hacker_context);
	// The constructor leaves it uninitialised, and the engine takes
	// anything but NULL for a D3D11 swap chain
	shim.hacker_device->SetHackerSwapChain(NULL);
	shim.hacker_context->SetHackerDevice(shim.hacker_device);

	shim.hacker_device->Create3DMigotoResources();
	shim.hacker_context->Bind3DMigotoResources();
	if (reload_host_resources) {
		reload_host_resources = false;
		FrameReloadConfig();
	} else if (!G->constants_run)
		shim.hacker_context->InitIniParams();

	if (ShimNative()) {
		VkLogInfo("HackerDevice %p and HackerContext %p created on the native Vulkan shim\n",
			shim.hacker_device, shim.hacker_context);
	} else {
		Dx12LogInfo("HackerDevice %p and HackerContext %p created on the D3D11 shim of ID3D12Device %p, commands go to ID3D12CommandQueue %p\n",
			shim.hacker_device, shim.hacker_context, shim.device, shim.queue);
	}
	shim_created = true;
	if (!ShimNative())
		Dx12WatchDevice(shim.device);

	// The shader overrides were read before the game was known to be
	// D3D12, and are not read again at the first present when
	// config_initialization_delay says not to
	if (G->gConfigInitialized && !G->gReloadConfigPending && IniDx12HashesProvisional()) {
		Dx12LogInfo("Reloading the configuration for API-specific shader override hashes\n");
		G->gReloadConfigPending = true;
	}
	return true;
}

bool ShimCreateNativeHost(bool hardware_adapter)
{
	if (dx12_shim)
		return ShimNative();
	shim = {};
	shim.backend = DX12_SHIM_BACKEND_VULKAN;
	shim.hardware_adapter = hardware_adapter;
	dx12_shim = &shim;
	return create_engine_host();
}

void ShimDetachNativeHost()
{
	if (ShimNative()) {
		dx12_shim = nullptr;
		shim_created = false;
		reload_host_resources = true;
	}
}

bool Dx12ShimCreate(Dx12Device *device, Dx12CommandQueue *queue, bool hardware_adapter)
{
	static bool failed;
	Allocator allocator = {};
	UINT type;

	if (VkShimDeviceActive()) {
		static bool reported;
		if (!reported) {
			Dx12LogInfo("Vulkan device selected the native backend, skipping D3D12 shim creation\n");
			reported = true;
		}
		return false;
	}
	if (dx12_shim)
		return true;
	if (failed)
		return false;
	failed = true;

	// A device wrapped before the game's D3D11 swap chain presented
	if (Dx12IsD3D11Game()) {
		Dx12LogInfo("The game presents with D3D11, leaving the D3D12 swap chain alone\n");
		return false;
	}

	// Our objects are created on the original device: they are not the
	// game's, so nothing about them belongs in what the proxies record.
	shim.backend = DX12_SHIM_BACKEND_D3D12;
	shim.device = device->mOrig;
	shim.hardware_adapter = hardware_adapter;
	shim.queue = queue->mOrig;

	if (shim.queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
		Dx12LogInfo("*** The swap chain's queue is not a direct queue, mods will not be applied\n");
		return false;
	}

	// The driver may present through D3D12 before the Vulkan device is known.
	// Keep its fence shareable so Vulkan can use the same engine later.
	HRESULT fence_hr = shim.device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence));
	if (FAILED(fence_hr))
		fence_hr = shim.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
	if (FAILED(fence_hr)
	    || FAILED(shim.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator.allocator)))
	    || FAILED(shim.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.allocator, NULL, IID_PPV_ARGS(&shim_list)))) {
		Dx12CheckDeviceRemoval(shim.device);
		Dx12LogInfo("*** Failed to create the command list for mods, they will not be applied\n");
		return false;
	}
	shim_list->SetName(L"3DMigoto mods");
	fence_event = CreateEvent(NULL, FALSE, FALSE, NULL);
	allocators.push_back(allocator);
	list_open = true;

	shim.device->AddRef();
	shim.queue->AddRef();
	residency_init();

	for (type = 0; type < D3D12_DESCRIPTOR_HEAP_TYPE_NUM_TYPES; type++)
		pools[type].increment = shim.device->GetDescriptorHandleIncrementSize((D3D12_DESCRIPTOR_HEAP_TYPE)type);
	view_pages.increment = pools[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV].increment;
	sampler_pages.increment = pools[D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER].increment;
	dx12_shim_view_increment = view_pages.increment;

	// Everything from here on finds the device through this
	dx12_shim = &shim;
	if (!Dx12ShimPipelineInit()) {
		Dx12CheckDeviceRemoval(shim.device);
		dx12_shim = NULL;
		return false;
	}

	return create_engine_host();
}
