#pragma once
#include "../ShaderFingerprint/TextureAccess.h"

#include <array>
#include <cstdint>
#include <vector>
#include <span>
#include <d3d11.h>

enum class ShaderConstantBufferType : uint8_t
{
	NONE              = 0,
	IMMEDIATE_INDEXED = 1,
	DYNAMIC_INDEXED   = 2
};

struct ShaderConstantBuffer
{
	ShaderConstantBufferType type = ShaderConstantBufferType::NONE;
	uint32_t size = 0;
	int32_t set = -1;
};

enum class ShaderResourceType : uint8_t
{
	NONE       = 0,
	TYPED      = 1,
	STRUCTURED = 2,
	RAW        = 3
};

struct ShaderResource
{
	ShaderResourceType type = ShaderResourceType::NONE;

	// Always D3D_SRV_DIMENSION_BUFFEREX for ShaderResourceType::RAW.
	// Always D3D_SRV_DIMENSION_BUFFER for ShaderResourceType::STRUCTURED.
	D3D_SRV_DIMENSION dimension = D3D_SRV_DIMENSION_UNKNOWN;

	// Only meaningful for ShaderResourceType::STRUCTURED.
	uint32_t stride = 0;

	// The descriptor set a Vulkan shader has it in, -1 otherwise
	int32_t set = -1;
};

struct ShaderSlotRange
{
	uint32_t first = 0;
	uint32_t last = 0;
	uint32_t count = 0;

	void include(uint32_t slot) noexcept
	{
		if (count == 0)
			first = last = slot;

		if (slot < first)
			first = slot;

		if (slot > last)
			last = slot;

		++count;
	}
};

struct ShaderSample
{
	uint32_t discards;
	uint8_t slot;
	bool biased;
	int8_t identity_swizzle = -1;
	uint8_t conditional_outputs = 0;
	uint8_t direct_outputs = 0;
};

struct ShaderBindings
{
	uint32_t target_count = 0;
	std::array<ShaderConstantBuffer, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> constant_buffers{};
	std::array<ShaderResource, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> resources{};
	// The registers of the textures the code samples, in the order it first
	// does, when the shader analysis can identify them.
	std::vector<uint8_t> sampled;
	struct TextureRange {
		uint8_t first, count;
	};
	std::vector<TextureRange> texture_ranges;
	void index_texture_ranges();
	// Includes repeated, non-comparison 2D samples in instruction order.
	std::vector<ShaderSample> samples;
	uint32_t discard_count = 0;

	ShaderSlotRange constant_buffer_slots{};
	ShaderSlotRange resource_slots{};
};

struct DxbcOperand {
	uint32_t token, modifier;
	const uint8_t *data;
	unsigned words;
	bool unsupported_extension;
	uint32_t word(unsigned index) const;
};

struct DxbcInstructionSink {
	virtual void instruction(uint32_t token, bool offset, std::span<const DxbcOperand> operands) = 0;
};

struct DxbcOperations {
	struct Uav {
		uint32_t slot, stride, flags;
		D3D_SRV_DIMENSION dimension;
		uint32_t return_type;
	};
	std::vector<Uav> uavs;
	uint64_t execution = 0;
	DxbcInstructionSink *sink = nullptr;
	std::array<uint32_t, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> texture_reads{};
	std::vector<uint32_t> instructions;
	uint64_t access = 0;
	ShaderFingerprint::TextureAccess textures;
	std::array<uint8_t, D3D11_PS_INPUT_REGISTER_COUNT> interpolation{};
	std::array<uint8_t, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> return_types{};
	std::array<uint8_t, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> sample_counts{};
	uint32_t samples = 0;
	bool resources_known = true;
	bool early_depth_stencil = false;
	bool coverage = false;
	bool inner_coverage = false;
};

bool get_shader_bindings_from_bytecode(const void* data, size_t size, ShaderBindings* out_bindings,
		struct ShaderSamplers *samplers = nullptr, DxbcOperations *operations = nullptr);
// One bit for each t slot declared as a structured or raw buffer.
void get_buffer_srv_slots(const ShaderBindings& bindings, uint64_t slots[2]);
// For a shader not made from the game's bytecode. A driver can give the handle of
// a released replacement to a new shader, which forget_replacement_srv_slots() is for.
void note_replacement_srv_slots(ID3D11DeviceChild* shader, const void* bytecode, size_t size);
void forget_replacement_srv_slots(ID3D11DeviceChild* shader);
