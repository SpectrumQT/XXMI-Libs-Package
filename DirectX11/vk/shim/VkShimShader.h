#pragma once

#include <stdint.h>

#include <string>
#include <vector>

#include "../Spirv.h"

// stage is a Dx12ShaderStage value (dx12/PipelineRegistry.h): VS 0, PS 1, GS 2, HS 3, DS 4, CS 5

enum VkShimRegisterClass {
	VK_SHIM_CB,
	VK_SHIM_SAMPLER,
	VK_SHIM_SRV,
	VK_SHIM_UAV,
};

const uint32_t VK_SHIM_STAGE_BINDINGS = 256;

// Binding in descriptor set 0 = stage * VK_SHIM_STAGE_BINDINGS + base + register.
// Bases and register counts: CB 0 (16), SAMPLER 16 (16), SRV 32 (128), UAV 160 (64).
// UINT32_MAX for a register out of range.
uint32_t VkShimBinding(int stage, VkShimRegisterClass cls, uint32_t reg);
bool VkShimRegisterOf(uint32_t binding, int *stage, VkShimRegisterClass *cls, uint32_t *reg);

// DXC arguments for SPIR-V, added after -E main -T <profile> -HV 2016 and the macros
std::vector<std::wstring> VkShimSpirvArgs(int stage);

struct VkShimVarying {
	uint32_t location;
	uint32_t components;
	// Upper case, without the trailing index: TEXCOORD for TEXCOORD3
	std::string semantic;
	uint32_t index;
};

// The input variable's SPIR-V ID distinguishes it from outputs at the same Location.
struct VkShimInputLocation {
	uint32_t variable;
	size_t varying;
};

struct VkShimResource {
	uint32_t binding;
	VkShimRegisterClass cls;
	uint32_t reg;
	SpirvKind kind;
	uint32_t bytes, stride;
	bool read_only;
	uint32_t dim;
	bool arrayed;
	std::string name;
};

struct VkShimShaderInfo {
	int stage;
	std::vector<VkShimResource> resources;
	// Interface variables with a Location; built-ins are left out
	std::vector<VkShimVarying> inputs, outputs;
	std::vector<VkShimInputLocation> input_locations;
	bool read_without_format, write_without_format;
};

bool VkShimFinishSpirv(std::vector<uint32_t> *code, int stage, VkShimShaderInfo *info, std::string *error);

bool VkShimLinkInputs(std::vector<uint32_t> &code, const VkShimShaderInfo &producer,
		const VkShimShaderInfo &consumer, std::vector<std::string> &missing);
