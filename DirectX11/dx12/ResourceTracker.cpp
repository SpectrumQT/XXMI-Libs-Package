#include "ResourceTracker.h"
#include "../TextureDHash.h"

#include <algorithm>
#include <bit>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>

#include "BufferHash.h"

// {5D0C2A8E-93B4-4F0E-9C57-3E1B7A64D2F1}
static const GUID DestructionNotifierGuid = { 0x5d0c2a8e, 0x93b4, 0x4f0e, { 0x9c, 0x57, 0x3e, 0x1b, 0x7a, 0x64, 0xd2, 0xf1 } };

// D3D12 objects release the interfaces stored as their private data when they
// are destroyed, which is the only notification of that there is (this is how
// ReShade tracks resource lifetime as well).
class DestructionNotifier final : public IUnknown
{
	volatile LONG mRef;
	void *mObject;
	void (*mCallback)(void *object);

public:
	DestructionNotifier(void *object, void (*callback)(void *object)) :
		mRef(1), mObject(object), mCallback(callback)
	{}

	void Disarm()
	{
		mCallback = NULL;
	}

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override
	{
		if (!ppvObject)
			return E_POINTER;
		if (!IsEqualIID(riid, __uuidof(IUnknown))) {
			*ppvObject = NULL;
			return E_NOINTERFACE;
		}
		AddRef();
		*ppvObject = this;
		return S_OK;
	}

	ULONG STDMETHODCALLTYPE AddRef() override
	{
		return InterlockedIncrement(&mRef);
	}

	ULONG STDMETHODCALLTYPE Release() override
	{
		ULONG ref = InterlockedDecrement(&mRef);

		if (!ref) {
			if (mCallback)
				mCallback(mObject);
			delete this;
		}
		return ref;
	}
};

bool Dx12NotifyDestruction(ID3D12Object *object, REFGUID guid, void (*callback)(void *context), void *context)
{
	DestructionNotifier *notifier = new DestructionNotifier(context, callback);
	bool armed = SUCCEEDED(object->SetPrivateDataInterface(guid, notifier));

	if (!armed)
		notifier->Disarm();
	notifier->Release();
	return armed;
}

void Dx12NotifyDestruction(ID3D12Object *object, void (*callback)(void *object))
{
	Dx12NotifyDestruction(object, DestructionNotifierGuid, callback, object);
}

static SRWLOCK gone_lock = SRWLOCK_INIT;
static std::unordered_set<const void*> gone;

void Dx12KeepGone(void *storage)
{
	AcquireSRWLockExclusive(&gone_lock);
	gone.insert(storage);
	ReleaseSRWLockExclusive(&gone_lock);
}

bool Dx12IsGone(const void *object)
{
	bool result;

	AcquireSRWLockShared(&gone_lock);
	result = gone.count(object) != 0;
	ReleaseSRWLockShared(&gone_lock);
	return result;
}

struct ResourceShard {
	struct TileMappings {
		enum class Tile : uint8_t { Unmapped, Preserved, Remapped };
		std::array<D3D12_SUBRESOURCE_TILING, 16> tiling{};
		D3D12_TILE_SHAPE shape{};
		UINT standard = 0;
		std::vector<Tile> pages;
		UINT complete = 0;

		void init(ID3D12Device *device, ID3D12Resource *resource, UINT levels);
		UINT overlapping(UINT levels, UINT start, UINT count) const;
		void retain(DHashMipHistory &history, UINT mip, const D3D12_RESOURCE_DESC &desc) const;
		bool update(DHashMipHistory &history, const D3D12_RESOURCE_DESC &desc, UINT regions, const D3D12_TILED_RESOURCE_COORDINATE *starts,
			const D3D12_TILE_REGION_SIZE *sizes, UINT ranges, const D3D12_TILE_RANGE_FLAGS *flags, const UINT *counts);
	};
	struct DHashMipStates {
		DHashMipHistory history;
		std::array<LONG, 16> states;
		std::optional<UINT> last_gpu_write;
		std::unique_ptr<TileMappings> tiles;
	};
	std::unordered_map<ID3D12Resource*, DHashMipStates> mips;
	using ArraySlices = std::unordered_map<UINT, DHashMipHistory>;
	std::unordered_map<ID3D12Resource*, ArraySlices> arrays;
	SRWLOCK lock;
	std::unordered_map<ID3D12Resource*, Dx12ResourceInfo> resources;
};

// Resources are created and destroyed from several threads at once while
// textures stream in, hence more than one lock.
static ResourceShard shards[64];

struct BufferRange {
	UINT64 end;
	ID3D12Resource *resource;
	UINT64 serial;
	D3D12_RESOURCE_FLAGS flags;
};

static SRWLOCK buffer_lock = SRWLOCK_INIT;
static std::map<UINT64, BufferRange> buffers;

// The fast VA lookup keeps only one resource at an address. Placement
// checks also need older aliases, nested ranges and readback buffers.
struct PlacementIndex {
	using Start = std::pair<UINT64, UINT64>; // GPU address and resource serial
	std::map<UINT64, std::map<Start, UINT64>> ranges;
	std::unordered_map<ID3D12Heap*, size_t> opaque;
};

static std::shared_mutex placement_lock;
static std::unordered_map<Dx12Device*, PlacementIndex> placements;

static void add_placement(const Dx12ResourceInfo &info)
{
	if (!info.va && !info.placement)
		return;
	std::unique_lock lock(placement_lock);
	auto &index = placements[info.device];
	if (info.va) {
		auto &ranges = index.ranges[std::bit_ceil(info.desc.Width)];
		ranges.emplace(PlacementIndex::Start{info.va, info.serial}, info.va + info.desc.Width);
	} else
		++index.opaque[info.placement];
}

