#pragma once
#include "../../ShaderFingerprint/TextureAccess.h"

#include <string>
#include <unordered_set>
#include <vector>

#include "VkCommon.h"
#include "SpirvLayout.h"

// What can be read out of a SPIR-V module without executing anything: which
// stage it is for and what it expects to be bound where. Vulkan has no
// registers, a shader names a descriptor set and a binding in it, so this is
// what a D3D11 register of a mod has to be mapped from.
enum SpirvKind {
	SPIRV_UBO,
	SPIRV_SSBO,
	SPIRV_TEXTURE,
	SPIRV_SAMPLER,
	SPIRV_TEXTURE_SAMPLER,
	SPIRV_STORAGE_IMAGE,
	SPIRV_TEXEL_BUFFER,
	SPIRV_STORAGE_TEXEL_BUFFER,
	SPIRV_ACCELERATION_STRUCTURE,
};

struct SpirvBinding {
	uint32_t set, binding;
	SpirvKind kind;
	// Of the block, for a ubo
	uint32_t bytes;
	// Of the array an ssbo ends with, and whether the shader can only read
	// it
	uint32_t stride;
	bool read_only;
	// Of an image: the Dim of its type, and whether it is an array
	uint32_t dim;
	bool arrayed;
	// Of a ubo: how many bytes from its start the shader reads up to, and
	// whether it indexes an array in it with something that is no constant.
	// What the assembly of a D3D11 shader says of a constant buffer.
	uint32_t used;
	bool dynamic;
	uint32_t sampler_variable;

	bool is_view() const {
		return kind == SPIRV_TEXTURE || kind == SPIRV_TEXTURE_SAMPLER || kind == SPIRV_TEXEL_BUFFER ||
			(kind == SPIRV_SSBO && read_only);
	}
	bool is_sampler() const { return kind == SPIRV_SAMPLER || kind == SPIRV_TEXTURE_SAMPLER; }
};

struct SpirvInfo {
	bool valid;
	uint32_t version;
	uint32_t generator;
	// VkShaderStageFlagBits of the first entry point, 0 if there is none
	uint32_t stage;
	uint32_t entry_count;
	std::string entry;
	// How many of the variables below still have a name
	unsigned named, unnamed;
	// "location:name" for every input of the stage
	std::string inputs;
	// "s<set>b<binding>:<kind>[:<bytes>][:<name>]" for every resource, and
	// "pc:<bytes>" for push constants. Kinds: ubo, ssbo, tex, samp, texsamp,
	// img (storage image), tbuf and itbuf (texel buffers), as (acceleration
	// structure)
	std::string resources;
	// The same, in the order the shader declares them
	std::vector<SpirvBinding> bindings;
	std::vector<SpirvVarying> in, out;
	// Which of the bindings the code samples or fetches from, in the order
	// it first does
	std::vector<uint32_t> sampled;
	struct Sample {
		uint32_t binding, discards;
		uint32_t result, sampler, sequence;
		bool biased;
		uint8_t direct_outputs = 0;
		uint32_t sampler_binding = UINT32_MAX;
	};
	std::vector<Sample> samples;
	uint32_t discard_count;
};

struct SpirvBufferAccess {
	uint32_t pointer, binding, offset;
	uint32_t matrix_type = 0;
	uint32_t array_remaining = 0;
	bool scalar_in_vec4 = false;
	bool row_major = false;
	uint32_t index_id = 0;
};

struct SpirvEntry {
	bool stage_interface = false;
	uint32_t workgroup_size = 0;
	uint32_t local_size_ids[3]{};
	std::unordered_set<uint32_t> functions, variables;
};

struct SpirvEntryBinding : SpirvBinding {
	uint32_t texture_reads = 0;
	uint32_t array_offset, array_count;
	SpirvVarying::Scalar element_type;
	uint8_t element_bits, element_components;
	bool multisampled;
	SpirvVarying::Scalar sampled_type;
	bool depth, comparison;
	uint32_t image_format;
	SpirvUniformLayout uniforms;
};

struct SpirvEntryInfo {
	ShaderFingerprint::TextureAccess textures;
	struct UniformRead {
		uint32_t offset, bytes;
	};
	std::vector<UniformRead> uniform_reads;
	uint32_t local_size[3];
	bool valid, incomplete_bindings;
	uint32_t discard_count;
	std::vector<SpirvEntryBinding> bindings;
	std::vector<SpirvEntryVarying> in, out;
	struct BuiltinOutput {
		uint32_t builtin, bytes;
	};
	std::vector<BuiltinOutput> builtin_outputs;
};

void SpirvReflect(const uint32_t *code, size_t words, SpirvInfo *info, std::vector<SpirvBufferAccess> *accesses = nullptr);
void SpirvReflectEntry(const uint32_t *code, size_t words, const SpirvEntry &entry, SpirvEntryInfo *info);
