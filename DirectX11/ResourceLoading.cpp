#include "lock.h"
#include "ResourceLoading.h"
#include "ShaderCache.h"
#include <winioctl.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <psapi.h>
#include <deque>
#include <list>
#include <utility>
#include <optional>
#include <queue>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "log.h"
#include "util.h"
#include "globals.h"
#include "profiling.h"
#include <DirectXTex.h>
#include "dx12/ShimDevice.h"
#include "vk/VkDrawPath.h"

#pragma region FileContents

// Idle read buffers, kept for the next file. A file bigger than the largest
// kept size goes into the one large buffer, which is freed once it has gone
// unused for a while: such files come in bursts when a mod is first drawn,
// and a fresh buffer costs more in page faults than the read itself.
static std::mutex read_buffers_lock;
static std::vector<std::pair<uint8_t*, size_t>> read_buffers;
static const size_t kept_read_buffers = 2;
// A 64 MB texture is 64 MB and the DDS header
static const size_t kept_read_buffer_size = 65 << 20;
static uint8_t *large_read_buffer = nullptr;
static size_t large_read_buffer_capacity = 0;
static ULONGLONG large_read_buffer_idle_since = 0;
static std::atomic<bool> large_read_buffer_kept{false};
static const size_t kept_large_read_buffer_size = 512 << 20;
static const ULONGLONG large_read_buffer_idle_ms = 5000;

// A file of two chunks or more is read by the thread pool as well as by the
// loading thread, which waits for it anyway. Copying out of the file cache is
// bound by one core, and a cold file is read at a higher queue depth:
static const size_t read_chunk_size = 1 << 20;

static size_t ReadBufferCapacity(size_t size)
{
	constexpr size_t mask = read_chunk_size - 1;
	return size > SIZE_MAX - mask ? size : (size + mask) & ~mask;
}

struct CachedSource {
	FileIdentity identity;
	std::shared_ptr<const uint8_t> bytes;
	size_t capacity;
	ULONGLONG used;
	D3D11_BUFFER_DESC buffer;
	unsigned hits = 0;
};
static std::mutex source_lock;
static std::list<CachedSource> sources;
static std::atomic<UINT64> source_limit{}, source_bytes{}, source_hits{};
static std::atomic<int> cache_mb{};
static unsigned cache_ms;
static std::atomic<unsigned> evict_percent{}, evict_idle_ms{};
static std::atomic<UINT64> suspended_bytes{}, restored_bytes{};

struct BufferUpload {
	CachedSource source;
	Microsoft::WRL::ComPtr<ID3D11Device> device;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	ULONGLONG requested;
};
static std::mutex upload_lock;
static std::shared_ptr<BufferUpload> pending_upload;
static std::atomic<bool> prepare_reload{}, uploading{};
static std::atomic<UINT64> uploads_started{}, uploads_used{};

static void CALLBACK UploadBuffer(PTP_CALLBACK_INSTANCE instance, void *module)
{
	FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
	std::shared_ptr<BufferUpload> job;
	{
		std::lock_guard lock(upload_lock);
		job = pending_upload;
	}
	if (job) {
		D3D11_SUBRESOURCE_DATA data = {job->source.bytes.get()};
		Microsoft::WRL::ComPtr<ID3D11Buffer> result;
		if (SUCCEEDED(job->device->CreateBuffer(&job->source.buffer, &data, &result))) {
			std::lock_guard lock(upload_lock);
			if (pending_upload == job)
				job->buffer = std::move(result);
		}
	}
	uploading = false;
}

static void PrepareReloadBuffer(ID3D11Device *device)
{
	// Shim uploads use the submission thread and its existing GPU queue.
	if (dx12_shim || uploading || (device->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED))
		return;
	D3D11_FEATURE_DATA_THREADING threading{};
	DXGI_QUERY_VIDEO_MEMORY_INFO gpu{};
	if (FAILED(device->CheckFeatureSupport(D3D11_FEATURE_THREADING, &threading, sizeof(threading)))
			|| !threading.DriverConcurrentCreates || !QueryLocalMemory(device, &gpu) || !gpu.Budget)
		return;
	auto job = std::make_shared<BufferUpload>();
	{
		std::lock_guard lock(source_lock);
		const CachedSource *best = nullptr;
		for (const auto &s : sources) {
			if (s.buffer.ByteWidth && (!best || s.hits >= best->hits)
					&& gpu.CurrentUsage + s.buffer.ByteWidth < gpu.Budget / 4 * 3)
				best = &s;
		}
		if (!best)
			return;
		job->source = *best;
	}
	job->device = device;
	job->requested = GetTickCount64();
	std::lock_guard lock(upload_lock);
	if (pending_upload || uploading)
		return;
	pending_upload = job;
	uploading = true;
	if (ShaderCache::submit_worker(UploadBuffer)) {
		++uploads_started;
	} else {
		uploading = false;
		pending_upload.reset();
	}
}

static ID3D11Buffer *TakePreparedBuffer(ID3D11Device *device, const FileIdentity &identity, const D3D11_BUFFER_DESC &desc)
{
	std::shared_ptr<BufferUpload> job;
	{
		std::lock_guard lock(upload_lock);
		if (!pending_upload || pending_upload->source.identity != identity || pending_upload->device.Get() != device
				|| memcmp(&pending_upload->source.buffer, &desc, sizeof(desc)))
			return nullptr;
		job = std::move(pending_upload);
	}
	// A demand load never waits for a driver call on a worker thread.
	if (job->buffer)
		++uploads_used;
	return job->buffer.Detach();
}

static void TrimSources(UINT64 limit, ULONGLONG now)
{
	for (auto it = sources.begin(); it != sources.end() && (source_bytes > limit || now >= it->used + cache_ms); ) {
		// The only remaining copy of a suspended buffer is not disposable.
		if (it->bytes.use_count() != 1) {
			++it;
			continue;
		}
		source_bytes -= it->capacity;
		it = sources.erase(it);
	}
}

static UINT64 SourceBudget(int size_mb)
{
	MEMORYSTATUSEX memory{sizeof(memory)};
	if (!size_mb || !GlobalMemoryStatusEx(&memory) || memory.dwMemoryLoad >= 85)
		return 0;
	const UINT64 available = std::min<UINT64>(memory.ullAvailPhys, memory.ullAvailPageFile);
	return std::min<UINT64>(UINT64(size_mb < 0 ? 256 : size_mb) << 20, available / 32);
}

void ConfigureResourceCache(int size_mb, unsigned percent, unsigned idle_seconds, unsigned cache_seconds)
{
	evict_percent = percent;
	evict_idle_ms = idle_seconds * 1000;
	std::shared_ptr<BufferUpload> cancelled;
	{
		std::lock_guard lock(upload_lock);
		cancelled = std::move(pending_upload);
	}
	std::lock_guard lock(source_lock);
	cache_ms = cache_seconds * 1000;
	cache_mb = size_mb;
	source_limit = SourceBudget(size_mb);
	TrimSources(source_limit, GetTickCount64());
	prepare_reload = source_limit && !sources.empty();
}

bool FileContents::reuse()
{
	if (!source_bytes.load(std::memory_order_relaxed))
		return false;
	std::lock_guard lock(source_lock);
	for (auto it = sources.begin(); it != sources.end(); ++it) {
		if (it->identity != identity)
			continue;
		cached = it->bytes;
		prepare_reload = false;
		data = cached.get();
		size = (size_t)identity.size;
		it->used = GetTickCount64();
		++it->hits;
		sources.splice(sources.end(), sources, it);
		++source_hits;
		return true;
	}
	return false;
}

void FileContents::retain(const D3D11_BUFFER_DESC &desc)
{
	const size_t required = ReadBufferCapacity(std::max<size_t>(size, desc.ByteWidth));
	if (!buffer || size < read_chunk_size || required > source_limit.load(std::memory_order_relaxed))
		return;
	// A pooled read can own many more committed pages than this file needs.
	if (required < capacity && VirtualFree(buffer + required, capacity - required, MEM_DECOMMIT))
		capacity = required;
	std::lock_guard lock(source_lock);
	if (capacity > source_limit || std::any_of(sources.begin(), sources.end(),
			[&](const CachedSource &s) { return s.identity == identity; }))
		return;
	const auto now = GetTickCount64();
	TrimSources(source_limit - capacity, now);
	if (source_bytes + capacity > source_limit)
		return;
	cached.reset(std::exchange(buffer, nullptr), [](uint8_t *p) { VirtualFree(p, 0, MEM_RELEASE); });
	sources.push_back({identity, cached, capacity, now, desc.ByteWidth == size ? desc : D3D11_BUFFER_DESC{}});
	source_bytes += capacity;
}
static const unsigned max_read_helpers = 3;

struct SplitRead
{
	HANDLE file;
	uint8_t *buffer;
	size_t size;
	const uint8_t *compare = nullptr;
	size_t offset = 0;
	std::atomic<size_t> next{0};
	std::atomic<DWORD> error{0};

	DWORD run();
};

