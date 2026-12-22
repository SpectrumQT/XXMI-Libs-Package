#pragma once

#include <span>
#include <string>
#include <vector>

#include "PipelineRegistry.h"
#include "../ShaderRegex.h"

enum class DxilPatchOutcome {
	NO_MATCH,
	MATCH,
	PATCHED,
	FAILED,
};

struct DxilPatched {
	std::span<const Dx12RawRead> raw_reads;
	std::vector<BYTE> bytecode;
	UINT64 srv[2] = {};
	std::array<UINT64, 2> retained_textures{};
	BYTE srv_dimension[128] = {};
	UINT16 srv_buffer[128] = {};
	UINT64 uav = 0;
	UINT samplers = 0;
	std::vector<const ShaderRegexGroup*> groups;
};

struct DxilPatchState {
	std::atomic<struct DxilShaderPlan*> plan{};
	std::atomic<bool> base_possible{true};
};

void DxilCompilePatchRules();
bool DxilMayPatchBase(const Dx12ShaderInfo *shader);

enum class DxilPatchUse { Draw, Link, Prepare };

// The patched shader for a game draw, if a matching DXIL group made one.
// added_srv gets the SRV registers t0-t127 added by the patch.
const Dx12ShaderInfo* DxilGameShader(const Dx12ShaderInfo *shader, DxilPatchUse use, const UINT64 **added_srv = NULL,
		MaterialSlots materials = {});
std::span<const std::wstring> DxilMatchedGroups(const Dx12ShaderInfo *shader);
void DxilBeginMaterialCallbacks(const Dx12ShaderInfo *shader, MaterialSlots materials, MaterialDrawCallbacks &callbacks, DrawCallInfo &info);
bool DxilRetryCachedShader(const Dx12ShaderInfo *original, const Dx12ShaderInfo *patched);
// Frees the patches of earlier configurations. With the shim lock held and
// no draw scope open, which is all that holds them.
void DxilForgetOldPatches();