static void remove_placement(const Dx12ResourceInfo &info)
{
	if (!info.va && !info.placement)
		return;
	std::unique_lock lock(placement_lock);
	auto device = placements.find(info.device);
	auto &index = device->second;
	if (info.va) {
		auto group = index.ranges.find(std::bit_ceil(info.desc.Width));
		group->second.erase({info.va, info.serial});
		if (group->second.empty())
			index.ranges.erase(group);
	} else {
		auto heap = index.opaque.find(info.placement);
		if (!--heap->second)
			index.opaque.erase(heap);
	}
	if (index.ranges.empty() && index.opaque.empty())
		placements.erase(device);
}

// Each address depends on a hashed 64 KiB counter, a hashed 16 MiB counter,
// and the global counter. Updating only one tier bounds the work of stamping
// large buffers without invalidating unrelated addresses for every allocation.
const UINT VA_STAMP_SHIFT = 16;
const UINT64 VA_STAMP_MAX_SPAN = 256;
const UINT VA_COARSE_STAMP_SHIFT = 24;
const UINT64 VA_COARSE_STAMP_MAX_SPAN = 17;
static volatile LONG64 va_stamps[16384];
static volatile LONG64 va_coarse_stamps[4096];
static volatile LONG64 va_stamp_all;

static size_t va_stamp_index(UINT64 granule)
{
	return (granule * 0x9e3779b97f4a7c15ull) >> 50;
}

static volatile LONG64* va_stamp(UINT64 granule)
{
	return &va_stamps[va_stamp_index(granule)];
}

static volatile LONG64* va_coarse_stamp(UINT64 granule)
{
	return &va_coarse_stamps[(granule * 0x9e3779b97f4a7c15ull) >> 52];
}

// With buffer_lock held
static void stamp_buffer(UINT64 va, UINT64 end)
{
	UINT64 last_byte = end > va ? end - 1 : va;
	UINT64 first = va >> VA_STAMP_SHIFT, last = last_byte >> VA_STAMP_SHIFT;

	if (last - first < VA_STAMP_MAX_SPAN) {
		for (; first <= last; first++)
			InterlockedIncrement64(va_stamp(first));
		return;
	}
	first = va >> VA_COARSE_STAMP_SHIFT;
	last = last_byte >> VA_COARSE_STAMP_SHIFT;
	if (last - first < VA_COARSE_STAMP_MAX_SPAN) {
		for (; first <= last; first++)
			InterlockedIncrement64(va_coarse_stamp(first));
		return;
	}
	InterlockedIncrement64(&va_stamp_all);
}

UINT64 Dx12FindBufferStamp(UINT64 va)
{
	const volatile LONG64 *counters[DX12_VA_STAMP_COUNTERS];
	UINT64 stamp = 0;

	Dx12FindBufferStampCounters(va, counters);
	for (const volatile LONG64 *counter : counters)
		stamp += (UINT64)*counter;
	return stamp;
}

void Dx12FindBufferStampCounters(UINT64 va, const volatile LONG64 *counters[DX12_VA_STAMP_COUNTERS])
{
	counters[0] = &va_stamp_all;
	counters[1] = va_stamp(va >> VA_STAMP_SHIFT);
	counters[2] = va_coarse_stamp(va >> VA_COARSE_STAMP_SHIFT);
}

static volatile LONG64 resource_serial;

// See Dx12TextureStamp. Counted up with the lock of the resource's shard held.
static volatile LONG64 texture_stamps[4096];

static volatile LONG64* texture_stamp(ID3D12Resource *resource)
{
	return &texture_stamps[((UINT64)(uintptr_t)resource * 0x9e3779b97f4a7c15ull) >> 52];
}

UINT64 Dx12TextureStamp(ID3D12Resource *resource)
{
	return (UINT64)*texture_stamp(resource);
}

static ResourceShard* shard_of(ID3D12Resource *resource)
{
	return &shards[((UINT64)(uintptr_t)resource * 0x9e3779b97f4a7c15ull) >> 58];
}

static void resource_destroyed(void *object)
{
	ID3D12Resource *resource = (ID3D12Resource*)object;
	ResourceShard *shard = shard_of(resource);
	UINT64 va = 0;
	bool readback = false;

	AcquireSRWLockExclusive(&shard->lock);
	auto i = shard->resources.find(resource);
	if (i != shard->resources.end()) {
		va = i->second.va;
		readback = i->second.heap_type == D3D12_HEAP_TYPE_READBACK;
		remove_placement(i->second);
		shard->mips.erase(resource);
		if (i->second.desc.DepthOrArraySize > 1)
			shard->arrays.erase(resource);
		shard->resources.erase(i);
	}
	InterlockedIncrement64(texture_stamp(resource));
	ReleaseSRWLockExclusive(&shard->lock);

	if (va && !readback) {
		AcquireSRWLockExclusive(&buffer_lock);
		auto range = buffers.find(va);
		if (range != buffers.end() && range->second.resource == resource) {
			stamp_buffer(va, range->second.end);
			buffers.erase(range);
		}
		ReleaseSRWLockExclusive(&buffer_lock);
	}
	if (va)
		Dx12ForgetBufferHashes(resource);
}

// D3D12 takes a buffer, and a texture made for simultaneous access, back to
// COMMON once the ExecuteCommandLists it was used in is done on the GPU, and
// a buffer is made in COMMON whatever the state asked for. Our lists are
// executed by calls of their own, so for them that is the state it is in.
// Upload and readback memory keep the one state they are made with.
static bool decays(const Dx12ResourceInfo &info)
{
	return info.heap_type != D3D12_HEAP_TYPE_UPLOAD && info.heap_type != D3D12_HEAP_TYPE_READBACK
		&& (info.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
		 || (info.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS));
}