static void ReadChunks(SplitRead *read)
{
	thread_local std::unique_ptr<uint8_t[]> scratch;
	if (read->compare && !scratch) {
		scratch.reset(new (std::nothrow) uint8_t[read_chunk_size]);
		if (!scratch) {
			read->error = ERROR_NOT_ENOUGH_MEMORY;
			return;
		}
	}
	HANDLE event = CreateEventW(NULL, TRUE, FALSE, NULL);

	if (!event) {
		DWORD expected = 0;
		read->error.compare_exchange_strong(expected, GetLastError());
		return;
	}

	for (;;) {
		size_t at = read->next.fetch_add(read_chunk_size);
		if (at >= read->size || read->error)
			break;

		DWORD len = (DWORD)std::min<size_t>(read_chunk_size, read->size - at), got = 0, error = 0;
		OVERLAPPED overlapped = {};
		overlapped.Offset = (DWORD)(read->offset + at);
		overlapped.OffsetHigh = (DWORD)(((uint64_t)read->offset + at) >> 32);
		overlapped.hEvent = event;

		uint8_t *dest = read->compare ? scratch.get() : read->buffer + at;
		BOOL ok = ReadFile(read->file, dest, len, &got, &overlapped);
		if (!ok && GetLastError() == ERROR_IO_PENDING)
			ok = GetOverlappedResult(read->file, &overlapped, &got, TRUE);
		if (!ok)
			error = GetLastError();
		else if (got != len)
			error = ERROR_HANDLE_EOF;
		else if (read->compare && memcmp(dest, read->compare + at, len))
			error = ERROR_CRC;
		if (error) {
			DWORD expected = 0;
			read->error.compare_exchange_strong(expected, error);
			break;
		}
	}
	CloseHandle(event);
}

static void CALLBACK ReadChunksCallback(PTP_CALLBACK_INSTANCE instance, void *context, PTP_WORK work)
{
	ReadChunks((SplitRead*)context);
}

static unsigned ReadHelpers()
{
	static unsigned helpers = std::min<unsigned>(max_read_helpers, std::max<unsigned>(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS), 1) - 1);
	return helpers;
}

// Returns 0 or the error of the first chunk that could not be read
DWORD SplitRead::run()
{
	PTP_WORK work = NULL;
	// Below two chunks a helper would cost more than it reads
	unsigned helpers = (unsigned)std::min<size_t>(ReadHelpers(), std::max<size_t>(size / read_chunk_size, 1) - 1);

	if (helpers)
		work = CreateThreadpoolWork(ReadChunksCallback, this, NULL);
	for (unsigned i = 0; work && i < helpers; i++)
		SubmitThreadpoolWork(work);

	ReadChunks(this);

	if (work) {
		// Helpers still reading are waited for. One that has not
		// started is cancelled: nothing is left for it to read.
		WaitForThreadpoolWorkCallbacks(work, TRUE);
		CloseThreadpoolWork(work);
	}
	return error;
}

static void ReleaseIdleReadBuffers(bool pressure)
{
	uint8_t *released = nullptr;
	decltype(read_buffers) idle;

	if (!pressure && !large_read_buffer_kept.load(std::memory_order_relaxed))
		return;

	{
		std::lock_guard<std::mutex> lock(read_buffers_lock);
		if (pressure)
			idle.swap(read_buffers);
		else if (!large_read_buffer || GetTickCount64() - large_read_buffer_idle_since < large_read_buffer_idle_ms)
			return;
		released = large_read_buffer;
		large_read_buffer = nullptr;
		large_read_buffer_capacity = 0;
		large_read_buffer_kept = false;
	}
	if (released)
		VirtualFree(released, 0, MEM_RELEASE);
	for (auto &buffer : idle)
		VirtualFree(buffer.first, 0, MEM_RELEASE);
}

FileContents::FileContents(const wchar_t *path)
{
	if (open(path))
		read();
}

bool FileContents::open(const wchar_t *path)
{
	Profiling::Spike::Scope spike(Profiling::Spike::RESOURCE_FILE_OPEN, path);
	BY_HANDLE_FILE_INFORMATION info;

	this->path = path;
	file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OVERLAPPED, NULL);
	if (file == INVALID_HANDLE_VALUE) {
		error = GetLastError();
		return false;
	}

	if (!GetFileInformationByHandle(file, &info)) {
		error = GetLastError();
		CloseHandle(file);
		file = INVALID_HANDLE_VALUE;
		return false;
	}
	identity.volume = info.dwVolumeSerialNumber;
	identity.index = (uint64_t)info.nFileIndexHigh << 32 | info.nFileIndexLow;
	identity.size = (uint64_t)info.nFileSizeHigh << 32 | info.nFileSizeLow;
	identity.write_time = (uint64_t)info.ftLastWriteTime.dwHighDateTime << 32 | info.ftLastWriteTime.dwLowDateTime;

	if (!identity.size || identity.size > (uint64_t)SIZE_MAX) {
		error = ERROR_FILE_INVALID;
		CloseHandle(file);
		file = INVALID_HANDLE_VALUE;
		return false;
	}
	return true;
}

// A writer can restore the original timestamp after an in-place edit.
// Query the version while the read handle still excludes writers.
bool FileContents::query_usn()
{
	alignas(USN_RECORD_V2) uint8_t data[sizeof(USN_RECORD_V2) + MAX_PATH * sizeof(wchar_t)];
	OVERLAPPED overlapped = {};
	DWORD bytes = 0;
	if (!DeviceIoControl(file, FSCTL_READ_FILE_USN_DATA, nullptr, 0, data, sizeof(data), &bytes, &overlapped)
			&& (GetLastError() != ERROR_IO_PENDING || !GetOverlappedResult(file, &overlapped, &bytes, TRUE)))
		return false;
	const auto *record = reinterpret_cast<const USN_RECORD_V2 *>(data);
	if (bytes < offsetof(USN_RECORD_V2, FileName) || record->MajorVersion != 2)
		return false;
	identity.usn = record->Usn;
	return identity.usn > 0;
}

bool FileContents::read_into(uint8_t *destination, size_t offset, size_t length) const
{
	if (offset > identity.size || length > identity.size - offset)
		return false;
	if (data) {
		memcpy(destination, data + offset, length);
		return true;
	}
	SplitRead read{ file, destination, length, nullptr, offset };
	return !read.run();
}

bool FileContents::read(size_t padded_size)
{
	if (file == INVALID_HANDLE_VALUE)
		return false;
	const size_t length = (size_t)identity.size;
	const size_t want = std::max<size_t>(length, padded_size);

	if (want <= kept_read_buffer_size) {
		std::lock_guard<std::mutex> lock(read_buffers_lock);
		auto best = read_buffers.end();
		for (auto i = read_buffers.begin(); i != read_buffers.end(); i++) {
			if (best == read_buffers.end() || i->second > best->second)
				best = i;
		}
		if (best != read_buffers.end()) {
			buffer = best->first;
			capacity = best->second;
			read_buffers.erase(best);
		}
	} else {
		std::lock_guard<std::mutex> lock(read_buffers_lock);
		if (large_read_buffer && large_read_buffer_capacity >= want) {
			buffer = large_read_buffer;
			capacity = large_read_buffer_capacity;
			large_read_buffer = nullptr;
			large_read_buffer_capacity = 0;
			large_read_buffer_kept = false;
		}
	}
	const bool fresh = capacity < want;
	if (fresh) {
		if (buffer)
			VirtualFree(buffer, 0, MEM_RELEASE);
		capacity = ReadBufferCapacity(want);
		buffer = (uint8_t*)VirtualAlloc(NULL, capacity, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
		if (!buffer) {
			capacity = 0;
			error = ERROR_NOT_ENOUGH_MEMORY;
			CloseHandle(file);
			file = INVALID_HANDLE_VALUE;
			return false;
		}
	}

	{
		Profiling::Spike::Scope spike(Profiling::Spike::RESOURCE_FILE_READ, path, length);
		spike.add_bytes(length);
		SplitRead read{ file, buffer, length };
		error = read.run();
	}
	CloseHandle(file);
	file = INVALID_HANDLE_VALUE;
	if (error)
		return false;

	if (!fresh && want > length)
		memset(buffer + length, 0, want - length);
	data = buffer;
	size = length;
	return true;
}

bool FileContents::equals(const FileContents &other) const
{
	SplitRead read{ file, nullptr, other.size, other.data };
	return identity.size == other.size && !read.run();
}

FileContents::~FileContents()
{
	if (file != INVALID_HANDLE_VALUE)
		CloseHandle(file);
	if (!buffer)
		return;

	if (capacity <= kept_read_buffer_size) {
		std::lock_guard<std::mutex> lock(read_buffers_lock);
		if (read_buffers.size() < kept_read_buffers) {
			read_buffers.push_back({ buffer, capacity });
			return;
		}
	} else if (capacity <= kept_large_read_buffer_size) {
		std::lock_guard<std::mutex> lock(read_buffers_lock);
		// Of two, the bigger one is kept
		if (large_read_buffer_capacity < capacity) {
			std::swap(buffer, large_read_buffer);
			std::swap(capacity, large_read_buffer_capacity);
		}
		large_read_buffer_idle_since = GetTickCount64();
		large_read_buffer_kept = true;
	}
	if (buffer)
		VirtualFree(buffer, 0, MEM_RELEASE);
}

#pragma endregion FileContents

#pragma region MappedFile

struct MemoryRangeEntry {
	PVOID VirtualAddress;
	SIZE_T NumberOfBytes;
};
typedef BOOL (WINAPI *PrefetchVirtualMemory_t)(HANDLE, ULONG_PTR, MemoryRangeEntry*, ULONG);

// Windows 8+; resolved at runtime so the DLL still loads on Windows 7,
// where the prefetch thread reads the files through a scratch buffer:
static PrefetchVirtualMemory_t GetPrefetchVirtualMemory()
{
	static PrefetchVirtualMemory_t fn = (PrefetchVirtualMemory_t)
		GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "PrefetchVirtualMemory");
	return fn;
}

typedef BOOL (WINAPI *SetThreadInformation_t)(HANDLE, THREAD_INFORMATION_CLASS, LPVOID, DWORD);

// Windows 8+ as well
static SetThreadInformation_t GetSetThreadInformation()
{
	static SetThreadInformation_t fn = (SetThreadInformation_t)
		GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadInformation");
	return fn;
}

