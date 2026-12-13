#pragma once

#include "DxilPatch.h"

class DxilPatchCache {
	const std::vector<const ShaderRegexGroup*> &candidates;
	struct Key {
		UINT64 shader, environment;
		UINT32 size, stage, groups, ini_params;
		bool operator==(const Key&) const = default;
	} key{};
	struct Header {
		Key key;
		UINT32 magic, version, outcome, matches, bytes, checksum;
		UINT32 compute_checksum(const std::vector<UINT32> &indices, const std::vector<BYTE> &code) const;
	};

public:
	std::wstring path;
	DxilPatchCache(const Dx12ShaderInfo &shader, const std::vector<const ShaderRegexGroup*> &groups);
	bool load(DxilPatchOutcome &outcome, DxilPatched &patched) const;
	void save(DxilPatchOutcome outcome, const DxilPatched &patched) const;
};
