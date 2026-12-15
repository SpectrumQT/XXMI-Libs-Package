#pragma once

#include <array>
#include <optional>
#include <span>
#include <vector>

#include "Dx12Common.h"
#include "../ShaderDeclarations.h"

struct Dx12DxilCBuffer {
	UINT space;
	UINT reg;
	// More than one for an array of constant buffers
	UINT count;
	UINT bytes;
};

struct Dx12DxilStructuredBuffer {
	UINT space, reg, count, stride;
	bool uav;
};

using DxilTargetIds = std::array<std::optional<BYTE>, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT>;

struct Dx12DxilResources {
	std::vector<Dx12DxilCBuffer> cbuffers;
	std::vector<Dx12DxilStructuredBuffer> structured;
	std::array<BYTE, 128> srv_dimensions{};
	ShaderSamplers samplers;
	DxilTargetIds target_ids;
};

// Reads sizes and strides from the DXIL part of the container. PSV0 omits them.
bool Dx12ReadDxilResources(std::span<const BYTE> data, Dx12DxilResources *result, bool *no_heap_handles);