// Read-only view of a whole file, only there so that prefetch() can ask the
// OS to read the file into its file cache at the thread's low I/O priority
// without copying it anywhere. That is a hint: the OS may read only part of
// the file, or nothing.
class MappedFile
{
public:
	explicit MappedFile(const wchar_t *path);
	~MappedFile();

	MappedFile(const MappedFile&) = delete;
	MappedFile& operator=(const MappedFile&) = delete;

	bool prefetch() const;

	const uint8_t *data = nullptr;
	size_t size = 0;

private:
	HANDLE file = INVALID_HANDLE_VALUE;
	HANDLE mapping = NULL;
};

MappedFile::MappedFile(const wchar_t *path)
{
	LARGE_INTEGER file_size;

	file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (file == INVALID_HANDLE_VALUE)
		return;

	if (!GetFileSizeEx(file, &file_size) || file_size.QuadPart <= 0
			|| (uint64_t)file_size.QuadPart > (uint64_t)SIZE_MAX)
		return;

	mapping = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
	if (!mapping)
		return;

	data = (const uint8_t*)MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
	if (!data)
		return;

	size = (size_t)file_size.QuadPart;
}

MappedFile::~MappedFile()
{
	if (data)
		UnmapViewOfFile(data);
	if (mapping)
		CloseHandle(mapping);
	if (file != INVALID_HANDLE_VALUE)
		CloseHandle(file);
}

bool MappedFile::prefetch() const
{
	PrefetchVirtualMemory_t fn = GetPrefetchVirtualMemory();
	MemoryRangeEntry range;

	if (!fn || !data)
		return false;

	range.VirtualAddress = (PVOID)data;
	range.NumberOfBytes = size;
	return fn(GetCurrentProcess(), 1, &range, 0) != FALSE;
}

#pragma endregion MappedFile

#pragma region SharedFileResources

bool CustomResource::ShareableFromFile(D3D11_BIND_FLAG effective_bind_flags)
{
	// Pool elements are reassigned by their pool, and a resource some
	// command list or the GPU writes into must stay private to its section:
	if (!G->share_duplicate_resources || written_by_command_list || pool || pool_index != -2)
		return false;

	return !(effective_bind_flags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL
				| D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_STREAM_OUTPUT));
}

static bool HasPNGsRGBChunk(const uint8_t *data, size_t size)
{
	size_t pos = 8;

	if (size < pos || memcmp(data, "\x89PNG\r\n\x1a\n", 8))
		return false;

	// Each chunk is a big endian length, a type, the data and a CRC. The
	// sRGB chunk must precede the first IDAT chunk:
	while (size - pos >= 8) {
		uint32_t chunk_size = ((uint32_t)data[pos] << 24) |
				      ((uint32_t)data[pos + 1] << 16) |
				      ((uint32_t)data[pos + 2] << 8) |
				      data[pos + 3];
		const uint8_t *chunk_type = data + pos + 4;
		if (!memcmp(chunk_type, "sRGB", 4))
			return true;
		if (!memcmp(chunk_type, "IDAT", 4) || size - pos < 12 || chunk_size > size - pos - 12)
			return false;
		pos += 8 + (size_t)chunk_size + 4;
	}
	return false;
}

// Only a filter. A resource at a different file identity is never reused
// without comparing every byte, even when the samples are identical.
static constexpr size_t sample_bytes = 1024;

static uint32_t ResourceFingerprint(const uint8_t *data, size_t size)
{
	if (size <= 3 * sample_bytes)
		return crc32c_hw(0, data, size);
	uint32_t crc = crc32c_hw(0, data, sample_bytes);
	crc = crc32c_hw(crc, data + (size - sample_bytes) / 2, sample_bytes);
	return crc32c_hw(crc, data + size - sample_bytes, sample_bytes);
}

enum class ResourceLoader { BUFFER, DDS, WIC };

struct SharedResourceKey
{
	ID3D11Device *device;
	ResourceLoader loader;
	UINT bind_flags;
	UINT misc_flags;
	CustomColorSpace color_space;
	UINT byte_width;
	UINT structure_stride;

	bool operator==(const SharedResourceKey &) const = default;
};

struct SharedEntry
{
	SharedResourceKey key;
	std::wstring path;
	FileIdentity identity;
	ID3D11Resource *resource;
	uint32_t hash;
	std::optional<uint32_t> full_hash;
	bool png_srgb;
	uint64_t serial;
	std::vector<FileIdentity> aliases;
	ULONGLONG last_read_request = 0;
};

static std::mutex shared_resources_lock;
static std::unordered_map<uint64_t, std::vector<SharedEntry>> shared_resources;

static ID3D11Resource *FindByIdentity(SharedResourceKey key, const FileIdentity &identity, bool detect_srgb)
{
	std::lock_guard<std::mutex> lock(shared_resources_lock);
	auto bucket = shared_resources.find(identity.size);
	if (bucket == shared_resources.end())
		return nullptr;

	for (const auto &entry : bucket->second) {
		if (detect_srgb)
			key.color_space = entry.png_srgb ? CustomColorSpace::SRGB : CustomColorSpace::DEFAULT;
		if (entry.key == key && (entry.identity == identity
				|| std::find(entry.aliases.begin(), entry.aliases.end(), identity) != entry.aliases.end())) {
			entry.resource->AddRef();
			return entry.resource;
		}
	}
	return nullptr;
}

// Keep the candidate alive while comparing outside both locks. Serial numbers
// survive removals and let a concurrent load publish another candidate.
struct ShareCandidate
{
	uint64_t serial = 0;
	std::wstring path;
	FileIdentity identity;
	Microsoft::WRL::ComPtr<ID3D11Resource> resource;
	std::optional<uint32_t> full_hash;
};

static bool NextCandidate(const SharedResourceKey &key, uint64_t size, uint32_t hash, ShareCandidate &candidate)
{
	std::lock_guard<std::mutex> lock(shared_resources_lock);
	auto bucket = shared_resources.find(size);
	if (bucket == shared_resources.end())
		return false;
	for (const auto &entry : bucket->second) {
		if (entry.serial > candidate.serial && entry.hash == hash && entry.key == key
				&& (!candidate.full_hash || !entry.full_hash || entry.full_hash == candidate.full_hash)) {
			candidate.serial = entry.serial;
			candidate.path = entry.path;
			candidate.identity = entry.identity;
			candidate.resource = entry.resource;
			return true;
		}
	}
	return false;
}

static bool MatchCandidate(const ShareCandidate &candidate, const FileContents &file)
{
	Profiling::Spike::Scope spike(Profiling::Spike::RESOURCE_FILE_SHARE, L"bytes", file.size);
	FileContents original;
	if (!original.open(candidate.path.c_str()) || !original.query_usn()
			|| original.identity != candidate.identity || !original.equals(file))
		return false;

	std::lock_guard<std::mutex> lock(shared_resources_lock);
	auto bucket = shared_resources.find(file.size);
	if (bucket == shared_resources.end())
		return false;
	for (auto &entry : bucket->second) {
		if (entry.serial != candidate.serial)
			continue;
		if (entry.identity != file.identity
				&& std::find(entry.aliases.begin(), entry.aliases.end(), file.identity) == entry.aliases.end())
			entry.aliases.push_back(file.identity);
		return true;
	}
	return false;
}

static void ShareFileResource(const SharedResourceKey &key, const std::wstring &path, const FileIdentity &identity,
		ID3D11Resource *resource, uint32_t hash, bool png_srgb, std::optional<uint32_t> full_hash = {})
{
	static uint64_t serial = 0;
	std::lock_guard<std::mutex> lock(shared_resources_lock);
	shared_resources[identity.size].push_back({ key, path, identity, resource, hash, full_hash, png_srgb, ++serial });
	resource->AddRef();
}

struct SuspendedBuffer {
	SharedResourceKey key;
	FileIdentity identity;
	uint32_t hash;
	std::shared_ptr<const uint8_t> bytes;
};

struct SourceRead {
	std::wstring path;
	FileIdentity identity;
	D3D11_BUFFER_DESC desc;
};
static std::optional<SourceRead> source_read;

static void CALLBACK ReadIdleBuffer(PTP_CALLBACK_INSTANCE instance, void *module)
{
	FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
	// The slot remains occupied until the callback finishes. It owns only
	// the source version, never a device or an INI section across reloads.
	FileContents file;
	const auto &request = *source_read;
	if (file.open(request.path.c_str()) && file.query_usn() && file.identity == request.identity && file.read())
		file.retain(request.desc);
	std::lock_guard lock(source_lock);
	source_read.reset();
}

static D3D11_BUFFER_DESC FileBufferDesc(const SharedResourceKey &key)
{
	return {key.byte_width, D3D11_USAGE_DEFAULT, key.bind_flags, 0, key.misc_flags, key.structure_stride};
}

// Called with source_lock held. Do not evict until the exact bytes are ready.
static void RequestIdleBuffer(SharedEntry &entry)
{
	const auto now = GetTickCount64();
	if (source_read || (entry.last_read_request && now < entry.last_read_request + 30000))
		return;
	UINT64 needed = ReadBufferCapacity(entry.key.byte_width);
	for (const auto &source : sources)
		if (source.bytes.use_count() > 1)
			needed += source.capacity;
	if (needed > source_limit)
		return;
	source_read.emplace(entry.path, entry.identity, FileBufferDesc(entry.key));
	entry.last_read_request = now;
	if (!ShaderCache::submit_worker(ReadIdleBuffer))
		source_read.reset();
}

