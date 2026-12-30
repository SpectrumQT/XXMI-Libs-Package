#include "ShaderCache.h"
#include "ShaderCompatibility.generated.h"
#include "ShaderStats.h"
#include "../LongPath.h"

#include <algorithm>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <bcrypt.h>
#include <d3d12.h>
#include <wrl/client.h>

#pragma comment(lib, "bcrypt.lib")

#include "crc32c.h"

namespace ShaderCache {
namespace {
constexpr size_t max_bytes = 64 << 20;

struct Header {
	Key key;
	uint32_t magic, version;
	Kind kind;
	uint32_t groups, bytes, checksum;
};
static_assert(sizeof(Header) == 64);

static const wchar_t *const folders[] = {
	L"Patched\\DX11", L"Patched\\DX12", L"Patched\\Vulkan",
	L"Compiled\\DXBC", L"Compiled\\DXIL", L"Compiled\\SPIRV", L"Pipeline\\DX12", L"Pipeline\\Vulkan",
	nullptr, L"Observations\\LOD"
};

std::wstring filename_for(const Key &key)
{
	wchar_t name[80];
	swprintf_s(name, L"%016llx-%08x-%08x.bin", key.source, key.stage,
		crc32c_append(0, reinterpret_cast<const BYTE*>(&key), sizeof(key)));
	return name;
}

namespace fs = std::filesystem;

bool redirected(const fs::path &path)
{
	DWORD attributes = GetFileAttributesW(path.c_str());
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

struct Victim {
	fs::path path;
	FILETIME modified;
	uint64_t bytes;
	Kind kind;

	bool remove() const
	{
		HANDLE file = CreateFileW(long_path_for_open(path.native()).c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ, nullptr,
			OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
		if (file == INVALID_HANDLE_VALUE)
			return false;
		BY_HANDLE_FILE_INFORMATION info;
		Header header{};
		DWORD read;
		FILE_DISPOSITION_INFO erase{TRUE};
		bool removed = GetFileInformationByHandle(file, &info)
			&& !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
			&& CompareFileTime(&modified, &info.ftLastWriteTime) == 0
			&& ReadFile(file, &header, sizeof(header), &read, nullptr) && read == sizeof(header)
			&& header.magic == 'CHSX' && header.version == 2 && header.kind == kind
			&& path.filename() == filename_for(header.key)
			&& SetFileInformationByHandle(file, FileDispositionInfo, &erase, sizeof(erase));
		CloseHandle(file);
		return removed;
	}
};

// The exclusive handle serializes publication and cleanup across processes.
// A reservation may overestimate usage after replacements or interrupted writes.
struct DiskReservation {
	HANDLE handle = INVALID_HANDLE_VALUE;

	~DiskReservation()
	{
		if (handle != INVALID_HANDLE_VALUE)
			CloseHandle(handle);
	}

	bool reserve(const fs::path &destination, uint64_t incoming)
	{
		const auto root = destination.parent_path().parent_path().parent_path();
		const uint64_t budget = disk_budget.load();
		if (incoming > budget)
			return false;
		handle = CreateFileW((root / L"xxmi-usage").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
			OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
		if (handle == INVALID_HANDLE_VALUE)
			return false;
		BY_HANDLE_FILE_INFORMATION info;
		uint64_t record[2]{};
		DWORD read;
		if (!GetFileInformationByHandle(handle, &info) || info.nNumberOfLinks != 1
			|| (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
			|| !ReadFile(handle, record, sizeof(record), &read, nullptr))
			return false;
		uint64_t used = record[0], replaced = 0;
		if (read != sizeof(record) || record[1] != ~used || used > budget - incoming) {
			std::vector<Victim> victims;
			used = 0;
			for (size_t i = 0; i < std::size(folders); ++i) {
				if (!folders[i])
					continue;
				auto dir = root / folders[i];
				if (redirected(dir.parent_path()) || redirected(dir))
					continue;
				WIN32_FIND_DATAW data;
				HANDLE search = FindFirstFileExW((dir / L"*.bin").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
				if (search == INVALID_HANDLE_VALUE) {
					if (GetLastError() == ERROR_PATH_NOT_FOUND || GetLastError() == ERROR_FILE_NOT_FOUND)
						continue;
					return false;
				}
				do {
					std::wstring_view name(data.cFileName);
					if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)
						|| name.size() != 38 || name[16] != '-' || name[25] != '-' || !name.ends_with(L".bin"))
						continue;
					uint64_t size = uint64_t(data.nFileSizeHigh) << 32 | data.nFileSizeLow;
					auto path = dir / data.cFileName;
					if (path == destination) {
						replaced = size;
					} else {
						used += size;
						victims.push_back({std::move(path), data.ftLastWriteTime, size, Kind(i)});
					}
				} while (FindNextFileW(search, &data));
				bool completed = GetLastError() == ERROR_NO_MORE_FILES;
				FindClose(search);
				if (!completed)
					return false;
			}
			if (used > budget - incoming) {
				std::ranges::sort(victims, [](const Victim &a, const Victim &b) {
					return CompareFileTime(&a.modified, &b.modified) < 0;
				});
				uint64_t target = budget - incoming;
				target -= target / 10;
				unsigned removed = 0;
				for (const auto &victim : victims) {
					if (victim.remove()) {
						used -= victim.bytes;
						++evicted;
						++removed;
						if (used <= target || (removed >= 128 && used <= budget - incoming))
							break;
					}
				}
				if (used > budget - incoming)
					return false;
			}
		}
		record[0] = used + (std::max)(incoming, replaced);
		record[1] = ~record[0];
		DWORD written;
		return SetFilePointerEx(handle, {}, nullptr, FILE_BEGIN)
			&& WriteFile(handle, record, sizeof(record), &written, nullptr) && written == sizeof(record);
	}
};

struct PendingWrite {
	std::shared_ptr<Write> write;
	std::vector<BYTE> code;
	std::vector<uint32_t> groups;
	WriteStats *stats;
	bool replaceable;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;

	size_t bytes() const { return sizeof(Header) + code.capacity() + groups.capacity() * sizeof(uint32_t); }
};

std::mutex writer_mutex, publication_mutex;
std::deque<PendingWrite> queue;
std::unordered_map<std::wstring, PendingWrite*> pending_paths;
size_t queued_bytes, queued_pipelines;
bool writing;

void CALLBACK write_files(PTP_CALLBACK_INSTANCE instance, void *module)
{
	FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
	std::unique_lock guard(writer_mutex);
	while (!queue.empty()) {
		// Keep the active entry addressable until the file is published.
		PendingWrite &next = queue.front();
		std::vector<BYTE> snapshot;
		if (next.replaceable)
			snapshot = next.code;
		guard.unlock();
		LARGE_INTEGER start, end;
		QueryPerformanceCounter(&start);
		bool saved;
		const bool pipeline = next.pipeline != nullptr;
		if (pipeline) {
			Microsoft::WRL::ComPtr<ID3DBlob> blob;
			saved = SUCCEEDED(next.pipeline->GetCachedBlob(&blob)) && blob && blob->GetBufferSize()
				&& next.write->file.save({static_cast<const BYTE*>(blob->GetBufferPointer()), blob->GetBufferSize()}, {});
			next.pipeline.Reset();
		} else {
			saved = next.write->file.save(next.replaceable ? snapshot : next.code, next.groups);
		}
		QueryPerformanceCounter(&end);
		next.stats->ticks.fetch_add(end.QuadPart - start.QuadPart, std::memory_order_relaxed);
		(saved ? next.stats->writes : next.stats->failures).fetch_add(1, std::memory_order_relaxed);
		guard.lock();
		if (next.replaceable && snapshot != next.code)
			continue;
		queued_bytes -= next.bytes();
		queued_pipelines -= pipeline;
		pending_paths.erase(next.write->file.filename());
		next.write->failed = !saved;
		queue.pop_front();
	}
	writing = false;
}

uint32_t checksum(const Header &header, std::span<const uint32_t> groups, std::span<const BYTE> code)
{
	uint32_t crc = crc32c_append(0, reinterpret_cast<const BYTE*>(&header), offsetof(Header, checksum));
	if (!groups.empty())
		crc = crc32c_append(crc, reinterpret_cast<const BYTE*>(groups.data()), groups.size_bytes());
	return code.empty() ? crc : crc32c_append(crc, code.data(), code.size());
}
}

bool submit_worker(PTP_SIMPLE_CALLBACK callback)
{
	HMODULE module;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(callback), &module))
		return false;
	if (TrySubmitThreadpoolCallback(callback, module, nullptr))
		return true;
	FreeLibrary(module);
	return false;
}

uint64_t module_identity(HMODULE module)
{
	if (!module)
		return 0;
	std::wstring path(32768, L'\0');
	DWORD length = GetModuleFileNameW(module, path.data(), DWORD(path.size()));
	if (!length || length == path.size())
		return 0;
	path.resize(length);
	std::ifstream file(long_path_for_open(path).c_str(), std::ios::binary | std::ios::ate);
	std::streamoff remaining = file.tellg();
	if (remaining <= 0 || !file.seekg(0))
		return 0;
	BCRYPT_HASH_HANDLE hash;
	if (!BCRYPT_SUCCESS(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0)))
		return 0;
	BYTE buffer[16384];
	uint64_t digest[4]{};
	while (remaining) {
		auto bytes = ULONG((std::min)(remaining, std::streamoff(sizeof(buffer))));
		if (!file.read(reinterpret_cast<char*>(buffer), bytes) || !BCRYPT_SUCCESS(BCryptHashData(hash, buffer, bytes, 0)))
			break;
		remaining -= bytes;
	}
	bool ok = !remaining && BCRYPT_SUCCESS(BCryptFinishHash(hash, reinterpret_cast<BYTE*>(digest), sizeof(digest), 0));
	BCryptDestroyHash(hash);
	return ok ? digest[0] : 0;
}

File::File(const wchar_t *directory, Kind kind, Key input) : kind(kind), key(input)
{
	if (kind == Kind::Evidence) {
		path = long_path_for_open(std::wstring(directory) + L"\\Observations\\dx11.bin");
		return;
	}
	static constexpr uint64_t revisions[] = {
		Compatibility::DX11, Compatibility::DX12, Compatibility::Vulkan,
		Compatibility::DXBC, Compatibility::DXIL, Compatibility::SPIRV, 1, 1, 0, 1
	};
	key.environment ^= revisions[size_t(kind)] ^ strict_build.load();
	path = long_path_for_open(std::wstring(directory) + L"\\Shaders\\v2\\" + folders[size_t(kind)] + L"\\" + filename_for(key));
}

bool File::load(std::vector<BYTE> &code, std::vector<uint32_t> &groups, size_t candidates)
{
	revision = 0;
	ShaderStats::Timer timer(ShaderStats::reads);
	HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		ShaderStats::unavailable.add();
		return false;
	}
	Header header{};
	LARGE_INTEGER size;
	DWORD read;
	bool valid = GetFileSizeEx(file, &size) && size.QuadPart <= max_bytes
		&& ReadFile(file, &header, sizeof(header), &read, nullptr) && read == sizeof(header)
		&& header.magic == 'CHSX' && header.version == 2 && header.kind == kind && header.key == key
		&& (kind != Kind::Lod || header.bytes <= 1024)
		&& header.groups <= candidates
		&& uint64_t(size.QuadPart) == sizeof(Header) + uint64_t(header.groups) * sizeof(uint32_t) + header.bytes;
	if (valid) {
		groups.resize(header.groups);
		code.resize(header.bytes);
		DWORD bytes = header.groups * sizeof(uint32_t);
		valid = (!bytes || (ReadFile(file, groups.data(), bytes, &read, nullptr) && read == bytes))
			&& (!header.bytes || (ReadFile(file, code.data(), header.bytes, &read, nullptr) && read == header.bytes));
	}
	if (valid && (kind == Kind::DX12 || kind == Kind::Vulkan)) {
		BY_HANDLE_FILE_INFORMATION info;
		if (GetFileInformationByHandle(file, &info))
			revision = uint64_t(info.nFileIndexHigh) << 32 | info.nFileIndexLow;
	}
	CloseHandle(file);
	valid = valid && header.checksum == checksum(header, groups, code) &&
		(groups.empty() || (groups.back() < candidates &&
			std::adjacent_find(groups.begin(), groups.end(), std::greater_equal<>()) == groups.end()));
	if (!valid)
		ShaderStats::invalid_files.add();
	return valid;
}

