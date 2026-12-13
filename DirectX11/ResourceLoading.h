#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>
#include <cstdint>
#include <memory>
#include <string>

// The file a path leads to, as it was when opened: two paths to the same
// unchanged file give the same identity
struct FileIdentity
{
	uint32_t volume = 0;
	uint64_t index = 0;
	uint64_t size = 0;
	uint64_t write_time = 0;
	int64_t usn = 0;

	bool operator==(const FileIdentity &) const = default;
};

struct FileShaderBuffer
{
	FileIdentity identity;
	D3D11_BUFFER_DESC desc;
	ULONGLONG last_use = 0, restored = 0, last_read_request = 0;
	Microsoft::WRL::ComPtr<ID3D11View> view;
	std::shared_ptr<const uint8_t> suspended;
};

// A whole file read into memory. Reading into a buffer kept for the next
// file is much faster than faulting the pages of a mapped view in one by one
// while a D3D create call copies from it, and the buffer is warm in the
// cache for that copy. A file of several MB is read by thread pool threads
// as well, before read() returns.
class FileContents
{
public:
	FileContents() = default;
	// open() and read()
	explicit FileContents(const wchar_t *path);
	~FileContents();

	FileContents(const FileContents&) = delete;
	FileContents& operator=(const FileContents&) = delete;

	// Opens the file and fills in identity, false with error set on failure
	bool open(const wchar_t *path);
	bool query_usn();
	bool read(size_t padded_size = 0);
	bool read_into(uint8_t *destination, size_t offset, size_t length) const;
	bool equals(const FileContents &other) const;
	bool reuse();
	void retain(const D3D11_BUFFER_DESC &desc);

	bool valid() const { return data != nullptr; }

	const uint8_t *data = nullptr;
	size_t size = 0;
	DWORD error = 0;
	FileIdentity identity;

private:
	HANDLE file = INVALID_HANDLE_VALUE;
	const wchar_t *path = nullptr;
	uint8_t *buffer = nullptr;
	size_t capacity = 0;
	std::shared_ptr<const uint8_t> cached;
};

void ConfigureResourceCache(int size_mb, unsigned percent, unsigned idle_seconds, unsigned cache_seconds);
void ConfigureWicCache(const std::wstring &directory, unsigned size_mb);
void MaintainResourceFiles(ID3D11Device *device);
void ConfigureResourceStats(bool enabled);
enum class ResourceOrigin { File, Copy, Generated };
void TrackResourceAllocation(ID3D11Resource *resource, ResourceOrigin origin);
struct DXGI_QUERY_VIDEO_MEMORY_INFO;
bool QueryLocalMemory(ID3D11Device *device, DXGI_QUERY_VIDEO_MEMORY_INFO *info);

// Drops the registry's references, all of them or those on one device:
void ReleaseSharedFileResources(ID3D11Device *device = nullptr);

void StartResourceFilePrefetch(const std::wstring &directory, bool warm_opens);
void StopResourceFilePrefetch();