static bool SuspendBuffer(CustomResource &file)
{
	// D3D11 can keep a resource alive internally without increasing its
	// public COM count for the view. Drop our idle view before counting.
	if (auto *view = file.file_buffer_view.Get()) {
		view->AddRef();
		if (view->Release() != 1)
			return false;
	}
	auto *resource = file.resource;
	{
		std::scoped_lock lock(shared_resources_lock, source_lock);
		auto bucket = shared_resources.find(file.buf_size);
		if (bucket == shared_resources.end())
			return false;
		auto &entries = bucket->second;
		auto entry = std::find_if(entries.begin(), entries.end(), [&](const SharedEntry &e) { return e.resource == resource; });
		if (entry == entries.end() || !entry->aliases.empty())
			return false;
		auto source = std::find_if(sources.begin(), sources.end(), [&](const CachedSource &s) { return s.identity == entry->identity; });
		if (source == sources.end()) {
			RequestIdleBuffer(*entry);
			return false;
		}
		file.file_buffer_view.Reset();
		// Only the section and this registry may hold the buffer.
		resource->AddRef();
		if (resource->Release() != 2)
			return false;
		file.suspended = std::make_shared<SuspendedBuffer>(entry->key, entry->identity, entry->hash, source->bytes);
		entries.erase(entry);
		if (entries.empty())
			shared_resources.erase(bucket);
	}
	file.resource = nullptr;
	file.device = nullptr;
	file.is_null = true;
	file.substantiated = false;
	resource->Release();
	resource->Release();
	suspended_bytes += file.buf_size;
	return true;
}

ID3D11Resource *CustomResource::RestoreBuffer(ID3D11Device *device)
{
	auto &saved = *suspended;
	saved.key.device = device;
	auto *restored = FindByIdentity(saved.key, saved.identity, false);
	if (!restored) {
		const auto desc = FileBufferDesc(saved.key);
		restored = TakePreparedBuffer(device, saved.identity, desc);
		if (!restored)
			restored = CreateBuffer(device, desc, saved.bytes.get());
		if (!restored)
			return nullptr;
		TrackResourceAllocation(restored, ResourceOrigin::File);
		if (dx12_shim && device == dx12_shim->shim_device && ShimNative())
			ShimResourceOf(restored)->read_only_file = true;
		ShareFileResource(saved.key, filename, saved.identity, restored, saved.hash, false);
	}
	buffer_restored = GetTickCount64();
	restored_bytes += buf_size;
	suspended.reset();
	return restored;
}

static auto TryLockFileBuffer(CustomResource &file)
{
	auto *lock = &file.file_buffer_mutex;
	return std::unique_ptr<SRWLOCK, decltype(&ReleaseSRWLockExclusive)>(
		TryAcquireSRWLockExclusive(lock) ? lock : nullptr, ReleaseSRWLockExclusive);
}

static void TrimFileBuffers(ID3D11Device *device, ULONGLONG now)
{
	const unsigned percent = evict_percent;
	if (!percent || (dx12_shim && device == dx12_shim->shim_device && !ShimNative()))
		return;
	DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
	if (!QueryLocalMemory(device, &memory) || !memory.Budget || memory.CurrentUsage <= memory.Budget / 100 * percent)
		return;
	if (!TryEnterCriticalSection(&G->mCriticalSection))
		return;
	std::unique_ptr<CRITICAL_SECTION, decltype(&LeaveCriticalSection)> config(&G->mCriticalSection, LeaveCriticalSection);
	std::vector<std::pair<ULONGLONG, CustomResource*>> cold;
	for (auto &[name, file] : customResources) {
		if (!file.IsShaderCopySource())
			continue;
		auto lock = TryLockFileBuffer(file);
		if (lock && file.direct_shader_buffer && file.device == device
				&& file.resource && file.buf_size >= read_chunk_size && file.buf_size <= source_limit
				&& file.buffer_last_use && now >= file.buffer_last_use + evict_idle_ms
				&& (!file.buffer_restored || now >= file.buffer_restored + 60000))
			cold.emplace_back(file.buffer_last_use, &file);
	}
	std::sort(cold.begin(), cold.end());
	for (auto [last_use, file] : cold) {
		auto lock = TryLockFileBuffer(*file);
		if (lock && file->buffer_last_use == last_use && file->resource && file->device == device && SuspendBuffer(*file))
			break;
	}
}

void ReleaseSharedFileResources(ID3D11Device *device)
{
	std::vector<ID3D11Resource*> released;

	{
		std::lock_guard<std::mutex> lock(shared_resources_lock);

		for (auto bucket = shared_resources.begin(); bucket != shared_resources.end(); ) {
			std::vector<SharedEntry> &entries = bucket->second;
			for (auto entry = entries.begin(); entry != entries.end(); ) {
				if (device && entry->key.device != device) {
					entry++;
					continue;
				}
				released.push_back(entry->resource);
				entry = entries.erase(entry);
			}
			if (entries.empty())
				bucket = shared_resources.erase(bucket);
			else
				bucket++;
		}
	}

	// Released outside the lock: the final Release() calls into the driver.
	for (ID3D11Resource *resource : released)
		resource->Release();
}

#pragma endregion SharedFileResources

#pragma region ResourceFilePrefetch

// Entries not used for this many consecutive sessions are dropped:
static const unsigned max_unused_sessions = 3;
static const wchar_t *prefetch_log_name = L"d3dx_resource_prefetch.txt";

// Path and the number of sessions since it was last used:
typedef std::vector<std::pair<std::wstring, unsigned>> ResourceFileLog;

static std::mutex file_log_lock;
// Kept open for the session. Every newly used file is appended as it is
// loaded, which is a small buffered write next to the read of the file
// itself and leaves nothing to save when the game exits or is killed:
static HANDLE file_log = INVALID_HANDLE_VALUE;
static std::unordered_map<std::wstring, bool> used_files;

static std::atomic<bool> prefetch_stop{false};

static std::wstring PrefetchLogPath()
{
	wchar_t path[MAX_PATH];

	GetModuleFileNameW(migoto_handle, path, MAX_PATH);
	wcsrchr(path, L'\\')[1] = 0;
	return std::wstring(path) + prefetch_log_name;
}

static bool AppendToFileLog(const std::wstring &path, unsigned age)
{
	std::string line = std::to_string(age) + "\t" + to_utf8(path) + "\n";
	LARGE_INTEGER start, zero = {};
	DWORD written = 0, error = ERROR_WRITE_FAULT;

	if (!SetFilePointerEx(file_log, zero, &start, FILE_CURRENT))
		return false;

	if (!WriteFile(file_log, line.data(), (DWORD)line.size(), &written, NULL))
		error = GetLastError();
	else if (written == line.size())
		return true;

	// Part of the line may have been written, which a later line would
	// otherwise be joined onto:
	if (SetFilePointerEx(file_log, start, NULL, FILE_BEGIN))
		SetEndOfFile(file_log);

	LogInfo("Failed to write %S: wrote %u of %u bytes, error %d\n",
			prefetch_log_name, written, (unsigned)line.size(), error);
	return false;
}

// Each line is "<sessions since last use>\t<path>". A file used again is
// appended a second time, so the lowest count of a path is the one that
// applies. Returns the most recently used files first, in the order they
// were needed:
static ResourceFileLog LoadResourceFileLog()
{
	std::wstring path = PrefetchLogPath();
	FileContents file(path.c_str());
	std::unordered_set<std::wstring> seen;
	ResourceFileLog lines, log;
	const char *p, *end, *line, *tab;

	if (!file.valid())
		return log;

	p = (const char*)file.data;
	end = p + file.size;
	while (p < end) {
		line = p;
		while (p < end && *p != '\n')
			p++;
		const char *line_end = p;
		if (p < end)
			p++;
		if (line_end > line && line_end[-1] == '\r')
			line_end--;

		tab = (const char*)memchr(line, '\t', line_end - line);
		if (!tab || tab + 1 >= line_end)
			continue;

		unsigned age = (unsigned)strtoul(line, NULL, 10);
		lines.emplace_back(from_utf8(std::string_view(tab + 1, line_end - tab - 1)), age);
	}

	std::stable_sort(lines.begin(), lines.end(),
			[](const ResourceFileLog::value_type &a, const ResourceFileLog::value_type &b) {
				return a.second < b.second;
			});
	for (auto &entry : lines) {
		if (seen.insert(entry.first).second)
			log.push_back(std::move(entry));
	}
	return log;
}

