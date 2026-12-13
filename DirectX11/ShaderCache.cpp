#include "ShaderCache.h"
#include "ShaderStats.h"

#include <algorithm>
#include <filesystem>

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

uint32_t checksum(const Header &header, std::span<const uint32_t> groups, std::span<const BYTE> code)
{
	uint32_t crc = crc32c_append(0, reinterpret_cast<const BYTE*>(&header), offsetof(Header, checksum));
	if (!groups.empty())
		crc = crc32c_append(crc, reinterpret_cast<const BYTE*>(groups.data()), groups.size_bytes());
	return code.empty() ? crc : crc32c_append(crc, code.data(), code.size());
}
}

File::File(const wchar_t *directory, Kind kind, Key key) : kind(kind), key(key)
{
	static const wchar_t *const folders[] = {
		L"Patched\\DX11", L"Patched\\DX12", L"Patched\\Vulkan",
		L"Compiled\\DXBC", L"Compiled\\DXIL", L"Compiled\\SPIRV"
	};
	wchar_t name[80];
	swprintf_s(name, L"\\%016llx-%08x-%08x.bin", key.source, key.stage,
		crc32c_append(0, reinterpret_cast<const BYTE*>(&key), sizeof(key)));
	path = std::wstring(directory) + L"\\Shaders\\v2\\" + folders[size_t(kind)] + name;
}

bool File::load(std::vector<BYTE> &code, std::vector<uint32_t> &groups, size_t candidates) const
{
	ShaderStats::Timer timer(ShaderStats::reads);
	HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
		nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;
	Header header;
	LARGE_INTEGER size;
	DWORD read;
	bool valid = GetFileSizeEx(file, &size) && size.QuadPart <= max_bytes
		&& ReadFile(file, &header, sizeof(header), &read, nullptr) && read == sizeof(header)
		&& header.magic == 'CHSX' && header.version == 2 && header.kind == kind && header.key == key
		&& header.groups <= candidates
		&& size.QuadPart == sizeof(Header) + uint64_t(header.groups) * sizeof(uint32_t) + header.bytes;
	if (valid) {
		groups.resize(header.groups);
		code.resize(header.bytes);
		DWORD bytes = header.groups * sizeof(uint32_t);
		valid = (!bytes || (ReadFile(file, groups.data(), bytes, &read, nullptr) && read == bytes))
			&& (!header.bytes || (ReadFile(file, code.data(), header.bytes, &read, nullptr) && read == header.bytes));
	}
	CloseHandle(file);
	if (!valid || header.checksum != checksum(header, groups, code))
		return false;
	return groups.empty() || (groups.back() < candidates &&
		std::adjacent_find(groups.begin(), groups.end(), std::greater_equal<>()) == groups.end());
}

bool File::save(std::span<const BYTE> code, std::span<const uint32_t> groups) const
{
	if (code.size() > max_bytes || groups.size() > max_bytes / sizeof(uint32_t)
			|| sizeof(Header) + groups.size_bytes() + code.size() > max_bytes)
		return false;
	ShaderStats::Timer timer(ShaderStats::writes);
	Header header{key, 'CHSX', 2, kind, uint32_t(groups.size()), uint32_t(code.size())};
	header.checksum = checksum(header, groups, code);

	auto temporary = path + L"." + std::to_wstring(GetCurrentProcessId()) + L"."
		+ std::to_wstring(GetCurrentThreadId()) + L".tmp";
	std::error_code ec;
	HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE && GetLastError() == ERROR_PATH_NOT_FOUND) {
		std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
		if (!ec)
			file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	}
	if (file == INVALID_HANDLE_VALUE)
		return false;
	DWORD written;
	bool complete = WriteFile(file, &header, sizeof(header), &written, nullptr) && written == sizeof(header)
		&& (groups.empty() || (WriteFile(file, groups.data(), DWORD(groups.size_bytes()), &written, nullptr) && written == groups.size_bytes()))
		&& (code.empty() || (WriteFile(file, code.data(), DWORD(code.size()), &written, nullptr) && written == code.size()));
	CloseHandle(file);
	if (complete && MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
		return true;
	DeleteFileW(temporary.c_str());
	return false;
}
}