void Dx12TrackResource(REFIID riid, void **ppvResource, LONG initial_state, Dx12DHashTracking tracking,
	Dx12Device *device, ID3D12Heap *placement)
{
	ID3D12Resource *resource = NULL;
	D3D12_HEAP_PROPERTIES heap = {};
	Dx12ResourceInfo info = {};
	ResourceShard *shard;

	if (!ppvResource || !*ppvResource)
		return;
	if (FAILED(((IUnknown*)*ppvResource)->QueryInterface(IID_PPV_ARGS(&resource))))
		return;

	info.desc = resource->GetDesc();
	info.device = device;
	info.placement = placement;
	info.placed = tracking == Dx12DHashTracking::placed;
	info.serial = InterlockedIncrement64(&resource_serial);
	info.reserved = tracking == Dx12DHashTracking::reserved;
	if (!info.reserved && SUCCEEDED(resource->GetHeapProperties(&heap, NULL))) {
		info.heap_type = heap.Type;
		info.cpu_accessible = heap.Type == D3D12_HEAP_TYPE_UPLOAD
			|| heap.Type == D3D12_HEAP_TYPE_READBACK
			|| heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD
			|| (heap.Type == D3D12_HEAP_TYPE_CUSTOM && heap.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE);
	}
	if (info.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
		info.va = resource->GetGPUVirtualAddress();
	if (initial_state != DX12_STATE_UNKNOWN && decays(info) && info.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
		initial_state = D3D12_RESOURCE_STATE_COMMON;
	info.state = info.top_state = initial_state;

	const bool writable = info.desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	const bool track_mips = tracking != Dx12DHashTracking::none && info.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
	    && (!info.reserved || (!writable && info.desc.DepthOrArraySize == 1))
	    && info.desc.SampleDesc.Count == 1
	    && !(info.desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE));
	info.dhash_output = track_mips && info.desc.DepthOrArraySize == 1 && writable &&
		!(info.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS);

	shard = shard_of(resource);
	AcquireSRWLockExclusive(&shard->lock);
	auto [entry, inserted] = shard->resources.try_emplace(resource, info);
	add_placement(info);
	if (!inserted) {
		remove_placement(entry->second);
		entry->second = info;
	}
	shard->mips.erase(resource);
	if (!inserted)
		shard->arrays.erase(resource);
	// Arrays supply copy coverage only. Output views do not identify every written slice.
	if (track_mips && info.desc.DepthOrArraySize > 1 && !writable)
		shard->arrays.try_emplace(resource);
	// Subresource transitions are applied before the first upload or clear.
	// Only a single-mip output can recover its state from the resource alone.
	if (track_mips && info.desc.DepthOrArraySize == 1 && (!writable || (info.dhash_output && info.desc.MipLevels > 1))) {
		auto &mips = shard->mips[resource];
		mips.states.fill(info.state);
		if (info.reserved)
			mips.tiles = std::make_unique<ResourceShard::TileMappings>();
	}
	InterlockedIncrement64(texture_stamp(resource));
	ReleaseSRWLockExclusive(&shard->lock);

	if (info.va && info.heap_type != D3D12_HEAP_TYPE_READBACK) {
		AcquireSRWLockExclusive(&buffer_lock);
		// One that was at the address before and is still in the map
		// may have reached further
		auto previous = buffers.find(info.va);
		if (previous != buffers.end())
			stamp_buffer(info.va, previous->second.end);
		buffers[info.va] = { info.va + info.desc.Width, resource, info.serial, info.desc.Flags };
		stamp_buffer(info.va, info.va + info.desc.Width);
		ReleaseSRWLockExclusive(&buffer_lock);
	}

	Dx12NotifyDestruction(resource, resource_destroyed);

	resource->Release();
}

bool Dx12UniquePlacement(const Dx12ResourceInfo &buffer, UINT64 address, UINT64 bytes)
{
	if (!buffer.placement || !bytes || bytes > UINT64_MAX - address)
		return false;
	std::shared_lock lock(placement_lock);
	auto device = placements.find(buffer.device);
	if (device == placements.end() || device->second.opaque.contains(buffer.placement))
		return false;
	for (const auto &[width, ranges] : device->second.ranges) {
		// At or before address - width even the longest buffer ends before the query.
		UINT64 first = address >= width ? address - width + 1 : 0;
		for (auto it = ranges.lower_bound({first, 0}); it != ranges.end() && it->first.first < address + bytes; ++it)
			if (it->first.second != buffer.serial && it->second > address)
				return false;
	}
	return true;
}

static UINT64 lookup_resource(ID3D12Resource *resource, Dx12ResourceInfo *info)
{
	if (!resource)
		return 0;
	ResourceShard *shard = shard_of(resource);
	UINT64 serial = 0;
	AcquireSRWLockShared(&shard->lock);
	auto i = shard->resources.find(resource);
	if (i != shard->resources.end()) {
		serial = i->second.serial;
		if (info)
			*info = i->second;
	}
	ReleaseSRWLockShared(&shard->lock);
	return serial;
}

UINT64 Dx12ResourceSerial(ID3D12Resource *resource)
{
	return lookup_resource(resource, nullptr);
}

bool Dx12GetResourceInfo(ID3D12Resource *resource, Dx12ResourceInfo *info)
{
	return lookup_resource(resource, info) != 0;
}

bool Dx12FindReadbackBuffer(UINT64 va, ID3D12Resource **resource, Dx12ResourceInfo *info)
{
	bool found = false;

	for (ResourceShard &shard : shards) {
		AcquireSRWLockShared(&shard.lock);
		for (const auto &entry : shard.resources) {
			const Dx12ResourceInfo &candidate = entry.second;

			if (candidate.heap_type != D3D12_HEAP_TYPE_READBACK || !candidate.va
			    || va < candidate.va || va - candidate.va >= candidate.desc.Width)
				continue;
			if (found && (candidate.va < info->va || (candidate.va == info->va && candidate.serial <= info->serial)))
				continue;
			*resource = entry.first;
			*info = candidate;
			found = true;
		}
		ReleaseSRWLockShared(&shard.lock);
	}
	return found;
}

// The resources with Evict calls held back, each with a reference of ours so
// that Dx12TakeExpiredEvictions can pass those on whatever the game does with
// it. Taken after the lock of the resource's shard.
static SRWLOCK held_lock = SRWLOCK_INIT;
static std::unordered_set<ID3D12Resource*> held_resources;

// With the shard lock held, for the first Evict held back
static void hold(ID3D12Resource *resource)
{
	resource->AddRef();
	AcquireSRWLockExclusive(&held_lock);
	held_resources.insert(resource);
	ReleaseSRWLockExclusive(&held_lock);
}

// With the shard lock held, once none is held back any longer. The caller
// releases the reference after the shard lock.
static void unhold(ID3D12Resource *resource)
{
	AcquireSRWLockExclusive(&held_lock);
	held_resources.erase(resource);
	ReleaseSRWLockExclusive(&held_lock);
}

bool Dx12GameEvict(ID3D12Pageable *object, ULONGLONG read_since, bool (*reached)(UINT64 fence))
{
	// Only a key: a heap or another pageable is simply not found
	ID3D12Resource *resource = static_cast<ID3D12Resource*>(object);
	ResourceShard *shard = shard_of(resource);
	bool held = false;

	AcquireSRWLockExclusive(&shard->lock);
	auto i = shard->resources.find(resource);
	if (i != shard->resources.end()) {
		Dx12ResourceInfo &info = i->second;

		info.game_evicted = true;
		// Once one is held back, the rest wait for
		// Dx12TakeExpiredEvictions as well
		if (info.evictions_held || (info.read_time && (info.read_time >= read_since || !reached(info.read_fence)))) {
			if (!info.evictions_held++)
				hold(resource);
			held = true;
		}
	}
	ReleaseSRWLockExclusive(&shard->lock);
	return held;
}

void Dx12GameMadeResident(ID3D12Pageable *object, bool succeeded)
{
	ID3D12Resource *resource = static_cast<ID3D12Resource*>(object);
	ResourceShard *shard = shard_of(resource);

	AcquireSRWLockExclusive(&shard->lock);
	auto i = shard->resources.find(resource);
	if (i != shard->resources.end())
		i->second.game_evicted = !succeeded;
	ReleaseSRWLockExclusive(&shard->lock);
}

Dx12GameReadResult Dx12GameRead(ID3D12Resource *resource, ULONGLONG now, UINT64 fence, HRESULT (*make_resident)(ID3D12Pageable *object))
{
	ResourceShard *shard = shard_of(resource);
	Dx12GameReadResult result = DX12_GAME_READ_RESIDENT;

	// Held while making it resident, so that the game's own calls for it
	// come after and see whether that worked
	AcquireSRWLockExclusive(&shard->lock);
	auto i = shard->resources.find(resource);
	if (i != shard->resources.end()) {
		if (i->second.game_evicted && !i->second.evictions_held) {
			result = DX12_GAME_READ_FAILED;
			if (SUCCEEDED(make_resident(resource))) {
				i->second.evictions_held = 1;
				hold(resource);
				result = DX12_GAME_READ_RESTORED;
			}
		}
		// A read left out leaves what an earlier one did
		if (result != DX12_GAME_READ_FAILED) {
			i->second.read_time = now;
			i->second.read_fence = fence;
		}
	}
	ReleaseSRWLockExclusive(&shard->lock);
	return result;
}

void Dx12TakeExpiredEvictions(ULONGLONG read_before, bool (*reached)(UINT64 fence), std::vector<Dx12HeldEviction> *expired)
{
	std::vector<ID3D12Resource*> candidates;

	AcquireSRWLockShared(&held_lock);
	candidates.assign(held_resources.begin(), held_resources.end());
	ReleaseSRWLockShared(&held_lock);

	// Alive for the reference that is held with them
	for (ID3D12Resource *resource : candidates) {
		ResourceShard *shard = shard_of(resource);

		AcquireSRWLockExclusive(&shard->lock);
		auto i = shard->resources.find(resource);
		if (i != shard->resources.end() && i->second.evictions_held
		    && i->second.read_time < read_before && reached(i->second.read_fence)) {
			expired->push_back({ resource, i->second.evictions_held });
			i->second.evictions_held = 0;
			unhold(resource);
		}
		ReleaseSRWLockExclusive(&shard->lock);
	}
}

void Dx12ApplyTransition(ID3D12Resource *resource, UINT subresource, LONG state, bool copy_queue)
{
	ResourceShard *shard = shard_of(resource);

	AcquireSRWLockShared(&shard->lock);
	auto i = shard->resources.find(resource);
	if (i != shard->resources.end()) {
		const D3D12_RESOURCE_DESC *desc = &i->second.desc;

		if (state == DX12_STATE_COPY_ACCESS) {
			auto mips = shard->mips.find(resource);
			if (mips != shard->mips.end()) {
				for (unsigned mip = 0; mip < mips->second.states.size(); ++mip) {
					auto &current = mips->second.states[mip];
					if ((subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || mip == subresource)
					    && current != DX12_STATE_UNKNOWN)
						InterlockedExchange(&current, D3D12_RESOURCE_STATE_COMMON);
				}
			}
			ReleaseSRWLockShared(&shard->lock);
			return;
		}
		if (copy_queue && state != DX12_STATE_UNKNOWN && i->second.heap_type != D3D12_HEAP_TYPE_UPLOAD
		    && i->second.heap_type != D3D12_HEAP_TYPE_READBACK)
			state = D3D12_RESOURCE_STATE_COMMON;
		const bool decay = state != DX12_STATE_UNKNOWN && decays(i->second);
		auto mips = shard->mips.find(resource);
		if (mips != shard->mips.end()) {
			LONG after = decay ? D3D12_RESOURCE_STATE_COMMON : state;
			if (subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
				for (auto &current : mips->second.states)
					InterlockedExchange(&current, after);
			else if (subresource < mips->second.states.size())
				InterlockedExchange(&mips->second.states[subresource], after);
		}

		if (decay) {
			state = D3D12_RESOURCE_STATE_COMMON;
			subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		}

		if (subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES || !subresource)
			InterlockedExchange(&i->second.top_state, state);

		// A single state is all that is kept per resource, so a
		// transition of one subresource out of several leaves it
		// unknown. Depth stencil formats have a subresource per plane.
		if (subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES
		    && desc->Dimension != D3D12_RESOURCE_DIMENSION_BUFFER
		    && (desc->MipLevels != 1
		     || (desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D && desc->DepthOrArraySize != 1)
		     || (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
			state = DX12_STATE_UNKNOWN;

		InterlockedExchange(&i->second.state, state);
	}
	ReleaseSRWLockShared(&shard->lock);
}

void Dx12SetTextureDataHash(ID3D12Resource *resource, bool has_data_hash, uint32_t data_hash)
{
	ResourceShard *shard = shard_of(resource);

	AcquireSRWLockExclusive(&shard->lock);
	auto i = shard->resources.find(resource);
	if (i != shard->resources.end()) {
		i->second.hash_generation++;
		if (i->second.hash_pending || i->second.has_data_hash != has_data_hash || i->second.data_hash != data_hash) {
			i->second.hash_pending = false;
			i->second.has_data_hash = has_data_hash;
			i->second.data_hash = data_hash;
			InterlockedIncrement64(texture_stamp(resource));
		}
	}
	ReleaseSRWLockExclusive(&shard->lock);
}

UINT Dx12BeginTextureHash(ID3D12Resource *resource, UINT64 *serial)
{
	ResourceShard *shard = shard_of(resource);
	UINT generation = 0;

	AcquireSRWLockExclusive(&shard->lock);
	auto i = shard->resources.find(resource);
	if (i != shard->resources.end()) {
		if (!++i->second.hash_generation)
			i->second.hash_generation = 1;
		if (!i->second.hash_pending) {
			i->second.hash_pending = true;
			InterlockedIncrement64(texture_stamp(resource));
		}
		generation = i->second.hash_generation;
		*serial = i->second.serial;
	}
	ReleaseSRWLockExclusive(&shard->lock);

	return generation;
}

bool Dx12FinishTextureHash(ID3D12Resource *resource, UINT64 serial, UINT generation, bool known, bool has_data_hash, uint32_t data_hash)
{
	ResourceShard *shard = shard_of(resource);
	bool taken = false;

	AcquireSRWLockExclusive(&shard->lock);
	auto i = shard->resources.find(resource);
	if (i != shard->resources.end() && i->second.serial == serial
	    && i->second.hash_pending && i->second.hash_generation == generation) {
		i->second.hash_pending = false;
		if (known) {
			i->second.has_data_hash = has_data_hash;
			i->second.data_hash = has_data_hash ? data_hash : 0;
		}
		InterlockedIncrement64(texture_stamp(resource));
		taken = true;
	}
	ReleaseSRWLockExclusive(&shard->lock);

	return taken;
}

bool Dx12NoteTopMipUpload(ID3D12Resource *resource)
{
	ResourceShard *shard = shard_of(resource);
	UINT frame = dx12_frame;
	bool hash_it = true;

	AcquireSRWLockExclusive(&shard->lock);
	auto i = shard->resources.find(resource);
	if (i != shard->resources.end()) {
		Dx12ResourceInfo &info = i->second;

		if (info.top_uploaded && frame == info.top_upload_frame) {
			// Counted already
		} else if (info.top_uploaded && frame - info.top_upload_frame < DX12_HOT_FRAMES) {
			if (info.top_upload_hot < DX12_HOT_TEXTURE_LIMIT)
				info.top_upload_hot++;
		} else {
			info.top_upload_hot = 0;
		}
		info.top_uploaded = true;
		info.top_upload_frame = frame;
		hash_it = info.top_upload_hot < DX12_HOT_TEXTURE_LIMIT;
	}
	ReleaseSRWLockExclusive(&shard->lock);

	return hash_it;
}

void Dx12MarkCubeTexture(ID3D12Resource *resource)
{
	ResourceShard *shard = shard_of(resource);

	AcquireSRWLockExclusive(&shard->lock);
	auto i = shard->resources.find(resource);
	if (i != shard->resources.end() && !i->second.cube) {
		i->second.cube = true;
		InterlockedIncrement64(texture_stamp(resource));
	}
	ReleaseSRWLockExclusive(&shard->lock);
}

void ResourceShard::TileMappings::init(ID3D12Device *device, ID3D12Resource *resource, UINT levels)
{
	if (!pages.empty())
		return;
	UINT total = 0, count = levels;
	D3D12_PACKED_MIP_INFO packed{};
	device->GetResourceTiling(resource, &total, &packed, &shape, &count, 0, tiling.data());
	pages.resize(total);
	standard = packed.NumStandardMips;
	for (UINT i = standard; i < standard + packed.NumPackedMips; ++i)
		tiling[i] = {packed.NumTilesForPackedMips, 1, 1, packed.StartTileIndexInOverallResource};
}

UINT ResourceShard::TileMappings::overlapping(UINT levels, UINT start, UINT count) const
{
	UINT mask = 0;
	for (UINT mip = 0; mip < levels; ++mip) {
		const auto &t = tiling[mip];
		const UINT first = t.StartTileIndexInOverallResource;
		if (first < start + count && start < first + t.WidthInTiles * t.HeightInTiles)
			mask |= 1u << mip;
	}
	return mask;
}

UINT Dx12DHashTileMips(ID3D12Device *device, ID3D12Resource *resource,
	const D3D12_TILED_RESOURCE_COORDINATE &start, const D3D12_TILE_REGION_SIZE &size)
{
	auto *shard = shard_of(resource);
	AcquireSRWLockExclusive(&shard->lock);
	UINT mask = 0;
	auto found = shard->mips.find(resource);
	if (found != shard->mips.end() && found->second.tiles) {
		auto &tiles = *found->second.tiles;
		const UINT levels = shard->resources.at(resource).desc.MipLevels;
		tiles.init(device, resource, levels);
		if (start.Subresource < tiles.standard) {
			const auto &t = tiles.tiling[start.Subresource];
			UINT offset = t.StartTileIndexInOverallResource + start.Y * t.WidthInTiles + start.X;
			mask = size.UseBox ? 1u << start.Subresource : tiles.overlapping(levels, offset, size.NumTiles);
		}
		if (!mask)
			mask = (1u << levels) - 1;
	}
	ReleaseSRWLockExclusive(&shard->lock);
	return mask;
}

// Keep only pixels backed by unchanged tiles. Packed mips have no per-tile pixel layout.
void ResourceShard::TileMappings::retain(DHashMipHistory &history, UINT mip, const D3D12_RESOURCE_DESC &desc) const
{
	if (complete & (1u << mip))
		return;
	auto partial = history.partial.find(mip);
	if (!history.written[mip] && partial == history.partial.end())
		return;
	std::vector<DHashRect> kept;
	if (mip < standard && !pages.empty()) {
		const auto &t = tiling[mip];
		const UINT w = shape.WidthInTexels, h = shape.HeightInTexels;
		auto clip = [&](DHashRect rect) {
			for (UINT y = rect.top / h; y * h < rect.bottom; ++y) {
				const UINT row = t.StartTileIndexInOverallResource + y * t.WidthInTiles;
				for (UINT x = rect.left / w; x * w < rect.right;) {
					if (pages[row + x] != Tile::Preserved) {
						++x;
						continue;
					}
					const UINT begin = x++;
					while (x * w < rect.right && pages[row + x] == Tile::Preserved)
						++x;
					kept.push_back(rect.intersect({begin * w, y * h, x * w, (y + 1) * h}));
				}
			}
		};
		if (history.written[mip])
			clip(DHashMipHistory::bounds(UINT(desc.Width), desc.Height, mip));
		else
			for (auto rect : partial->second)
				clip(rect);
	}
	history.written[mip] = 0;
	if (kept.empty())
		history.partial.erase(mip);
	else
		history.partial[mip] = std::move(kept);
}

void Dx12DHashMapTiles(ID3D12Device *device, ID3D12Resource *resource, UINT regions,
	const D3D12_TILED_RESOURCE_COORDINATE *starts, const D3D12_TILE_REGION_SIZE *sizes,
	UINT ranges, const D3D12_TILE_RANGE_FLAGS *flags, const UINT *counts)
{
	auto *shard = shard_of(resource);
	AcquireSRWLockExclusive(&shard->lock);
	auto found = shard->mips.find(resource);
	if (found == shard->mips.end() || !found->second.tiles) {
		ReleaseSRWLockExclusive(&shard->lock);
		return;
	}
	auto &tiles = *found->second.tiles;
	auto &history = found->second.history;
	const auto &desc = shard->resources.at(resource).desc;
	tiles.init(device, resource, desc.MipLevels);
	if (!tiles.update(history, desc, regions, starts, sizes, ranges, flags, counts)) {
		tiles.pages.clear();
		tiles.complete = 0;
		history.partial.clear();
		history.written.fill(0);
		history.invalidated.fill(++history.generation);
	}
	ReleaseSRWLockExclusive(&shard->lock);
}

bool ResourceShard::TileMappings::update(DHashMipHistory &history, const D3D12_RESOURCE_DESC &desc, UINT regions,
	const D3D12_TILED_RESOURCE_COORDINATE *starts, const D3D12_TILE_REGION_SIZE *sizes,
	UINT ranges, const D3D12_TILE_RANGE_FLAGS *flags, const UINT *counts)
{
	// Resource regions and heap ranges partition the same tile stream independently.
	UINT range = 0, remaining = 0, changed = 0;
	for (UINT i = 0; i < regions; ++i) {
		const auto start = starts ? starts[i] : D3D12_TILED_RESOURCE_COORDINATE{};
		if (start.Subresource >= desc.MipLevels)
			return false;
		const auto &layout = tiling[start.Subresource];
		UINT offset = layout.StartTileIndexInOverallResource + start.Y * layout.WidthInTiles + start.X;
		const bool box = sizes && sizes[i].UseBox;
		const UINT rows = box ? sizes[i].Height : 1;
		const UINT width = sizes ? (box ? sizes[i].Width : sizes[i].NumTiles) : (starts ? 1 : UINT(pages.size()));
		for (UINT row = 0; row < rows; ++row, offset += layout.WidthInTiles) {
			if (offset > pages.size() || width > pages.size() - offset)
				return false;
			for (UINT at = offset; at < offset + width;) {
				while (!remaining && range < ranges) {
					remaining = counts ? counts[range] : UINT_MAX;
					++range;
				}
				if (!remaining)
					return false;
				const auto flag = flags ? flags[range - 1] : D3D12_TILE_RANGE_FLAG_NONE;
				const UINT length = (std::min)(remaining, offset + width - at);
				if (flag != D3D12_TILE_RANGE_FLAG_SKIP) {
					std::fill_n(pages.begin() + at, length, flag == D3D12_TILE_RANGE_FLAG_NONE ? Tile::Remapped : Tile::Unmapped);
					changed |= overlapping(desc.MipLevels, at, length);
				}
				at += length;
				remaining -= length;
			}
		}
	}
	complete &= ~changed;
	for (; changed; changed &= changed - 1) {
		const UINT mip = std::countr_zero(changed);
		retain(history, mip, desc);
		history.invalidated[mip] = ++history.generation;
		const auto &t = tiling[mip];
		auto first = pages.begin() + t.StartTileIndexInOverallResource;
		auto last = first + t.WidthInTiles * t.HeightInTiles;
		std::replace(first, last, Tile::Remapped, Tile::Preserved);
		if (std::find(first, last, Tile::Unmapped) == last)
			complete |= 1u << mip;
	}
	return true;
}

// The buffers found before, by the 64 KiB of address space asked about, for
// the threads recording: they ask for the buffers of every draw that are not
// the same from frame to frame, with the map behind a lock they all share.
// What a slot has goes while the stamp of where it was asked is the one taken
// before asking. seq is odd while a slot is being written.
struct alignas(64) FoundBuffer {
	volatile LONG seq;
	D3D12_RESOURCE_FLAGS flags;
	UINT64 granule, start, end, stamp, serial;
	ID3D12Resource *resource;
};
static FoundBuffer found_buffers[std::size(va_stamps)];

static UINT64 lookup_buffer(UINT64 va, ID3D12Resource **resource, UINT64 *offset, D3D12_RESOURCE_FLAGS *flags)
{
	FoundBuffer *slot, remembered;
	UINT64 stamp;
	UINT64 serial = 0;
	LONG seq;

	if (!va)
		return 0;

	stamp = Dx12FindBufferStamp(va);
	slot = &found_buffers[va_stamp_index(va >> VA_STAMP_SHIFT)];
	seq = slot->seq;
	if (!(seq & 1)) {
		remembered.granule = slot->granule;
		remembered.start = slot->start;
		remembered.end = slot->end;
		remembered.stamp = slot->stamp;
		remembered.serial = slot->serial;
		remembered.flags = slot->flags;
		remembered.resource = slot->resource;
		if (slot->seq == seq && remembered.granule == va >> VA_STAMP_SHIFT && remembered.stamp == stamp
		    && va >= remembered.start && va < remembered.end) {
			*resource = remembered.resource;
			*offset = va - remembered.start;
			if (flags)
				*flags = remembered.flags;
			return remembered.serial;
		}
	}

	AcquireSRWLockShared(&buffer_lock);
	auto i = buffers.upper_bound(va);
	if (i != buffers.begin()) {
		--i;
		if (va < i->second.end) {
			*resource = i->second.resource;
			*offset = va - i->first;
			remembered.start = i->first;
			remembered.end = i->second.end;
			serial = i->second.serial;
			remembered.flags = i->second.flags;
		}
	}
	ReleaseSRWLockShared(&buffer_lock);

	if (!serial)
		return 0;
	if (flags)
		*flags = remembered.flags;
	if (!(seq & 1) && InterlockedCompareExchange(&slot->seq, seq + 1, seq) == seq) {
		slot->granule = va >> VA_STAMP_SHIFT;
		slot->start = remembered.start;
		slot->end = remembered.end;
		slot->stamp = stamp;
		slot->serial = serial;
		slot->flags = remembered.flags;
		slot->resource = *resource;
		InterlockedExchange(&slot->seq, seq + 2);
	}

	return serial;
}

bool Dx12FindBuffer(UINT64 va, ID3D12Resource **resource, UINT64 *offset, UINT64 *serial)
{
	const UINT64 allocation = lookup_buffer(va, resource, offset, nullptr);
	if (serial)
		*serial = allocation;
	return allocation != 0;
}

UINT64 Dx12BufferSerial(UINT64 va, D3D12_RESOURCE_FLAGS *flags)
{
	ID3D12Resource *resource;
	UINT64 offset;
	return lookup_buffer(va, &resource, &offset, flags);
}

static DHashMipHistory copy_mip_history(ID3D12Resource *src, UINT &subresource)
{
	auto *shard = shard_of(src);
	AcquireSRWLockShared(&shard->lock);
	auto it = shard->mips.find(src);
	DHashMipHistory history;
	if (it != shard->mips.end())
		history = it->second.history;
	else if (auto array = shard->arrays.find(src); array != shard->arrays.end()) {
		const UINT levels = shard->resources.at(src).desc.MipLevels;
		auto slice = array->second.find(subresource / levels);
		if (slice != array->second.end())
			history = slice->second;
		subresource %= levels;
	}
	ReleaseSRWLockShared(&shard->lock);
	return history;
}

static auto writable_mips(ResourceShard *shard, ID3D12Resource *resource)
{
	auto found = shard->mips.find(resource);
	if (found != shard->mips.end())
		return found;
	auto info = shard->resources.find(resource);
	if (info == shard->resources.end() || !info->second.dhash_output)
		return found;
	auto entry = shard->mips.try_emplace(resource).first;
	entry->second.states.fill(info->second.state);
	return entry;
}

void Dx12DHashWritten(ID3D12Resource *resource, UINT mip, DHashRect dst, ID3D12Resource *src, UINT src_mip, DHashRect src_area)
{
	auto source = src ? copy_mip_history(src, src_mip) : DHashMipHistory{};
	auto *shard = shard_of(resource);
	AcquireSRWLockExclusive(&shard->lock);
	auto found = writable_mips(shard, resource);
	DHashMipHistory *history = nullptr;
	if (found != shard->mips.end())
		history = &found->second.history;
	else if (auto array = shard->arrays.find(resource); array != shard->arrays.end()) {
		const UINT levels = shard->resources.at(resource).desc.MipLevels;
		history = &array->second[mip / levels];
		mip %= levels;
	}
	if (history) {
		const auto &desc = shard->resources.at(resource).desc;
		history->update(mip, DHashMipHistory::bounds(UINT(desc.Width), desc.Height, mip), dst,
			history->generation + 1, &source, src_mip, src ? &src_area : nullptr);
		if (found != shard->mips.end() && found->second.tiles && mip < desc.MipLevels)
			found->second.tiles->retain(*history, mip, desc);
	}
	ReleaseSRWLockExclusive(&shard->lock);
}

void Dx12DHashOutput(ID3D12Resource *resource, UINT mip, bool cleared)
{
	auto *shard = shard_of(resource);
	AcquireSRWLockExclusive(&shard->lock);
	auto found = cleared ? writable_mips(shard, resource) : shard->mips.find(resource);
	if (found != shard->mips.end()) {
		auto &history = found->second.history;
		const UINT levels = shard->resources.at(resource).desc.MipLevels;
		++history.generation;
		if (!found->second.tiles)
			found->second.last_gpu_write = UINT(dx12_frame);
		for (UINT i = 0; i < levels; ++i) {
			if (mip != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES && mip != i)
				continue;
			history.partial.erase(i);
			history.invalidated[i] = history.generation;
			history.written[i] = cleared ? history.generation : 0;
		}
	} else if (auto array = shard->arrays.find(resource); array != shard->arrays.end()) {
		if (mip == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
			array->second.clear();
		else {
			const UINT levels = shard->resources.at(resource).desc.MipLevels;
			auto slice = array->second.find(mip / levels);
			if (slice != array->second.end()) {
				slice->second.written[mip % levels] = 0;
				slice->second.partial.erase(mip % levels);
			}
		}
	}
	ReleaseSRWLockExclusive(&shard->lock);
}

void Dx12DHashCopied(ID3D12Resource *dst, ID3D12Resource *src)
{
	DHashMipHistory copied;
	std::optional<ResourceShard::ArraySlices> slices;
	auto *source = shard_of(src);
	AcquireSRWLockShared(&source->lock);
	if (auto it = source->mips.find(src); it != source->mips.end())
		copied = it->second.history;
	else if (auto array = source->arrays.find(src); array != source->arrays.end())
		slices = array->second;
	ReleaseSRWLockShared(&source->lock);

	auto *dest = shard_of(dst);
	AcquireSRWLockExclusive(&dest->lock);
	auto found = writable_mips(dest, dst);
	if (found != dest->mips.end()) {
		auto &history = found->second.history;
		++history.generation;
		history.partial = std::move(copied.partial);
		for (size_t mip = 0; mip < history.written.size(); ++mip) {
			if (history.written[mip] && !copied.written[mip])
				history.invalidated[mip] = history.generation;
			history.written[mip] = copied.written[mip] ? history.generation : 0;
		}
		if (found->second.tiles) {
			const auto &desc = dest->resources.at(dst).desc;
			for (UINT mip = 0; mip < desc.MipLevels; ++mip)
				found->second.tiles->retain(history, mip, desc);
		}
	} else if (auto array = dest->arrays.find(dst); array != dest->arrays.end()) {
		if (slices)
			array->second = std::move(*slices);
		else
			array->second.clear();
	}
	ReleaseSRWLockExclusive(&dest->lock);
}

bool Dx12DHashMip(ID3D12Resource *resource, UINT64 serial, UINT preferred, UINT64 after, UINT first, UINT count,
	UINT *level, UINT64 *generation, LONG *state, UINT64 *invalidated, UINT64 *upload_version, const char **failure)
{
	auto *shard = shard_of(resource);
	AcquireSRWLockShared(&shard->lock);
	auto found = shard->mips.find(resource);
	int mip = -1;
	if (failure) *failure = "untracked_resource";
	if (found != shard->mips.end()) {
		const auto &info = shard->resources.at(resource);
		const auto &history = found->second.history;
		// Leave one full frame for recurring render and compute writes before scheduling a read.
		const bool recent = found->second.last_gpu_write && dx12_frame - *found->second.last_gpu_write <= 1;
		if (failure)
			*failure = info.serial != serial ? "resource_changed" : recent ? "output_write" : "no_initialized_mip";
		if (info.serial == serial && history.generation > after && !recent) {
			mip = history.select((UINT)info.desc.Width, info.desc.Height, info.desc.MipLevels, preferred, after, first, count);
			// Only fall back to a smaller mip if it is the finest one available.
			if (mip < 0 && preferred && count > 1) {
				mip = history.select((UINT)info.desc.Width, info.desc.Height, info.desc.MipLevels, 0, 0, first, count);
				if (mip >= 0 && history.written[mip] <= after)
					mip = -1;
			}
			if (mip >= 0 && info.dhash_output &&
			    (found->second.states[mip] & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
				D3D12_RESOURCE_STATE_RESOLVE_DEST))) {
				if (failure) *failure = found->second.states[mip] == DX12_STATE_UNKNOWN ? "unknown_state" : "output_state";
				mip = -1;
			}
			if (mip >= 0) {
				*level = mip;
				*state = found->second.states[mip];
				*generation = history.written[mip];
				if (invalidated) *invalidated = history.invalidated[mip];
				if (upload_version) *upload_version = history.generation;
			}
		}
	}
	ReleaseSRWLockShared(&shard->lock);
	return mip >= 0;
}