// Starts this session's list with the previous one aged by a session:
static void OpenResourceFileLog(const ResourceFileLog &previous)
{
	std::lock_guard<std::mutex> lock(file_log_lock);

	file_log = CreateFileW(PrefetchLogPath().c_str(), GENERIC_WRITE, FILE_SHARE_READ, NULL,
			CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (file_log == INVALID_HANDLE_VALUE) {
		LogInfo("Failed to write %S: %d\n", prefetch_log_name, GetLastError());
		return;
	}

	for (const auto &entry : previous) {
		if (entry.second < max_unused_sessions)
			AppendToFileLog(entry.first, entry.second + 1);
	}
}

static bool RecordResourceFileUse(const std::wstring &path)
{
	if (!G->prefetch_resource_files && (cache_mb != -1 || dx12_shim))
		return false;

	Profiling::Spike::Scope spike(Profiling::Spike::RESOURCE_FILE_RECORD, path.c_str());
	std::wstring plain = strip_long_path_prefix(path);
	std::lock_guard<std::mutex> lock(file_log_lock);

	auto [entry, first_use] = used_files.try_emplace(std::move(plain), false);
	bool &logged = entry->second;
	if (!logged && G->prefetch_resource_files && file_log != INVALID_HANDLE_VALUE)
		logged = AppendToFileLog(entry->first, 0);
	return !first_use;
}

static uint64_t ReadFileIntoCache(const wchar_t *path, std::vector<uint8_t> &scratch)
{
	if (GetPrefetchVirtualMemory()) {
		MappedFile file(path);
		if (file.prefetch())
			return file.size;
	}
	HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
			FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	DWORD read;

	if (f == INVALID_HANDLE_VALUE)
		return 0;

	uint64_t bytes = 0;
	scratch.resize(read_chunk_size);
	while (!prefetch_stop && ReadFile(f, scratch.data(), (DWORD)scratch.size(), &read, NULL) && read)
		bytes += read;
	CloseHandle(f);
	return bytes;
}

static void PrefetchFiles(const ResourceFileLog &log)
{
	std::vector<uint8_t> scratch;
	uint64_t bytes = 0;
	unsigned files = 0;
	ULONGLONG start = GetTickCount64();

	for (const auto &entry : log) {
		if (prefetch_stop)
			break;

		std::wstring path = long_path_for_open(entry.first);
		if (auto size = ReadFileIntoCache(path.c_str(), scratch)) {
			bytes += size;
			files++;
		}
	}

	LogInfo("Prefetched %u resource files (%llu MB) into the file cache in %llu ms\n",
			files, bytes >> 20, GetTickCount64() - start);
}

struct ResourcePrefetch
{
	ResourceFileLog history;
	std::vector<std::wstring> open_only;
	HMODULE module = nullptr;
};

static ResourcePrefetch *prefetching_history;

// The first read-capable open can take milliseconds even if no bytes are read.
// Do not pin a handle, block edits, or remember an identity across requests.
static void WarmFileOpens(const std::vector<std::wstring> &paths)
{
	const ULONGLONG start = GetTickCount64();
	unsigned opened = 0;
	for (const auto &path : paths) {
		if (prefetch_stop || GetTickCount64() - start > 10000)
			break;
		DWORD attributes = GetFileAttributesW(path.c_str());
		if (attributes == INVALID_FILE_ATTRIBUTES || attributes & (FILE_ATTRIBUTE_DIRECTORY
				| FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN
				| FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS))
			continue;

		HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
				nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_NO_RECALL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
		if (file != INVALID_HANDLE_VALUE) {
			CloseHandle(file);
			opened++;
		}
	}
	LogInfo("Opened %u of %zu unrecorded resource files without reading in %llu ms\n",
			opened, paths.size(), GetTickCount64() - start);
}

static DWORD WINAPI PrefetchThread(LPVOID param)
{
	auto *plan = static_cast<ResourcePrefetch*>(param);

	// Background mode lowers the CPU, I/O and memory priority of this
	// thread so that it yields to the game's own loading. The memory
	// priority goes back up: pages read at the lowest one are the first
	// the system takes back when the game allocates, so they were gone
	// again by the time a mod was first drawn.
	SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
	if (SetThreadInformation_t set_info = GetSetThreadInformation()) {
		MEMORY_PRIORITY_INFORMATION normal = { MEMORY_PRIORITY_NORMAL };
		set_info(GetCurrentThread(), ThreadMemoryPriority, &normal, sizeof(normal));
	}
	if (!plan->history.empty()) {
		PrefetchFiles(plan->history);
		std::lock_guard lock(file_log_lock);
		prefetching_history = nullptr;
	}
	if (!plan->open_only.empty())
		WarmFileOpens(plan->open_only);
	SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
	HMODULE module = plan->module;
	delete plan;

	// Releases the DLL reference taken in StartResourceFilePrefetch()
	// without returning into code that may be unmapped by that release.
	// It does not unwind either, so nothing here may still own memory:
	FreeLibraryAndExitThread(module, 0);
}

void StartResourceFilePrefetch(const std::wstring &directory, bool warm_opens)
{
	// The history can start at DLL initialization. With skip_early_includes_load
	// the declared paths are only available on the first full config load.
	static bool started = false;
	static bool includes_loaded = false;
	static std::unordered_set<std::wstring> seen;

	if (!G->prefetch_resource_files || includes_loaded)
		return;
	auto plan = std::make_unique<ResourcePrefetch>();
	if (!started) {
		started = true;
		plan->history = LoadResourceFileLog();
		OpenResourceFileLog(plan->history);
		for (const auto &[path, age] : plan->history)
			seen.insert(full_path_name(path));
	}
	includes_loaded = G->gConfigInitialized || !G->gSkipEarlyIncludesLoad;
	if (includes_loaded && warm_opens && directory.size() > 3 && directory[1] == L':'
			&& GetDriveTypeW(directory.substr(0, 3).c_str()) == DRIVE_FIXED) {
		for (const auto &[name, resource] : customResources) {
			if (resource.filename.empty() || resource.override_type == CustomResourceType::VIDEO)
				continue;
			auto path = full_path_name(resource.filename);
			if (path.starts_with(directory) && seen.insert(path).second)
				plan->open_only.push_back(long_path_for_open(path));
		}
	}
	if (includes_loaded)
		std::unordered_set<std::wstring>().swap(seen);
	if (plan->history.empty() && plan->open_only.empty())
		return;

	std::lock_guard lock(file_log_lock);
	if (prefetching_history) {
		prefetching_history->open_only = std::move(plan->open_only);
		return;
	}

	// The thread holds a reference on this DLL until it exits, so an
	// unload cannot unmap the code it is running (the thread releases it
	// with FreeLibraryAndExitThread):
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&PrefetchThread, &plan->module))
		return;
	auto *work = plan.release();
	if (!work->history.empty())
		prefetching_history = work;
	HANDLE thread = CreateThread(NULL, 0, PrefetchThread, work, 0, NULL);
	if (!thread) {
		prefetching_history = nullptr;
		FreeLibrary(work->module);
		delete work;
		return;
	}
	CloseHandle(thread);
}

// Called from DLL_PROCESS_DETACH. At process exit every other thread is
// already gone, and an unload through FreeLibrary only happens once the
// prefetch thread has dropped its reference, so there is nothing to wait
// for here.
void StopResourceFilePrefetch()
{
	prefetch_stop = true;
	if (file_log != INVALID_HANDLE_VALUE) {
		CloseHandle(file_log);
		file_log = INVALID_HANDLE_VALUE;
	}
}

#pragma endregion ResourceFilePrefetch

#pragma region WICCache

// The dimensions and DXGI format always come from the original WIC stream.
static constexpr size_t max_wic_source = 32 << 20;
static constexpr size_t max_wic_pixels = 64 << 20;
static constexpr size_t max_pending_wic_bytes = 160 << 20;
struct WicCacheStats
{
	uint64_t last_use = 0;
	double decode_ms = 0;
	unsigned hits = 0;
};

struct WicCacheWrite
{
	std::wstring path;
	std::vector<uint8_t> source;
	std::shared_ptr<DirectX::ScratchImage> image;
	double decode_ms;
	size_t written = 0;
	uint32_t crc = 0;
	HANDLE file = INVALID_HANDLE_VALUE;

	~WicCacheWrite()
	{
		if (file != INVALID_HANDLE_VALUE)
			CloseHandle(file);
	}
};

static std::mutex wic_writes_lock;
static std::deque<WicCacheWrite> wic_writes;
static size_t pending_wic_bytes;
static std::unordered_map<std::wstring, WicCacheStats> wic_stats;
static uint64_t wic_budget;
static std::wstring wic_directory;

static uint64_t WicCacheTime()
{
	FILETIME now;
	GetSystemTimeAsFileTime(&now);
	return (uint64_t)now.dwHighDateTime << 32 | now.dwLowDateTime;
}

// Readers validate the file directly. Writers hold the directory lock from
// the first enumeration through the rename, including across Presents.
struct WicCacheCleanup
{
	enum class Result { Pending, Ready, Failed };
	struct Victim {
		double score;
		uint64_t size;
		std::wstring path;
		bool operator<(const Victim &other) const { return score < other.score; }
	};

	HANDLE lock = INVALID_HANDLE_VALUE;
	HANDLE search = INVALID_HANDLE_VALUE;
	WIN32_FIND_DATAW data;
	std::priority_queue<Victim> victims;
	uint64_t bytes = 0;

	~WicCacheCleanup()
	{
		if (search != INVALID_HANDLE_VALUE)
			FindClose(search);
		if (lock != INVALID_HANDLE_VALUE)
			CloseHandle(lock);
	}

	void account(const std::wstring &replace, uint64_t now, unsigned &deletes);
	Result step(uint64_t incoming, const std::wstring &replace);
};

static std::optional<WicCacheCleanup> wic_cleanup;
static bool wic_trim_pending;

void WicCacheCleanup::account(const std::wstring &replace, uint64_t now, unsigned &deletes)
{
	if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
		return;
	std::wstring_view name(data.cFileName);
	const bool temporary = name.ends_with(L".bin.tmp");
	if (temporary)
		name.remove_suffix(4);
	if (!name.ends_with(L".bin"))
		return;
	name.remove_suffix(4);
	const bool legacy = name.starts_with(L"xxmi-wic-v1-") && name.size() == 13 && name.back() >= L'0' && name.back() <= L'7';
	if (!legacy && !(name.starts_with(L"xxmi-wic-v2-") && name.size() == 28
			&& name.find_first_not_of(L"0123456789abcdef", 12) == std::wstring_view::npos))
		return;

	std::wstring path = wic_directory + L"\\" + data.cFileName;
	if (temporary) {
		// Active writes deny deletion. Clean up abandoned files only at startup.
		if (replace.empty()) {
			DeleteFileW(path.c_str());
			++deletes;
		}
		return;
	}
	if (path == replace)
		return;

	const uint64_t size = (uint64_t)data.nFileSizeHigh << 32 | data.nFileSizeLow;
	bytes += size;
	const uint64_t modified = (uint64_t)data.ftLastWriteTime.dwHighDateTime << 32 | data.ftLastWriteTime.dwLowDateTime;
	const auto found = wic_stats.find(path);
	const auto stats = found == wic_stats.end() ? WicCacheStats{} : found->second;
	const double age = (double)(now - std::min<uint64_t>(now, std::max<uint64_t>(modified, stats.last_use)));
	const double cost = std::clamp(stats.decode_ms * (1 << 20) / std::max<double>(1, (double)size), 1., 8.);
	victims.push({age / (cost * (1 + std::min<unsigned>(stats.hits, 7))), size, std::move(path)});
}

