#pragma once

#include <optional>
#include "../ShaderCache.h"
#include "DxilPatch.h"

class DxilPatchCache {
	const std::vector<const ShaderRegexGroup*> &candidates;
public:
	std::optional<ShaderCache::File> file;
	DxilPatchCache(const Dx12ShaderInfo &shader, const std::vector<const ShaderRegexGroup*> &groups,
		std::span<const MaterialAlias> aliases);
	bool load(DxilPatchOutcome &outcome, DxilPatched &patched);
	void save(const DxilPatched &patched) const;
};