void File::discard() const
{
	if (!revision)
		return;
	HANDLE file = CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr,
		OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return;
	BY_HANDLE_FILE_INFORMATION info;
	if (GetFileInformationByHandle(file, &info) && (uint64_t(info.nFileIndexHigh) << 32 | info.nFileIndexLow) == revision) {
		FILE_DISPOSITION_INFO remove{TRUE};
		SetFileInformationByHandle(file, FileDispositionInfo, &remove, sizeof(remove));
	}
	CloseHandle(file);
}

std::shared_ptr<Write> File::pending(std::vector<BYTE> &code) const
{
	std::lock_guard guard(writer_mutex);
	auto found = pending_paths.find(path);
	if (found == pending_paths.end() || found->second->write->file.key != key)
		return {};
	code = found->second->code;
	return found->second->write;
}

std::shared_ptr<Write> File::save_async(std::vector<BYTE> code, std::vector<uint32_t> groups,
	ID3D12PipelineState *pipeline) const
{
	if (kind == Kind::Evidence)
		return {};
	std::lock_guard guard(writer_mutex);
	auto found = pending_paths.find(path);
	if (found != pending_paths.end() && found->second->write->file.key == key) {
		if (kind == Kind::Lod && code.size() == found->second->code.size())
			std::copy(code.begin(), code.end(), found->second->code.begin());
		++merged;
		return found->second->write;
	}
	auto write = std::make_shared<Write>(*this);
	PendingWrite pending{write, std::move(code), std::move(groups), &background[size_t(kind)], kind == Kind::Lod};
	if (found != pending_paths.end() || pending.bytes() > max_bytes - queued_bytes || pending_paths.size() >= 4096
			|| (pipeline && queued_pipelines >= 64)
			|| (!writing && !submit_worker(write_files))) {
		++dropped;
		write->failed = true;
		return write;
	}
	writing = true;
	pending.pipeline = pipeline;
	queued_pipelines += pipeline != nullptr;
	queued_bytes += pending.bytes();
	if (queued_bytes > peak_queued)
		peak_queued = queued_bytes;
	queue.push_back(std::move(pending));
	pending_paths.emplace(path, &queue.back());
	return write;
}