WicCacheCleanup::Result WicCacheCleanup::step(uint64_t incoming, const std::wstring &replace)
{
	using namespace std::chrono;
	const auto deadline = steady_clock::now() + microseconds(500);
	if (lock == INVALID_HANDLE_VALUE) {
		lock = CreateFileW((wic_directory + L"\\xxmi-wic-writer.lock").c_str(), GENERIC_WRITE, 0, nullptr,
			OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
		if (lock == INVALID_HANDLE_VALUE)
			return GetLastError() == ERROR_SHARING_VIOLATION ? Result::Pending : Result::Failed;

		search = FindFirstFileExW((wic_directory + L"\\xxmi-wic-*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
		if (search == INVALID_HANDLE_VALUE)
			return GetLastError() == ERROR_FILE_NOT_FOUND ? Result::Ready : Result::Failed;
		bytes = incoming;
	}

	unsigned deletes = 0;
	const uint64_t now = WicCacheTime();
	while (search != INVALID_HANDLE_VALUE) {
		account(replace, now, deletes);
		if (!FindNextFileW(search, &data)) {
			if (GetLastError() != ERROR_NO_MORE_FILES)
				return Result::Failed;
			FindClose(search);
			search = INVALID_HANDLE_VALUE;
		}
		if (deletes >= 2 || steady_clock::now() >= deadline)
			return Result::Pending;
	}

	while (bytes > wic_budget) {
		if (victims.empty())
			return Result::Failed;
		const auto &victim = victims.top();
		if (DeleteFileW(victim.path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) {
			bytes -= victim.size;
			wic_stats.erase(victim.path);
		}
		victims.pop();
		if (++deletes >= 2 || steady_clock::now() >= deadline)
			return Result::Pending;
	}
	return Result::Ready;
}

void ConfigureWicCache(const std::wstring &directory, unsigned size_mb)
{
	std::lock_guard lock(wic_writes_lock);
	const uint64_t budget = (uint64_t)size_mb << 20;
	if (directory == wic_directory && wic_budget == budget)
		return;
	for (auto &job : wic_writes) {
		if (job.file != INVALID_HANDLE_VALUE) {
			CloseHandle(job.file);
			job.file = INVALID_HANDLE_VALUE;
			DeleteFileW((job.path + L".tmp").c_str());
		}
	}
	wic_writes.clear();
	pending_wic_bytes = 0;
	wic_stats.clear();
	wic_cleanup.reset();
	wic_directory = directory;
	wic_budget = budget;
	wic_trim_pending = budget && !directory.empty();
}

// A 4K image is 64 MiB. Limit disk writes to one chunk per Present so a
// cache miss doesn't add a whole image write to the first draw.
static void WriteWicCacheChunk()
{
	std::unique_lock lock(wic_writes_lock, std::try_to_lock);
	if (!lock)
		return;
	using Result = WicCacheCleanup::Result;
	if (wic_trim_pending) {
		if (!wic_cleanup)
			wic_cleanup.emplace();
		if (wic_cleanup->step(0, {}) != Result::Pending) {
			wic_cleanup.reset();
			wic_trim_pending = false;
		}
		return;
	}
	if (wic_writes.empty())
		return;

	auto &job = wic_writes.front();
	const std::wstring temp = job.path + L".tmp";
	Profiling::Spike::Scope spike(Profiling::Spike::RESOURCE_WIC_CACHE_WRITE, temp.c_str());
	DWORD done;
	bool ok = true;
	if (job.file == INVALID_HANDLE_VALUE) {
		job.file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		ok = job.file != INVALID_HANDLE_VALUE;
	}
	const size_t total = job.source.size() + job.image->GetPixelsSize();
	if (ok && job.written < total) {
		const bool source = job.written < job.source.size();
		const size_t offset = source ? job.written : job.written - job.source.size();
		const uint8_t *data = (source ? job.source.data() : job.image->GetPixels()) + offset;
		const size_t size = source ? job.source.size() : job.image->GetPixelsSize();
		const DWORD length = (DWORD)std::min<size_t>(size - offset, 2 << 20);
		ok = WriteFile(job.file, data, length, &done, nullptr) && done == length;
		if (ok) {
			spike.add_bytes(length);
			job.written += length;
			if (source)
				return;
			job.crc = crc32c_hw(job.crc, data, length);
			if (offset + length < size)
				return;
			ok = WriteFile(job.file, &job.crc, sizeof(job.crc), &done, nullptr) && done == sizeof(job.crc);
			if (ok)
				return;
		}
	}
	if (job.file != INVALID_HANDLE_VALUE) {
		if (ok) {
			if (!wic_cleanup)
				wic_cleanup.emplace();
			const auto result = wic_cleanup->step(total + sizeof(job.crc), job.path);
			if (result == Result::Pending)
				return;
			ok = result == Result::Ready;
		}
		CloseHandle(job.file);
		job.file = INVALID_HANDLE_VALUE;
		if (ok && MoveFileExW(temp.c_str(), job.path.c_str(), MOVEFILE_REPLACE_EXISTING))
			wic_stats[job.path] = { WicCacheTime(), job.decode_ms };
		else
			DeleteFileW(temp.c_str());
		wic_cleanup.reset();
	}
	pending_wic_bytes -= total;
	wic_writes.pop_front();
}

struct WicTexture
{
	std::unique_ptr<FileContents> cached;
	std::shared_ptr<DirectX::ScratchImage> decoded;
	double decode_ms = 0;
	std::wstring path;
	D3D11_TEXTURE2D_DESC desc = {};
	D3D11_SUBRESOURCE_DATA initial = {};

	void prepare(const SharedResourceKey &key, const FileContents &file);
	void store(const FileContents &file);
};

void WicTexture::prepare(const SharedResourceKey &key, const FileContents &file)
{
	using namespace DirectX;
	if (!G->SHADER_CACHE_PATH[0] || file.size > max_wic_source || file.size < 8
			|| (memcmp(file.data, "\x89PNG\r\n\x1a\n", 8) && memcmp(file.data, "\xff\xd8\xff", 3))
			|| key.device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0)
		return;

	// Match the DirectXTK single-frame, no-resize conversion. Leave other
	// formats, feature levels and device-specific fallbacks to DirectXTK.
	EnsureCOM();
	WIC_FLAGS flags = WIC_FLAGS_DITHER_DIFFUSION;
	if (key.color_space != CustomColorSpace::DEFAULT)
		flags |= WIC_FLAGS_IGNORE_SRGB;
	TexMetadata meta;
	if (FAILED(GetMetadataFromWICMemory(file.data, file.size, flags, meta))
			|| meta.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || meta.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
			|| (MakeLinear(meta.format) != DXGI_FORMAT_R8G8B8A8_UNORM && MakeLinear(meta.format) != DXGI_FORMAT_B8G8R8A8_UNORM))
		return;
	const size_t size = meta.width * meta.height * 4;
	if (size < (1 << 20) || size > max_wic_pixels)
		return;

	desc.Width = (UINT)meta.width;
	desc.Height = (UINT)meta.height;
	desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
	desc.Format = key.color_space == CustomColorSpace::SRGB ? MakeSRGB(meta.format) : meta.format;
	desc.BindFlags = key.bind_flags;
	desc.MiscFlags = key.misc_flags;
	UINT support;
	if (FAILED(key.device->CheckFormatSupport(desc.Format, &support)) || !(support & D3D11_FORMAT_SUPPORT_TEXTURE2D))
		return;

	initial.SysMemPitch = desc.Width * 4;
	initial.SysMemSlicePitch = (UINT)size;
	const size_t expected = file.size + size + sizeof(uint32_t);
	wchar_t name[32];
	swprintf_s(name, L"v2-%08x%08x.bin", (uint32_t)file.size, crc32c_hw(0, file.data, file.size));
	{
		std::lock_guard lock(wic_writes_lock);
		if (wic_directory.empty() || expected > wic_budget)
			return;
		path = wic_directory + L"\\xxmi-wic-" + name;
		for (const auto &job : wic_writes) {
			if (job.path == path && job.image->GetPixelsSize() == size
					&& !memcmp(job.source.data(), file.data, file.size)) {
				decoded = job.image;
				initial.pSysMem = decoded->GetPixels();
				path.clear();
				return;
			}
		}
	}

	const DWORD attributes = GetFileAttributesW(path.c_str());
	if (attributes != INVALID_FILE_ATTRIBUTES && !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
		Profiling::Spike::Scope spike(Profiling::Spike::RESOURCE_WIC_CACHE_READ, path.c_str());
		auto input = std::make_unique<FileContents>();
		if (input->open(path.c_str()) && input->identity.size == expected && input->read()
				&& !memcmp(input->data, file.data, file.size)) {
			const uint8_t *pixels = input->data + file.size;
			uint32_t crc;
			memcpy(&crc, pixels + size, sizeof(crc));
			if (crc == crc32c_hw(0, pixels, size)) {
				spike.add_bytes(size);
				initial.pSysMem = pixels;
				cached = std::move(input);
				std::lock_guard lock(wic_writes_lock);
				if (path.starts_with(wic_directory + L"\\xxmi-wic-")) {
					auto &entry = wic_stats[path];
					entry.last_use = WicCacheTime();
					entry.hits++;
				}
				return;
			}
		}
	}

	Profiling::Spike::Scope spike(Profiling::Spike::RESOURCE_WIC_DECODE, path.c_str());
	const auto start = std::chrono::steady_clock::now();
	decoded = std::make_shared<ScratchImage>();
	if (SUCCEEDED(LoadFromWICMemory(file.data, file.size, flags, nullptr, *decoded))
			&& decoded->GetPixelsSize() == size) {
		decode_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		initial.pSysMem = decoded->GetPixels();
		spike.add_bytes(size);
	}
}

void WicTexture::store(const FileContents &file)
{
	std::lock_guard lock(wic_writes_lock);
	const size_t bytes = file.size + decoded->GetPixelsSize();
	if (pending_wic_bytes + bytes > max_pending_wic_bytes || bytes + sizeof(uint32_t) > wic_budget
			|| !path.starts_with(wic_directory + L"\\xxmi-wic-")
			|| std::ranges::any_of(wic_writes, [&](const WicCacheWrite &job) { return job.path == path; }))
		return;
	auto &job = wic_writes.emplace_back();
	job.path = std::move(path);
	job.source.assign(file.data, file.data + file.size);
	job.image = std::move(decoded);
	job.decode_ms = decode_ms;
	pending_wic_bytes += bytes;
}

#pragma endregion WICCache

static std::atomic<bool> resource_stats;

struct ResourceTotals {
	std::atomic<UINT64> count{}, bytes{};
};
static ResourceTotals file_resources, copy_resources, generated_resources;

namespace {
struct Allocation : Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
	ResourceTotals &totals;
	UINT64 bytes;

	Allocation(ResourceTotals &totals, UINT64 bytes) : totals(totals), bytes(bytes)
	{
		totals.count++;
		totals.bytes += bytes;
	}

	~Allocation()
	{
		totals.count--;
		totals.bytes -= bytes;
	}
};
}

void ConfigureResourceStats(bool enabled)
{
	resource_stats = enabled;
}

void TrackResourceAllocation(ID3D11Resource *resource, ResourceOrigin origin)
{
	if (!resource_stats.load(std::memory_order_relaxed))
		return;
	static constexpr GUID guid = {0xec16c4fc, 0x6e09, 0x4853, {0x96, 0x3e, 0xcb, 0xb8, 0xd2, 0x8f, 0x7d, 0x11}};
	auto desc = ResourceDescInfo::Describe(resource);
	UINT64 bytes = desc.is_buffer() ? desc.width : 0;
	for (UINT i = 0; i < desc.mip_levels; ++i) {
		size_t row, slice;
		if (FAILED(DirectX::ComputePitch(desc.format, std::max<UINT>(1, desc.width >> i),
				std::max<UINT>(1, desc.height >> i), row, slice)))
			return;
		bytes += slice * std::max<UINT>(1, desc.depth >> i) * std::max<UINT>(1, desc.array_size) * desc.samples;
	}
	auto &totals = origin == ResourceOrigin::File ? file_resources :
		origin == ResourceOrigin::Copy ? copy_resources : generated_resources;
	auto allocation = Microsoft::WRL::Make<Allocation>(totals, bytes);
	if (allocation)
		resource->SetPrivateDataInterface(guid, allocation.Get());
}

bool QueryLocalMemory(ID3D11Device *device, DXGI_QUERY_VIDEO_MEMORY_INFO *info)
{
	if (dx12_shim && device == dx12_shim->shim_device)
		return ShimNative() ? VkModsLocalMemory(&info->CurrentUsage, &info->Budget) : Dx12ShimProcessMemory(info);
	Microsoft::WRL::ComPtr<IDXGIDevice> dxgi;
	Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
	Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
	return SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter))
		&& SUCCEEDED(adapter.As(&adapter3))
		&& SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, info));
}

