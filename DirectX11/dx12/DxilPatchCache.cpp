#include "DxilPatchCache.h"

#include <algorithm>

#include "Dxc.h"
#include "util.h"
#include "../globals.h"
#include "../ShaderPatch.h"

DxilPatchCache::DxilPatchCache(const Dx12ShaderInfo &shader, const std::vector<const ShaderRegexGroup*> &groups,
		std::span<const MaterialAlias> aliases)
	: candidates(groups)
{
	if (!shader.dxil || !G->dx12_cache_patched_shaders || !G->SHADER_CACHE_PATH[0])
		return;
	auto environment = Dx12DxcCacheIdentity();
	if (!environment)
		return;
	uint32_t configuration = aliases.empty() ? 0 : crc32c_hw(0, aliases.data(), aliases.size_bytes());
	for (const auto *group : groups) {
		// Reflection alone cannot establish the provenance of stores in a disk entry.
		if (std::ranges::any_of(group->dxil_declarations, &DxilDeclaration::uav))
			return;
		configuration = crc32c_hw(configuration, group->ini_section.c_str(), (group->ini_section.size() + 1) * sizeof(wchar_t));
		configuration = crc32c_hw(configuration, &group->text_hash, sizeof(group->text_hash));
		if (group->translated || group->projection)
			configuration = crc32c_hw(configuration, &ShaderPatch::cache_version, sizeof(ShaderPatch::cache_version));
		if (group->inference)
			configuration = crc32c_hw(configuration, &ShaderPatchInference::cache_version, sizeof(ShaderPatchInference::cache_version));
		if (group->pixel_map) {
			// The group's source hash covers the DXBC template, not DXIL control flow.
			constexpr uint32_t material_version = 5;
			configuration = crc32c_hw(configuration, &material_version, sizeof(material_version));
		}
	}
	file.emplace(G->SHADER_CACHE_PATH, ShaderCache::Kind::DX12, ShaderCache::Key{
		shader.hash, environment, configuration, uint32_t(G->IniParamsReg), uint32_t(shader.stage), shader.size});
}

bool DxilPatchCache::load(DxilPatchOutcome &outcome, DxilPatched &patched)
{
	std::vector<uint32_t> matches;
	if (!file->load(patched.bytecode, matches, candidates.size()) || (matches.empty() && !patched.bytecode.empty()))
		return false;
	for (auto index : matches)
		patched.groups.push_back(candidates[index]);
	outcome = !patched.bytecode.empty() ? DxilPatchOutcome::PATCHED :
		matches.empty() ? DxilPatchOutcome::NO_MATCH : DxilPatchOutcome::MATCH;
	return true;
}

void DxilPatchCache::save(const DxilPatched &patched) const
{
	std::vector<uint32_t> matches;
	for (uint32_t index = 0; index < candidates.size() && matches.size() < patched.groups.size(); ++index)
		if (candidates[index] == patched.groups[matches.size()])
			matches.push_back(index);
	file->save_async(patched.bytecode, std::move(matches));
}