size_t File::max_payload_bytes()
{
	const auto limit = (std::min<uint64_t>)(max_bytes, disk_budget.load());
	return limit > sizeof(Header) ? size_t(limit - sizeof(Header)) : 0;
}

bool File::save(std::span<const BYTE> code, std::span<const uint32_t> groups) const
{
	const size_t limit = kind == Kind::Evidence ? max_bytes - sizeof(Header) : max_payload_bytes();
	if (code.size() > limit || groups.size() > (limit - code.size()) / sizeof(uint32_t))
		return false;
	ShaderStats::Timer timer(ShaderStats::writes);
	Header header{key, 'CHSX', 2, kind, uint32_t(groups.size()), uint32_t(code.size())};
	header.checksum = checksum(header, groups, code);

	auto temporary = long_path_for_open(path + L"." + std::to_wstring(GetCurrentProcessId()) + L"."
		+ std::to_wstring(GetCurrentThreadId()) + L".tmp");
	fs::path destination(path);
	auto folder = destination.parent_path();
	auto root = folder.parent_path().parent_path();
	if (redirected(root.parent_path()) || redirected(root) || redirected(folder.parent_path()) || redirected(folder))
		return false;
	HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
		FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PATH_NOT_FOUND) {
		std::error_code ec;
		fs::create_directories(folder, ec);
		if (!ec)
			file = CreateFileW(temporary.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	}
	if (file == INVALID_HANDLE_VALUE)
		return false;
	DWORD written;
	FILE_DISPOSITION_INFO discard{TRUE};
	bool complete = SetFileInformationByHandle(file, FileDispositionInfo, &discard, sizeof(discard))
		&& WriteFile(file, &header, sizeof(header), &written, nullptr) && written == sizeof(header)
		&& (groups.empty() || (WriteFile(file, groups.data(), DWORD(groups.size_bytes()), &written, nullptr) && written == groups.size_bytes()))
		&& (code.empty() || (WriteFile(file, code.data(), DWORD(code.size()), &written, nullptr) && written == code.size()));
	std::lock_guard guard(publication_mutex);
	DiskReservation reservation;
	FILE_DISPOSITION_INFO keep{FALSE};
	complete = complete && (kind == Kind::Evidence || reservation.reserve(destination, sizeof(header) + groups.size_bytes() + code.size()))
		&& SetFileInformationByHandle(file, FileDispositionInfo, &keep, sizeof(keep));
	CloseHandle(file);
	if (complete && MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
		return true;
	DeleteFileW(temporary.c_str());
	return false;
}
}