void MaintainResourceFiles(ID3D11Device *device)
{
	bool pressure = false;
	if (prepare_reload.load(std::memory_order_relaxed) && prepare_reload.exchange(false))
		PrepareReloadBuffer(device);
	if ((cache_mb.load(std::memory_order_relaxed) || source_bytes.load(std::memory_order_relaxed))
			&& !(G->frame_no.load(std::memory_order_relaxed) % 60)) {
		const auto now = GetTickCount64();
		{
			std::lock_guard lock(source_lock);
			source_limit = SourceBudget(cache_mb);
			pressure = cache_mb && !source_limit;
			TrimSources(source_limit, now);
		}
		if (source_limit)
			TrimFileBuffers(device, now);
		std::shared_ptr<BufferUpload> expired;
		{
			std::lock_guard lock(upload_lock);
			if (pending_upload && (!source_limit || pending_upload->device.Get() != device || now > pending_upload->requested + 2000))
				expired = std::move(pending_upload);
		}
	}
	ReleaseIdleReadBuffers(pressure);
	WriteWicCacheChunk();
	if (!resource_stats.load(std::memory_order_relaxed))
		return;
	const unsigned frame = G->frame_no.load(std::memory_order_relaxed) + 1;
	if (frame > 4 && frame % 300)
		return;
	PROCESS_MEMORY_COUNTERS_EX memory{};
	GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory));
	DXGI_QUERY_VIDEO_MEMORY_INFO gpu{};
	const bool known = QueryLocalMemory(device, &gpu);
	LogInfo("  Resource source cache: %llu bytes, %llu limit, %llu hits\n", source_bytes.load(), source_limit.load(), source_hits.load());
	LogInfo("  Background buffer uploads: %llu requested, %llu used\n", uploads_started.load(), uploads_used.load());
	LogInfo("  File buffer bytes since startup: %llu suspended, %llu restored\n", suspended_bytes.load(), restored_bytes.load());
	UINT64 idle;
	{
		std::lock_guard lock(read_buffers_lock);
		idle = large_read_buffer_capacity;
		for (auto &buffer : read_buffers)
			idle += buffer.second;
	}
	LogInfo("Resource memory at frame %u (bytes): local %llu, budget %llu%s, private commit %zu, working set %zu, idle read buffers %llu\n",
		frame, gpu.CurrentUsage, gpu.Budget, known ? "" : " (unavailable)", memory.PrivateUsage, memory.WorkingSetSize, idle);
	LogInfo("  Live resource payload (count/bytes): file %llu/%llu, copy %llu/%llu, generated %llu/%llu\n",
		file_resources.count.load(), file_resources.bytes.load(), copy_resources.count.load(), copy_resources.bytes.load(),
		generated_resources.count.load(), generated_resources.bytes.load());
}

static ID3D11Resource *CreateFileTexture(const SharedResourceKey &key, const std::wstring &path,
		const FileContents &file, const WicTexture *wic)
{
	EnsureCOM();
	const bool dds = key.loader == ResourceLoader::DDS;
	LogInfoW(L"Loading custom resource %s as %s, bind_flags=0x%03x\n",
			path.c_str(), dds ? L"DDS" : L"WIC", key.bind_flags);
	Profiling::Spike::Scope spike(dds ? Profiling::Spike::RESOURCE_FILE_DDS : Profiling::Spike::RESOURCE_FILE_WIC, path.c_str());
	spike.add_bytes(file.size);
	ID3D11Resource *resource = nullptr;
	if (wic && wic->initial.pSysMem) {
		ID3D11Texture2D *texture = nullptr;
		if (SUCCEEDED(key.device->CreateTexture2D(&wic->desc, &wic->initial, &texture)))
			return texture;
	}
	HRESULT hr = dds
		? DirectX::CreateDDSTextureFromMemoryEx(key.device, file.data, file.size, 0, D3D11_USAGE_DEFAULT,
				key.bind_flags, 0, key.misc_flags, (DirectX::DDS_LOADER_FLAGS)key.color_space, &resource, nullptr, nullptr)
		: DirectX::CreateWICTextureFromMemoryEx(key.device, file.data, file.size, 0, D3D11_USAGE_DEFAULT,
				key.bind_flags, 0, key.misc_flags, (DirectX::WIC_LOADER_FLAGS)key.color_space, &resource, nullptr);
	if (FAILED(hr)) {
		LogOverlayW(LOG_WARNING, L"Failed to load custom texture resource %ls: 0x%x\n", strip_long_path_prefix(path).c_str(), hr);
		return nullptr;
	}
	return resource;
}

