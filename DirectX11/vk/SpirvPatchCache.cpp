#include "SpirvPatchCache.h"

#include <d3d11.h>

#include <set>
#include <span>
#include <utility>
#include <vector>

#include "SpirvTools.h"
#include "../globals.h"

namespace {

const uint32_t SPIRV_MAGIC = 0x07230203;

// Accessed by the patch worker only. A rejected file may still exist if
// deletion failed or another process recreated it.
std::set<std::wstring> rejected_paths;

struct Header {
	uint64_t code, declarations;
	uint32_t ini_params;
	uint32_t outcome;
	uint32_t entry_bytes, code_words, set_words, declaration_count, groups_bytes;
};

uint64_t environment()
{
	static const uint64_t identity = [] {
		const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(migoto_handle);
		const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const BYTE*>(migoto_handle) + dos->e_lfanew);
		uint64_t hash = SpirvPatchCacheHash(VER_FILE_VERSION_STR, sizeof(VER_FILE_VERSION_STR));
		hash = SpirvPatchCacheHash(VER_COMPANYNAME_STR, sizeof(VER_COMPANYNAME_STR), hash);
		hash = SpirvPatchCacheHash(&nt->FileHeader.TimeDateStamp, sizeof(nt->FileHeader.TimeDateStamp), hash);
		auto tools = SpirvToolsIdentity();
		return SpirvPatchCacheHash(&tools, sizeof(tools), hash);
	}();
	return SpirvPatchCacheHash(&G->IniParamsReg, sizeof(G->IniParamsReg), identity);
}

template <typename T, size_t Extent>
void append(std::vector<BYTE> &out, std::span<T, Extent> values)
{
	if (!values.empty())
		out.append_range(std::span(reinterpret_cast<const BYTE*>(values.data()), values.size_bytes()));
}

template <typename T, size_t Extent>
void take(std::span<const BYTE> &input, std::span<T, Extent> values)
{
	if (!values.empty()) {
		memcpy(values.data(), input.data(), values.size_bytes());
		input = input.subspan(values.size_bytes());
	}
}

}

uint64_t SpirvPatchCacheHash(const void *data, size_t bytes, uint64_t seed)
{
	uint64_t hash = seed;

	for (size_t i = 0; i < bytes; i++)
		hash = (hash ^ ((const BYTE*)data)[i]) * 0x100000001b3;
	return hash;
}

bool SpirvPatchCacheEnabled()
{
	return G->vk_cache_patched_shaders && G->SHADER_CACHE_PATH[0];
}

SpirvPatchCache::SpirvPatchCache(SpirvPatchCacheKey input)
	: key(std::move(input)), file(G->SHADER_CACHE_PATH, ShaderCache::Kind::Vulkan, {
		key.shader, environment(), key.groups,
		SpirvPatchCacheHash(key.entry.data(), key.entry.size(), key.declarations ^ key.ini_params ^ key.code),
		uint32_t(key.stage), key.source_size})
{}

bool SpirvPatchCache::load(SpirvPatchOutcome *outcome, SpirvPatched *patched, std::string *groups) const
{
	std::vector<BYTE> data;
	std::vector<uint32_t> indices;
	Header header;
	if (rejected_paths.contains(file.filename()) || !file.load(data, indices, 0) || data.size() < sizeof(header))
		return false;
	memcpy(&header, data.data(), sizeof(header));
	std::span<const BYTE> payload = std::span(data).subspan(sizeof(header));
	if (header.code != key.code || header.declarations != key.declarations || header.ini_params != key.ini_params || header.entry_bytes != key.entry.size()
		|| header.entry_bytes + uint64_t(header.code_words) * 4 + uint64_t(header.set_words) * 4
			+ uint64_t(header.declaration_count) * 8 + header.groups_bytes != payload.size()
		|| (!key.entry.empty() && memcmp(payload.data(), key.entry.data(), key.entry.size())))
		return false;
	payload = payload.subspan(header.entry_bytes);
	if (header.outcome == uint32_t(SpirvPatchOutcome::NO_MATCH)) {
		if (header.code_words || header.set_words || header.declaration_count)
			return false;
	} else if (header.outcome != uint32_t(SpirvPatchOutcome::PATCHED) || !header.code_words)
		return false;

	SpirvPatched made;
	made.code.resize(header.code_words);
	take(payload, std::span(made.code));
	if (!made.code.empty() && made.code.front() != SPIRV_MAGIC)
		return false;
	for (uint32_t i = 0; i < header.set_words; ++i) {
		uint32_t word;
		take(payload, std::span(&word, 1));
		if (word >= made.code.size())
			return false;
		made.set_words.push_back(word);
	}
	for (uint32_t i = 0; i < header.declaration_count; ++i) {
		uint32_t fields[2];
		take(payload, std::span(fields));
		auto kind = SpirvDeclarationKind(fields[0]);
		if (!((kind == SpirvDeclarationKind::TEXTURE2D && fields[1] < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)
			|| (kind == SpirvDeclarationKind::SAMPLER && fields[1] < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT)
			|| (kind == SpirvDeclarationKind::INI_PARAMS && fields[1] == uint32_t(G->IniParamsReg))))
			return false;
		made.declarations.push_back({kind, fields[1]});
	}
	groups->assign(reinterpret_cast<const char*>(payload.data()), header.groups_bytes);
	*outcome = SpirvPatchOutcome(header.outcome);
	*patched = std::move(made);
	return true;
}

std::vector<BYTE> SpirvPatchCache::encode(SpirvPatchOutcome outcome, const SpirvPatched &patched, const std::string &groups) const
{
	std::vector<BYTE> data(sizeof(Header));
	Header header = {};
	header.code = key.code;
	header.declarations = key.declarations;
	header.ini_params = key.ini_params;
	header.outcome = std::to_underlying(outcome);
	header.entry_bytes = (uint32_t)key.entry.size();
	header.groups_bytes = (uint32_t)groups.size();
	append(data, std::span(key.entry));
	if (outcome == SpirvPatchOutcome::PATCHED) {
		header.code_words = (uint32_t)patched.code.size();
		header.set_words = (uint32_t)patched.set_words.size();
		header.declaration_count = (uint32_t)patched.declarations.size();
		append(data, std::span(patched.code));
		for (size_t word : patched.set_words) {
			uint32_t written_word = (uint32_t)word;
			append(data, std::span(&written_word, 1));
		}
		for (const SpirvDeclaration &declaration : patched.declarations) {
			uint32_t fields[2] = { (uint32_t)declaration.kind, declaration.reg };
			append(data, std::span(fields));
		}
	}
	append(data, std::span(groups));
	memcpy(data.data(), &header, sizeof(header));
	return data;
}

void SpirvPatchCache::drop() const
{
	rejected_paths.insert(file.filename());
	DeleteFileW(file.filename().c_str());
}
