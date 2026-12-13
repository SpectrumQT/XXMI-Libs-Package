#include "DxilPatchCache.h"
#include "../ShaderStats.h"

#include <deque>
#include <mutex>

#include "Dxc.h"
#include "HashDump.h"
#include "util.h"
#include "../globals.h"

namespace {
constexpr UINT32 magic = 'LIXD', version = 1;
constexpr UINT32 max_bytes = 64 * 1024 * 1024;

struct PendingWrite {
	std::wstring path;
	std::vector<BYTE> data;
};

std::mutex writer_mutex;
std::deque<PendingWrite> queue;
size_t queued_bytes;
bool writing;

void CALLBACK write_patches(PTP_CALLBACK_INSTANCE instance, void *module)
{
	FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
	for (;;) {
		PendingWrite next;
		{
			std::lock_guard guard(writer_mutex);
			if (queue.empty()) {
				writing = false;
				return;
			}
			next = std::move(queue.front());
			queue.pop_front();
			queued_bytes -= next.data.size();
		}
		ShaderStats::Timer write_timer(ShaderStats::writes);
		Dx12ShaderTimer timer(dx12_shader_stats.cache_save);
		auto temp = next.path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
		HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		bool saved = false;
		if (file != INVALID_HANDLE_VALUE) {
			DWORD written;
			bool done = WriteFile(file, next.data.data(), DWORD(next.data.size()), &written, nullptr) && written == next.data.size();
			CloseHandle(file);
			saved = done && MoveFileExW(temp.c_str(), next.path.c_str(), MOVEFILE_REPLACE_EXISTING);
			if (!saved)
				DeleteFileW(temp.c_str());
		}
		if (timer.active()) {
			auto &count = saved ? dx12_shader_stats.writes : dx12_shader_stats.write_failures;
			count.fetch_add(1, std::memory_order_relaxed);
		}
	}
}
}

UINT32 DxilPatchCache::Header::compute_checksum(const std::vector<UINT32> &indices, const std::vector<BYTE> &code) const
{
	UINT32 crc = crc32c_hw(0, this, offsetof(Header, checksum));
	if (!indices.empty())
		crc = crc32c_hw(crc, indices.data(), indices.size() * sizeof(UINT32));
	return code.empty() ? crc : crc32c_hw(crc, code.data(), code.size());
}

DxilPatchCache::DxilPatchCache(const Dx12ShaderInfo &shader, const std::vector<const ShaderRegexGroup*> &groups)
	: candidates(groups)
{
	if (!G->dx12_cache_patched_shaders || !G->SHADER_CACHE_PATH[0])
		return;
	key.environment = Dx12DxcCacheIdentity();
	if (!key.environment)
		return;
	key.shader = shader.hash;
	key.size = shader.size;
	key.stage = shader.stage;
	key.ini_params = G->IniParamsReg;
	for (const auto *group : groups) {
		key.groups = crc32c_hw(key.groups, group->ini_section.c_str(), (group->ini_section.size() + 1) * sizeof(wchar_t));
		key.groups = crc32c_hw(key.groups, &group->text_hash, sizeof(group->text_hash));
	}
	wchar_t name[64];
	swprintf_s(name, L"\\%016llx-%S_dxil.bin", shader.hash, dx12_stage_names[shader.stage]);
	path = G->SHADER_CACHE_PATH;
	path += name;
}

bool DxilPatchCache::load(DxilPatchOutcome &outcome, DxilPatched &patched) const
{
	ShaderStats::Timer read_timer(ShaderStats::reads);
	HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;

	Header header{};
	LARGE_INTEGER size;
	DWORD read;
	std::vector<UINT32> matches;
	bool valid = GetFileSizeEx(file, &size) && ReadFile(file, &header, sizeof(header), &read, nullptr)
		&& read == sizeof(header) && header.magic == magic && header.version == version && header.key == key
		&& header.matches <= candidates.size() && header.bytes <= max_bytes
		&& size.QuadPart == sizeof(header) + sizeof(UINT32) * UINT64(header.matches) + header.bytes
		&& header.outcome <= UINT32(DxilPatchOutcome::PATCHED)
		&& (header.outcome == UINT32(DxilPatchOutcome::NO_MATCH)) == (header.matches == 0)
		&& (header.outcome == UINT32(DxilPatchOutcome::PATCHED)) == (header.bytes != 0);
	if (valid) {
		matches.resize(header.matches);
		patched.bytecode.resize(header.bytes);
		DWORD bytes = header.matches * sizeof(UINT32);
		valid = (!bytes || (ReadFile(file, matches.data(), bytes, &read, nullptr) && read == bytes))
			&& (!header.bytes || (ReadFile(file, patched.bytecode.data(), header.bytes, &read, nullptr) && read == header.bytes));
	}
	CloseHandle(file);
	if (!valid || header.checksum != header.compute_checksum(matches, patched.bytecode))
		return false;
	UINT32 next = 0;
	for (UINT32 index : matches) {
		if (index < next || index >= candidates.size())
			return false;
		patched.groups.push_back(candidates[index]);
		next = index + 1;
	}
	outcome = DxilPatchOutcome(header.outcome);
	return true;
}

void DxilPatchCache::save(DxilPatchOutcome outcome, const DxilPatched &patched) const
{
	size_t size = sizeof(Header) + patched.groups.size() * sizeof(UINT32) + patched.bytecode.size();
	if (size > max_bytes)
		return;
	Header header{ key, magic, version, UINT32(outcome), UINT32(patched.groups.size()), UINT32(patched.bytecode.size()) };
	std::vector<UINT32> matches;
	for (UINT32 index = 0; index < candidates.size() && matches.size() < patched.groups.size(); ++index)
		if (candidates[index] == patched.groups[matches.size()])
			matches.push_back(index);
	header.checksum = header.compute_checksum(matches, patched.bytecode);
	PendingWrite pending{ path, std::vector<BYTE>(size) };
	memcpy(pending.data.data(), &header, sizeof(header));
	if (!matches.empty())
		memcpy(pending.data.data() + sizeof(header), matches.data(), matches.size() * sizeof(UINT32));
	if (header.bytes)
		memcpy(pending.data.data() + size - header.bytes, patched.bytecode.data(), header.bytes);

	std::lock_guard guard(writer_mutex);
	if (queued_bytes + size > max_bytes || queue.size() >= 4096)
		return;
	if (!writing) {
		HMODULE module;
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&write_patches), &module))
			return;
		if (!TrySubmitThreadpoolCallback(write_patches, module, nullptr)) {
			FreeLibrary(module);
			return;
		}
		writing = true;
	}
	queued_bytes += size;
	queue.push_back(std::move(pending));
}