// The shim owns both the destination and the upload queue. For plain GPU
// buffers and tightly packed BC textures it can read straight into the transfer
// allocation. Keep the ordinary loader for CPU shadows, conversions and padding.
static ID3D11Resource *UploadFile(const SharedResourceKey &key, const D3D11_BUFFER_DESC &buffer,
		const FileContents &file, const uint8_t *header)
{
	using namespace DirectX;
	if (key.loader == ResourceLoader::BUFFER) {
		Microsoft::WRL::ComPtr<ID3D11Buffer> result;
		if (FAILED(key.device->CreateBuffer(&buffer, nullptr, &result)))
			return nullptr;
		auto *r = ShimResourceOf(result.Get());
		if (r->cpu_only || !ShimUploadFile(r, file, 0, buffer.ByteWidth))
			return nullptr;
		r->shadow_version = r->version;
		return result.Detach();
	}

	TexMetadata meta;
	DDSMetaData format;
	if (FAILED(GetMetadataFromDDSMemoryEx(header, sample_bytes, DDS_FLAGS_NONE, meta, &format))
			|| !IsCompressed(meta.format) || IsTypeless(meta.format) || meta.dimension != TEX_DIMENSION_TEXTURE2D
			|| meta.arraySize != 1 || meta.IsCubemap() || meta.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
			|| meta.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || meta.mipLevels > D3D11_REQ_MIP_LEVELS
			|| meta.width % 4 || meta.height % 4)
		return nullptr;

	const size_t offset = format.IsDX10() ? 148 : 128;
	size_t total = offset;
	size_t pitch[D3D11_REQ_MIP_LEVELS], bytes[D3D11_REQ_MIP_LEVELS];
	for (size_t i = 0; i < meta.mipLevels; ++i) {
		if (FAILED(ComputePitch(meta.format, std::max<size_t>(1, meta.width >> i),
				std::max<size_t>(1, meta.height >> i), pitch[i], bytes[i])))
			return nullptr;
		total += bytes[i];
	}
	if (!meta.mipLevels || total != file.identity.size || pitch[0] % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT)
		return nullptr;

	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = (UINT)meta.width;
	desc.Height = (UINT)meta.height;
	desc.Format = key.color_space == CustomColorSpace::SRGB ? MakeSRGB(meta.format)
		: key.color_space == CustomColorSpace::LINEAR ? MakeLinear(meta.format) : meta.format;
	desc.ArraySize = desc.SampleDesc.Count = 1;
	desc.MipLevels = (UINT)meta.mipLevels;
	desc.BindFlags = key.bind_flags;
	Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
	if (FAILED(key.device->CreateTexture2D(&desc, nullptr, &texture)))
		return nullptr;
	// Small mips can require padding between rows or between levels.
	const size_t tail = total - offset - bytes[0];
	std::unique_ptr<uint8_t[]> data;
	if (tail) {
		data.reset(new (std::nothrow) uint8_t[tail]);
		if (!data || !file.read_into(data.get(), offset + bytes[0], tail))
			return nullptr;
	}
	auto *r = ShimResourceOf(texture.Get());
	if (!ShimUploadFile(r, file, offset, bytes[0]))
		return nullptr;
	size_t at = 0;
	for (UINT i = 1; i < desc.MipLevels; ++i) {
		if (!ShimWriteSubresource(r, i, data.get() + at, (UINT)pitch[i], (UINT)bytes[i]))
			return nullptr;
		at += bytes[i];
	}
	return texture.Detach();
}

ID3D11Resource *CustomResource::LoadFile(ID3D11Device *device, bool buffer, bool allow_direct)
{
	ResourceLoader loader = ResourceLoader::BUFFER;
	if (!buffer) {
		if (override_bind_flags != CustomResourceBindFlags::INVALID)
			bind_flags = (D3D11_BIND_FLAG)override_bind_flags;
		if (override_misc_flags != ResourceMiscFlags::INVALID)
			misc_flags = (D3D11_RESOURCE_MISC_FLAG)override_misc_flags;
		const size_t dot = filename.rfind(L'.');
		loader = dot != std::wstring::npos && !_wcsicmp(filename.c_str() + dot, L".dds")
			? ResourceLoader::DDS : ResourceLoader::WIC;
	}

	FileContents file;
	const wchar_t *kind = buffer ? L"buffer" : L"texture";
	if (!file.open(filename.c_str())) {
		LogOverlayW(LOG_WARNING, L"Failed to load custom %ls resource %ls: %d\n", kind, strip_long_path_prefix(filename).c_str(), file.error);
		return nullptr;
	}
	if (buffer && file.identity.size > UINT_MAX) {
		LogOverlayW(LOG_WARNING, L"Custom buffer resource %ls is too large\n", strip_long_path_prefix(filename).c_str());
		return nullptr;
	}

	auto desc = buffer ? BufferDesc((UINT)file.identity.size) : D3D11_BUFFER_DESC{};
	// The only consumer would copy the entire file into an SRV of this
	// layout. No other target may observe the original buffer descriptor.
	if (allow_direct && IsShaderCopySource()
			&& ShareableFromFile(bind_flags) && !bind_flags && !misc_flags
			&& override_bind_flags == CustomResourceBindFlags::INVALID && override_misc_flags == ResourceMiscFlags::INVALID
			&& override_format == (DXGI_FORMAT)-1 && override_array == -1 && override_byte_width == -1
			&& desc.ByteWidth && desc.StructureByteStride && !(desc.StructureByteStride % 4)
			&& desc.StructureByteStride <= D3D11_REQ_MULTI_ELEMENT_STRUCTURE_SIZE_IN_BYTES
			&& !(desc.ByteWidth % desc.StructureByteStride)) {
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		direct_shader_buffer = true;
	}
	SharedResourceKey key{ device, loader, buffer ? desc.BindFlags : (UINT)bind_flags,
		buffer ? desc.MiscFlags : (UINT)misc_flags, buffer ? CustomColorSpace::DEFAULT : override_color_space,
		desc.ByteWidth, desc.StructureByteStride };
	const bool read_only = ShareableFromFile((D3D11_BIND_FLAG)key.bind_flags);
	const bool share = read_only && file.query_usn();
	auto register_file = [&](ID3D11Resource *resource) {
		TrackResourceAllocation(resource, ResourceOrigin::File);
		if (read_only && dx12_shim && device == dx12_shim->shim_device && ShimNative())
			ShimResourceOf(resource)->read_only_file = true;
	};
	const bool detect_srgb = loader == ResourceLoader::WIC && key.color_space == CustomColorSpace::DEFAULT
		&& G->gForceDetectColorSpace;
	ID3D11Resource *result = share ? FindByIdentity(key, file.identity, detect_srgb) : nullptr;
	const size_t length = (size_t)file.identity.size;
	if (!result && share && desc.ByteWidth <= length)
		file.reuse();
	const bool keep_source = direct_shader_buffer && share && cache_mb > 0 && length <= source_limit && ShimNative();
	bool direct = !result && !keep_source && length >= 2 * read_chunk_size && dx12_shim && device == dx12_shim->shim_device
		&& (buffer ? desc.ByteWidth == length && desc.Usage == D3D11_USAGE_DEFAULT
			&& !(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER)
			&& !(G->extended_rendering && (desc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER)))
			: loader == ResourceLoader::DDS && key.bind_flags == D3D11_BIND_SHADER_RESOURCE && !key.misc_flags);
	uint8_t samples[3 * sample_bytes];
	if (direct && (!buffer || share))
		direct = file.read_into(samples, 0, sample_bytes);
	if (direct && share)
		direct = file.read_into(samples + sample_bytes, (length - sample_bytes) / 2, sample_bytes)
			&& file.read_into(samples + 2 * sample_bytes, length - sample_bytes, sample_bytes);
	// The shim serializes its own command recording. Do not hold the shared
	// D3D11 creation lock while waiting for disk I/O into its upload pages.
	if (direct) {
		const uint32_t hash = share ? crc32c_hw(0, samples, sizeof(samples)) : 0;
		ShareCandidate candidate;
		if (!share || !NextCandidate(key, length, hash, candidate)) {
			Profiling::Spike::Scope spike(Profiling::Spike::RESOURCE_FILE_UPLOAD, filename.c_str(), length);
			if (auto *uploaded = UploadFile(key, desc, file, samples)) {
				register_file(uploaded);
				spike.add_bytes(length);
				if (share)
					ShareFileResource(key, filename, file.identity, uploaded, hash, false);
				RecordResourceFileUse(filename);
				if (buffer)
					buf_size = desc.ByteWidth;
				return uploaded;
			}
		}
	}
	if (!result && !file.valid() && !file.read(desc.ByteWidth)) {
		LogOverlayW(LOG_WARNING, L"Failed to load custom %ls resource %ls: %d\n", kind, strip_long_path_prefix(filename).c_str(), file.error);
		return nullptr;
	}
	const uint32_t hash = !result && share ? ResourceFingerprint(file.data, length) : 0;
	const bool repeated = RecordResourceFileUse(filename);
	if (!result && share && (cache_mb > 0 || (repeated && !dx12_shim)))
		file.retain(desc);
	if (buffer)
		buf_size = (UINT)file.identity.size;

	const bool png_srgb = !result && loader == ResourceLoader::WIC && (share || detect_srgb)
		&& HasPNGsRGBChunk(file.data, file.size);
	if (detect_srgb && png_srgb)
		key.color_space = CustomColorSpace::SRGB;

	ShareCandidate candidate;
	std::optional<WicTexture> wic;
	bool reused = result != nullptr;
	while (!reused) {
		{
			CriticalSectionGuard(&resource_creation_mode_lock);
			const bool compare = share && NextCandidate(key, length, hash, candidate);
			const bool prepare = !wic && loader == ResourceLoader::WIC && G->cache_wic_textures;
			if (!compare && !prepare) {
				if (buffer && share && source_limit.load(std::memory_order_relaxed))
					result = TakePreparedBuffer(device, file.identity, desc);
				if (!result)
					result = buffer ? CreateBuffer(device, desc, file.data)
						: CreateFileTexture(key, filename, file, wic ? &*wic : nullptr);
				if (result)
					register_file(result);
				if (result && share)
					ShareFileResource(key, filename, file.identity, result, hash, png_srgb, candidate.full_hash);
				break;
			}
		}
		if (!candidate.resource) {
			wic.emplace().prepare(key, file);
		} else if (MatchCandidate(candidate, file)) {
			result = candidate.resource.Detach();
			reused = true;
		} else {
			candidate.resource.Reset();
			// Mesh variants often differ only at a few vertices. After the
			// first sample collision, avoid comparing every pair of files.
			if (!candidate.full_hash)
				candidate.full_hash = crc32c_hw(0, file.data, file.size);
		}
	}
	if (!reused) {
		if (result && wic && !wic->path.empty() && wic->decoded && wic->initial.pSysMem)
			wic->store(file);
		return result;
	}
	LogInfoW(L"Sharing the %ls already loaded from %ls [%ls]\n", kind, filename.c_str(), name.c_str());
	InterlockedIncrement((volatile LONG*)&Profiling::resources_shared);
	return result;
}
