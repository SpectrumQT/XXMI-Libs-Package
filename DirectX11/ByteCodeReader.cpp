#include <algorithm>
#include <bitset>
#include "ByteCodeReader.h"
#include <bit>
#include "um/d3d11TokenizedProgramFormat.hpp"
#include "ShaderDeclarations.h"
#include "../ShaderFingerprint/Fnv.h"

static D3D_SRV_DIMENSION dxbc_dimension_to_srv(D3D10_SB_RESOURCE_DIMENSION d)
{
	switch (d)
	{
	case D3D10_SB_RESOURCE_DIMENSION_BUFFER:            return D3D_SRV_DIMENSION_BUFFER;
	case D3D10_SB_RESOURCE_DIMENSION_TEXTURE1D:         return D3D_SRV_DIMENSION_TEXTURE1D;
	case D3D10_SB_RESOURCE_DIMENSION_TEXTURE1DARRAY:    return D3D_SRV_DIMENSION_TEXTURE1DARRAY;
	case D3D10_SB_RESOURCE_DIMENSION_TEXTURE2D:         return D3D_SRV_DIMENSION_TEXTURE2D;
	case D3D10_SB_RESOURCE_DIMENSION_TEXTURE2DARRAY:    return D3D_SRV_DIMENSION_TEXTURE2DARRAY;
	case D3D10_SB_RESOURCE_DIMENSION_TEXTURE2DMS:       return D3D_SRV_DIMENSION_TEXTURE2DMS;
	case D3D10_SB_RESOURCE_DIMENSION_TEXTURE2DMSARRAY:  return D3D_SRV_DIMENSION_TEXTURE2DMSARRAY;
	case D3D10_SB_RESOURCE_DIMENSION_TEXTURE3D:         return D3D_SRV_DIMENSION_TEXTURE3D;
	case D3D10_SB_RESOURCE_DIMENSION_TEXTURECUBE:       return D3D_SRV_DIMENSION_TEXTURECUBE;
	case D3D10_SB_RESOURCE_DIMENSION_TEXTURECUBEARRAY:  return D3D_SRV_DIMENSION_TEXTURECUBEARRAY;
	case D3D11_SB_RESOURCE_DIMENSION_RAW_BUFFER:        return D3D_SRV_DIMENSION_BUFFEREX;
	case D3D11_SB_RESOURCE_DIMENSION_STRUCTURED_BUFFER: return D3D_SRV_DIMENSION_BUFFER;
	default:                                            return D3D_SRV_DIMENSION_UNKNOWN;
	}
}

static uint32_t read_u32(const uint8_t* ptr)
{
	uint32_t value;
	std::memcpy(&value, ptr, sizeof(value));
	return value;
}

void get_buffer_srv_slots(const ShaderBindings& bindings, uint64_t slots[2])
{
	slots[0] = slots[1] = 0;
	for (size_t i = 0; i < bindings.resources.size(); i++) {
		const ShaderResourceType type = bindings.resources[i].type;
		if (type == ShaderResourceType::STRUCTURED || type == ShaderResourceType::RAW)
			slots[i >> 6] |= 1ull << (i & 63);
	}
}

uint32_t DxbcOperand::word(unsigned index) const
{
	return read_u32(data + index * 4);
}

static bool read_operand(const uint8_t *&p, const uint8_t *end, DxbcOperand &out, bool allow_relative = true)
{
	if (p == end)
		return false;
	out.token = read_u32(p);
	out.modifier = 0;
	out.unsupported_extension = false;
	auto token = out.token;
	p += 4;
	while (DECODE_IS_D3D10_SB_OPERAND_EXTENDED(token)) {
		if (p == end)
			return false;
		token = read_u32(p);
		p += 4;
		const bool modifier = DECODE_D3D10_SB_EXTENDED_OPERAND_TYPE(token) == D3D10_SB_EXTENDED_OPERAND_MODIFIER;
		if (modifier)
			out.modifier = DECODE_D3D10_SB_OPERAND_MODIFIER(token);
		if (!modifier || (token & ~(D3D10_SB_EXTENDED_OPERAND_TYPE_MASK | D3D10_SB_OPERAND_MODIFIER_MASK)))
			out.unsupported_extension = true;
	}
	out.data = p;
	out.words = DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(out.token);
	const auto type = DECODE_D3D10_SB_OPERAND_TYPE(out.token);
	if (type == D3D10_SB_OPERAND_TYPE_IMMEDIATE32 || type == D3D10_SB_OPERAND_TYPE_IMMEDIATE64) {
		const auto components = DECODE_D3D10_SB_OPERAND_NUM_COMPONENTS(out.token);
		if (out.words || (components != D3D10_SB_OPERAND_1_COMPONENT && components != D3D10_SB_OPERAND_4_COMPONENT))
			return false;
		out.words = (components == D3D10_SB_OPERAND_1_COMPONENT ? 1 : 4) *
			(type == D3D10_SB_OPERAND_TYPE_IMMEDIATE32 ? 1 : 2);
		if (out.words > (end - p) / 4)
			return false;
		p += out.words * 4;
		return true;
	}
	const auto dimensions = out.words;
	for (unsigned i = 0; i < dimensions; ++i) {
		const auto index = (out.token >> D3D10_SB_OPERAND_INDEX_REPRESENTATION_SHIFT(i)) & 7;
		if (index == D3D10_SB_OPERAND_INDEX_IMMEDIATE32 || index == D3D10_SB_OPERAND_INDEX_IMMEDIATE32_PLUS_RELATIVE) {
			if (p == end)
				return false;
			p += 4;
		}
		if (index == D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
			continue;
		DxbcOperand relative;
		if (!allow_relative || (index != D3D10_SB_OPERAND_INDEX_RELATIVE && index != D3D10_SB_OPERAND_INDEX_IMMEDIATE32_PLUS_RELATIVE) ||
				!read_operand(p, end, relative, false))
			return false;
		out.words = 0;
	}
	return true;
}

using DxbcLiteral = std::optional<std::pair<uint32_t, uint32_t>>;

static std::span<const DxbcOperand> record_operands(DxbcOperations &operations, uint32_t token, bool offset, bool ranged,
		DxbcLiteral &literal, const uint8_t *p, const uint8_t *end, std::span<DxbcOperand> operands)
{
	unsigned count = 0;
	if (DECODE_D3D10_SB_OPCODE_TYPE(token) == D3D11_SB_OPCODE_INTERFACE_CALL && p != end)
		p += 4;
	while (p < end) {
		if (count == operands.size() || !read_operand(p, end, operands[count])) {
			count = 0;
			break;
		}
		const auto &operand = operands[count++];
		const auto type = DECODE_D3D10_SB_OPERAND_TYPE(operand.token);
		const bool cb = type == D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER;
		if (cb && operand.words != (ranged ? 3u : 2u))
			continue;
		if (cb || operand.modifier) {
			const auto components = type == D3D10_SB_OPERAND_TYPE_TEMP ? 0u : operand.token & 0xfffu;
			const uint32_t read[] = {uint32_t(type), cb ? operand.word(operand.words - 1) : 0, components, operand.modifier};
			operations.access = fnv_64_buf(read, sizeof(read), operations.access);
		}
	}
	const auto op = DECODE_D3D10_SB_OPCODE_TYPE(token);
	literal.reset();
	if (op == D3D10_SB_OPCODE_MOV && count == 2 && !(token & D3D10_SB_INSTRUCTION_SATURATE_MASK) &&
		DECODE_D3D10_SB_OPERAND_TYPE(operands[0].token) == D3D10_SB_OPERAND_TYPE_TEMP && operands[0].words == 1 &&
		DECODE_D3D10_SB_OPERAND_TYPE(operands[1].token) == D3D10_SB_OPERAND_TYPE_IMMEDIATE32 && !operands[1].modifier &&
		!operands[0].unsupported_extension && !operands[1].unsupported_extension) {
		const auto mask = (operands[0].token >> 4) & 15;
		if (std::has_single_bit(mask)) {
			const auto lane = std::countr_zero(mask);
			literal.emplace(operands[0].word(0) * 4 + lane, operands[1].word(operands[1].words == 1 ? 0 : lane));
		}
	}
	auto decoded = operands.first(count);
	if (operations.sink && !ranged)
		operations.sink->instruction(token, offset, decoded);
	return decoded;
}

static bool record_texture_access(D3D10_SB_OPCODE_TYPE op, const uint8_t *tokens, const uint8_t *end, bool ranged,
		const std::array<uint32_t, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> &range_ids, ShaderBindings &bindings,
		DxbcOperations *operations, std::span<const DxbcOperand> operands, const DxbcLiteral &previous)
{
	const bool feedback = op >= D3DWDDM1_3_SB_OPCODE_GATHER4_FEEDBACK;
	const bool offset = op == D3D11_SB_OPCODE_GATHER4_PO || op == D3D11_SB_OPCODE_GATHER4_PO_C ||
		op == D3DWDDM1_3_SB_OPCODE_GATHER4_PO_FEEDBACK || op == D3DWDDM1_3_SB_OPCODE_GATHER4_PO_C_FEEDBACK;
	const unsigned before_resource = 2 + feedback + offset;
	DxbcOperand resource;
	if (operations) {
		if (operands.size() <= before_resource)
			return false;
		resource = operands[before_resource];
	} else {
		for (unsigned i = 0; i <= before_resource; ++i)
			if (!read_operand(tokens, end, resource, false))
				return false;
	}
	const auto operand = resource.token;
	if (DECODE_D3D10_SB_OPERAND_TYPE(operand) != D3D10_SB_OPERAND_TYPE_RESOURCE || resource.words != (ranged ? 2u : 1u))
		return false;
	const uint32_t slot = resource.word(ranged ? 1 : 0);
	if (slot >= bindings.resources.size() || bindings.resources[slot].type != ShaderResourceType::TYPED ||
			(ranged && range_ids[slot] != resource.word(0)))
		return false;
	if (operations) {
		const bool load = op == D3D10_SB_OPCODE_LD || op == D3D10_SB_OPCODE_LD_MS ||
			op == D3DWDDM1_3_SB_OPCODE_LD_FEEDBACK || op == D3DWDDM1_3_SB_OPCODE_LD_MS_FEEDBACK;
		operations->texture_reads[slot] += load ? 65536 : 1;
		using Access = ShaderFingerprint::TextureAccess;
		auto scalar = [&](const DxbcOperand &source, unsigned lane) -> std::optional<uint32_t> {
			if (source.unsupported_extension || source.modifier)
				return {};
			auto type = DECODE_D3D10_SB_OPERAND_TYPE(source.token);
			if (type == D3D10_SB_OPERAND_TYPE_IMMEDIATE32)
				return source.word(source.words == 1 ? 0 : lane);
			if (previous && type == D3D10_SB_OPERAND_TYPE_TEMP && source.words == 1) {
				if (DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(source.token) == D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE)
					lane = 0;
				auto component = (source.token >> (4 + 2 * lane)) & 3;
				if (source.word(0) * 4 + component == previous->first)
					return previous->second;
			}
			return {};
		};
		auto &access = operations->textures;
		const auto dim = bindings.resources[slot].dimension;
		if (dim == D3D_SRV_DIMENSION_TEXTURE1DARRAY || dim == D3D_SRV_DIMENSION_TEXTURE2DARRAY ||
				dim == D3D_SRV_DIMENSION_TEXTURE2DMSARRAY || dim == D3D_SRV_DIMENSION_TEXTURECUBEARRAY)
			access.record(Access::Slice, scalar(operands[1 + feedback], dim == D3D_SRV_DIMENSION_TEXTURE1DARRAY ?
				1 : dim == D3D_SRV_DIMENSION_TEXTURECUBEARRAY ? 3 : 2));
		if ((op == D3D10_SB_OPCODE_SAMPLE_L || op == D3DWDDM1_3_SB_OPCODE_SAMPLE_L_FEEDBACK) && operands.size() > before_resource + 2)
			access.record(Access::Lod, scalar(operands[before_resource + 2], 0));
		if (op == D3D10_1_SB_OPCODE_GATHER4 || op == D3D11_SB_OPCODE_GATHER4_C || offset ||
				op == D3DWDDM1_3_SB_OPCODE_GATHER4_FEEDBACK || op == D3DWDDM1_3_SB_OPCODE_GATHER4_C_FEEDBACK) {
			const unsigned sampler = before_resource + 1;
			if (sampler < operands.size() && DECODE_D3D10_SB_OPERAND_TYPE(operands[sampler].token) == D3D10_SB_OPERAND_TYPE_SAMPLER)
				access.record(Access::Gather, (operands[sampler].token >> 4) & 3);
			else
				access.record(Access::Gather, {});
			if (offset)
				access.record(Access::Offset, {});
		}
	}
	if (operations && DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(operand) == D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE) {
		const uint32_t read[] = {uint32_t(op), uint32_t(DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(operand))};
		operations->access = fnv_64_buf(read, sizeof(read), operations->access);
	}
	if (bindings.resources[slot].dimension == D3D_SRV_DIMENSION_TEXTURE2D) {
		const bool bias = op == D3D10_SB_OPCODE_SAMPLE_B || op == D3DWDDM1_3_SB_OPCODE_SAMPLE_B_CLAMP_FEEDBACK;
		if (bias || op == D3D10_SB_OPCODE_SAMPLE || op == D3D10_SB_OPCODE_SAMPLE_L || op == D3D10_SB_OPCODE_SAMPLE_D ||
		    op == D3DWDDM1_3_SB_OPCODE_SAMPLE_CLAMP_FEEDBACK || op == D3DWDDM1_3_SB_OPCODE_SAMPLE_L_FEEDBACK ||
		    op == D3DWDDM1_3_SB_OPCODE_SAMPLE_D_CLAMP_FEEDBACK) {
			auto &sample = bindings.samples.emplace_back(bindings.discard_count, static_cast<uint8_t>(slot), bias);
			if (DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(operand) == D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE)
				sample.identity_swizzle = DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE(operand) == D3D10_SB_OPERAND_4_COMPONENT_NOSWIZZLE;
		}
	}
	if (!std::ranges::contains(bindings.sampled, slot))
		bindings.sampled.push_back(static_cast<uint8_t>(slot));
	return true;
}

bool get_shader_bindings_from_bytecode(const void* data, size_t size, ShaderBindings* out, ShaderSamplers *samplers,
		DxbcOperations *operations)
{
	if (!data || !out || size < 32)
		return false;

	const uint8_t* p = static_cast<const uint8_t*>(data);
	if (read_u32(p) != MAKEFOURCC('D', 'X', 'B', 'C'))
		return false;

	const uint32_t num_chunks = read_u32(p + 0x1C);
	if (num_chunks > (size - 0x20) / sizeof(uint32_t))
		return false;

	for (uint32_t i = 0; i < num_chunks; ++i)
	{
		const uint32_t offset = read_u32(p + 0x20 + i * sizeof(uint32_t));

		// A chunk table entry pointing outside the container makes the DXBC invalid.
		if (offset > size || size - offset < 8)
			return false;

		// Each DXBC chunk starts with a FourCC and payload size.
		const uint8_t* chunk = p + offset;
		const uint32_t fourcc = read_u32(chunk + 0);
		if (fourcc != MAKEFOURCC('S', 'H', 'D', 'R') &&
			fourcc != MAKEFOURCC('S', 'H', 'E', 'X'))
			continue;

		// The chunk payload must fit entirely within the DXBC container.
		const uint32_t chunk_size = read_u32(chunk + 4);
		if (chunk_size < 8 || chunk_size > size - offset - 8)
			return false;

		const uint32_t version = read_u32(chunk + 8);
		const uint32_t major = DECODE_D3D10_SB_TOKENIZED_PROGRAM_MAJOR_VERSION(version);
		const uint32_t minor = DECODE_D3D10_SB_TOKENIZED_PROGRAM_MINOR_VERSION(version);

		const bool ranged = major == 5 && minor == 1;
		if (major != 4 && !(major == 5 && minor <= 1))
			return false;

		const uint32_t dword_count = read_u32(chunk + 12);
		const size_t token_bytes = static_cast<size_t>(dword_count) * sizeof(uint32_t);
		if (dword_count < 2 || token_bytes > chunk_size || (operations && token_bytes != chunk_size))
			return false;

		// The first two DWORDs are the version and token count.
		// The remaining DWORDs contain tokenized instructions and custom-data blocks.
		const uint8_t* tokens = chunk + 16;
		uint32_t remaining = dword_count - 2;
		std::array<uint32_t, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> range_ids{};
		unsigned branch_depth = 0;
		uint32_t texture_read = 0;
		DxbcLiteral literal;
		const auto stage = DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(version);
		std::bitset<D3D10_SB_NUM_OPCODES> declarations;
		std::vector<uint64_t> execution;
		uint8_t outputs = 0;
		uint8_t repeated_outputs = 0;
		bool track_access = operations || DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(version) == D3D10_SB_PIXEL_SHADER;

		while (remaining)
		{
			const uint32_t token = read_u32(tokens);
			const D3D10_SB_OPCODE_TYPE op = DECODE_D3D10_SB_OPCODE_TYPE(token);

			// Custom-data block: its length is stored in the second DWORD.
			if (op == D3D10_SB_OPCODE_CUSTOMDATA)
			{
				if (remaining < 2)
					return false;

				const uint32_t length = read_u32(tokens + sizeof(uint32_t));
				if (length < 2 || length > remaining)
					return false;

				tokens += length * sizeof(uint32_t);
				remaining -= length;
				continue;
			}

			const uint32_t length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(token);

			if (!length || length > remaining)
				return false;
			
			const uint8_t* end = tokens + length * sizeof(uint32_t);
			const uint8_t* first_operand = tokens + 4;
			bool offset = false;
			while (first_operand < end && DECODE_IS_D3D10_SB_OPCODE_EXTENDED(read_u32(first_operand - 4))) {
				const auto extra = read_u32(first_operand);
				if (operations && DECODE_D3D10_SB_EXTENDED_OPCODE_TYPE(extra) == D3D10_SB_EXTENDED_OPCODE_SAMPLE_CONTROLS) {
					std::array<uint32_t, 3> values;
					for (unsigned axis = 0; axis < 3; ++axis)
						values[axis] = (DECODE_IMMEDIATE_D3D10_SB_ADDRESS_OFFSET(axis, extra) ^ 8u) - 8u;
					offset = values != std::array<uint32_t, 3>{};
					operations->textures.offset(texture_read, values);
					if (offset)
						operations->access = fnv_64_buf(&extra, sizeof(extra), operations->access);
				}
				first_operand += 4;
			}

			DxbcOperand operands[8];
			std::span<const DxbcOperand> decoded;
			const auto previous = literal;
			if (operations) {
				if (op >= D3D10_SB_NUM_OPCODES || DECODE_IS_D3D10_SB_OPCODE_EXTENDED(read_u32(first_operand - 4)))
					return false;
				if (op == D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS && (token & D3D11_SB_GLOBAL_FLAG_FORCE_EARLY_DEPTH_STENCIL))
					operations->early_depth_stencil = true;
				if (op >= D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED && op <= D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_STRUCTURED) {
					const bool typed = op == D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED;
					const bool structured = op == D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_STRUCTURED;
					if (ranged || length != 3u + (typed || structured)) {
						operations->resources_known = false;
					} else {
						const auto operand = read_u32(tokens + 4);
						if (DECODE_D3D10_SB_OPERAND_TYPE(operand) != D3D11_SB_OPERAND_TYPE_UNORDERED_ACCESS_VIEW ||
							DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(operand) != D3D10_SB_OPERAND_INDEX_1D ||
							DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, operand) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
							return false;
						auto dim = typed ? dxbc_dimension_to_srv(DECODE_D3D10_SB_RESOURCE_DIMENSION(token)) : D3D_SRV_DIMENSION_BUFFER;
						const uint32_t stride = structured ? read_u32(tokens + 12) : 0;
						const uint32_t types = typed ? read_u32(tokens + 12) : 0;
						const auto type = DECODE_D3D10_SB_RESOURCE_RETURN_TYPE(types, 0);
						if ((structured && !stride) || types != unsigned(type) * 0x1111u || dim == D3D_SRV_DIMENSION_UNKNOWN)
							operations->resources_known = false;
						operations->uavs.push_back({read_u32(tokens + 8), stride, token, dim, unsigned(type)});
					}
				}
				if (stage != D3D10_SB_VERTEX_SHADER && stage != D3D10_SB_PIXEL_SHADER) {
					if (op == D3D11_SB_OPCODE_DCL_THREAD_GROUP &&
							(length != 4 || !read_u32(tokens + 4) || !read_u32(tokens + 8) || !read_u32(tokens + 12)))
						return false;
					if ((op >= D3D10_SB_OPCODE_DCL_GS_OUTPUT_PRIMITIVE_TOPOLOGY && op <= D3D10_SB_OPCODE_DCL_MAX_OUTPUT_VERTEX_COUNT) ||
						(op >= D3D11_SB_OPCODE_DCL_INPUT_CONTROL_POINT_COUNT && op <= D3D11_SB_OPCODE_DCL_THREAD_GROUP) ||
						op == D3D11_SB_OPCODE_DCL_STREAM || op == D3D11_SB_OPCODE_DCL_GS_INSTANCE_COUNT ||
						op == D3D11_SB_OPCODE_DCL_THREAD_GROUP_SHARED_MEMORY_RAW ||
						op == D3D11_SB_OPCODE_DCL_THREAD_GROUP_SHARED_MEMORY_STRUCTURED ||
						(stage == D3D11_SB_COMPUTE_SHADER && op == D3D10_SB_OPCODE_DCL_INPUT)) {
						declarations.set(op);
						const auto key = fnv_64_buf(tokens, length * 4);
						if (op == D3D11_SB_OPCODE_DCL_STREAM ||
							op == D3D11_SB_OPCODE_DCL_HS_FORK_PHASE_INSTANCE_COUNT ||
							op == D3D11_SB_OPCODE_DCL_HS_JOIN_PHASE_INSTANCE_COUNT)
							operations->execution = fnv_64_buf(&key, sizeof(key), operations->execution);
						else
							execution.push_back(key);
					}
				}
				if (op == D3D10_SB_OPCODE_SAMPLE || op == D3D10_SB_OPCODE_SAMPLE_B ||
					op == D3D10_SB_OPCODE_SAMPLE_L || op == D3D10_SB_OPCODE_SAMPLE_D ||
					op == D3DWDDM1_3_SB_OPCODE_SAMPLE_CLAMP_FEEDBACK || op == D3DWDDM1_3_SB_OPCODE_SAMPLE_B_CLAMP_FEEDBACK ||
					op == D3DWDDM1_3_SB_OPCODE_SAMPLE_L_FEEDBACK || op == D3DWDDM1_3_SB_OPCODE_SAMPLE_D_CLAMP_FEEDBACK)
					++operations->samples;
				if (!(op >= D3D10_SB_OPCODE_DCL_RESOURCE && op <= D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS) &&
					!(op >= D3D11_SB_OPCODE_DCL_STREAM && op <= D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED) &&
					op != D3D11_SB_OPCODE_DCL_GS_INSTANCE_COUNT && op != D3D11_SB_OPCODE_HS_DECLS) {
					UINT flags = token & (D3D10_SB_INSTRUCTION_SATURATE_MASK | D3D11_SB_INSTRUCTION_PRECISE_VALUES_MASK);
					if (op == D3D10_SB_OPCODE_IF || op == D3D10_SB_OPCODE_DISCARD || op == D3D10_SB_OPCODE_BREAKC ||
						op == D3D10_SB_OPCODE_CONTINUEC || op == D3D10_SB_OPCODE_RETC || op == D3D10_SB_OPCODE_CALLC)
						flags |= token & D3D10_SB_INSTRUCTION_TEST_BOOLEAN_MASK;
					if ((op == D3D10_SB_OPCODE_ADD || op == D3D10_SB_OPCODE_MUL || op == D3D10_SB_OPCODE_MAD) &&
						end - first_operand >= 4)
						flags |= std::popcount(read_u32(first_operand) & 0xf0u) << 24;
					operations->instructions.push_back(op | flags);
					decoded = record_operands(*operations, token, offset, ranged, literal, first_operand, end, operands);
				}
			}

			const auto sample_count = out->samples.size();
			switch (op)
			{
			case D3D10_SB_OPCODE_DCL_INPUT:
				if (operations && DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(version) == D3D10_SB_PIXEL_SHADER) {
					if (first_operand == end)
						return false;
					const auto type = DECODE_D3D10_SB_OPERAND_TYPE(read_u32(first_operand));
					// D3D11_SB_OPERAND_TYPE_INNER_COVERAGE is missing from the bundled D3D11 header.
					constexpr unsigned inner_coverage = 42;
					operations->coverage |= type == D3D11_SB_OPERAND_TYPE_INPUT_COVERAGE_MASK;
					operations->inner_coverage |= type == inner_coverage;
				}
				break;
			case D3D10_SB_OPCODE_DCL_INPUT_PS:
			case D3D10_SB_OPCODE_DCL_INPUT_PS_SGV:
			case D3D10_SB_OPCODE_DCL_INPUT_PS_SIV:
			{
				if (!operations)
					break;
				const auto tail = op == D3D10_SB_OPCODE_DCL_INPUT_PS ? 4 : 8;
				if (end - first_operand < tail + 4)
					return false;
				const auto operand = read_u32(first_operand);
				if (DECODE_D3D10_SB_OPERAND_TYPE(operand) != D3D10_SB_OPERAND_TYPE_INPUT)
					break;
				if (DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(operand) != D3D10_SB_OPERAND_INDEX_1D ||
					DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, operand) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
					return false;
				const auto reg = read_u32(end - tail);
				const auto mode = op == D3D10_SB_OPCODE_DCL_INPUT_PS_SGV ?
					D3D10_SB_INTERPOLATION_CONSTANT : DECODE_D3D10_SB_INPUT_INTERPOLATION_MODE(token);
				if (reg >= operations->interpolation.size() ||
					(operations->interpolation[reg] && operations->interpolation[reg] != mode))
					return false;
				operations->interpolation[reg] = uint8_t(mode);
				break;
			}
			case D3D10_SB_OPCODE_DCL_OUTPUT:
				if (length >= 3 && DECODE_D3D10_SB_TOKENIZED_PROGRAM_TYPE(version) == D3D10_SB_PIXEL_SHADER &&
				    DECODE_D3D10_SB_OPERAND_TYPE(read_u32(tokens + 4)) == D3D10_SB_OPERAND_TYPE_OUTPUT)
					++out->target_count;
				break;
			case D3D10_SB_OPCODE_DCL_RESOURCE:
			case D3D11_SB_OPCODE_DCL_RESOURCE_RAW:
			case D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED:
			{
				if (length < 2)
					return false;

				const bool raw = op == D3D11_SB_OPCODE_DCL_RESOURCE_RAW;
				const bool structured = op == D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED;
				const uint32_t resource = read_u32(tokens + 4);
				uint32_t index_token = 2;
				for (uint32_t operand = resource; DECODE_IS_D3D10_SB_OPERAND_EXTENDED(operand); ++index_token) {
					if (index_token >= length)
						return false;
					operand = read_u32(tokens + index_token * 4);
				}

				// SM5.1 encodes a range ID before its bounds, with the space after
				// the optional return type or stride.
				const uint32_t value_token = index_token + (ranged ? 3 : 1);
				const uint32_t space_token = value_token + !raw;
				if (length < space_token + ranged)
					return false;

				const auto index_dimension = ranged ? D3D10_SB_OPERAND_INDEX_3D : D3D10_SB_OPERAND_INDEX_1D;
				if (DECODE_D3D10_SB_OPERAND_TYPE(resource) != D3D10_SB_OPERAND_TYPE_RESOURCE ||
					DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(resource) != index_dimension ||
					DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, resource) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32) {
					if (operations)
						operations->resources_known = false;
					break;
				}

				const uint32_t first = read_u32(tokens + (index_token + ranged) * 4);
				uint32_t last = first;
				if (ranged) {
					if (DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, resource) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32 ||
						DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(2, resource) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32 ||
						read_u32(tokens + space_token * 4) != 0)
						break;
					last = read_u32(tokens + (index_token + 2) * 4);
				}

				ShaderResource declaration;
				if (raw) {
					declaration.type = ShaderResourceType::RAW;
					declaration.dimension = D3D_SRV_DIMENSION_BUFFEREX;
				} else if (structured) {
					declaration.type = ShaderResourceType::STRUCTURED;
					declaration.dimension = D3D_SRV_DIMENSION_BUFFER;
					declaration.stride = read_u32(tokens + value_token * 4);
				} else {
					declaration.type = ShaderResourceType::TYPED;
					declaration.dimension = dxbc_dimension_to_srv(DECODE_D3D10_SB_RESOURCE_DIMENSION(token));
				}
				if (operations && last >= out->resources.size())
					operations->resources_known = false;
				for (uint32_t slot = first; slot <= last && slot < out->resources.size(); ++slot) {
					if (operations && declaration.type == ShaderResourceType::TYPED) {
						const auto types = read_u32(tokens + value_token * 4);
						const auto type = DECODE_D3D10_SB_RESOURCE_RETURN_TYPE(types, 0);
						if (types == unsigned(type) * 0x1111u)
							operations->return_types[slot] = uint8_t(type);
						if (declaration.dimension == D3D_SRV_DIMENSION_TEXTURE2DMS ||
								declaration.dimension == D3D_SRV_DIMENSION_TEXTURE2DMSARRAY)
							operations->sample_counts[slot] = uint8_t(DECODE_D3D10_SB_RESOURCE_SAMPLE_COUNT(token));
					}
					if (ranged)
						range_ids[slot] = read_u32(tokens + index_token * 4);
					out->resources[slot] = declaration;
					out->resource_slots.include(slot);
				}
				break;
			}

			case D3D10_SB_OPCODE_DCL_SAMPLER:
			{
				if (!samplers || length != (ranged ? 6u : 3u)) {
					if (operations)
						operations->resources_known = false;
					break;
				}
				const auto operand = read_u32(tokens + 4);
				if (DECODE_D3D10_SB_OPERAND_TYPE(operand) != D3D10_SB_OPERAND_TYPE_SAMPLER ||
				    DECODE_IS_D3D10_SB_OPERAND_EXTENDED(operand) || (ranged && read_u32(tokens + 20))) {
					if (operations)
						operations->resources_known = false;
					break;
				}
				const auto first = read_u32(tokens + (ranged ? 12 : 8));
				const auto last = ranged ? read_u32(tokens + 16) : first;
				if (first <= last && last < samplers->slots.size())
					samplers->declare(first, last - first + 1, DECODE_D3D10_SB_SAMPLER_MODE(token));
				else if (operations)
					operations->resources_known = false;
				break;
			}
			case D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER:
			{
				// SM5.1 has a range ID, its lower and upper bounds, the vector count and the space.
				if (length < (ranged ? 7u : 4u))
					return false;
				const uint32_t cb = read_u32(tokens + 4);
				if (DECODE_D3D10_SB_OPERAND_TYPE(cb) != D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER ||
					DECODE_IS_D3D10_SB_OPERAND_EXTENDED(cb) ||
					DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(cb) != (ranged ? D3D10_SB_OPERAND_INDEX_3D : D3D10_SB_OPERAND_INDEX_2D) ||
					DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, cb) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32 ||
					DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(1, cb) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32 ||
					(ranged && (DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(2, cb) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32 ||
						read_u32(tokens + 24) != 0))) {
					if (operations)
						operations->resources_known = false;
					break;
				}

				const uint32_t first = read_u32(tokens + (ranged ? 12 : 8));
				const uint32_t last = ranged ? read_u32(tokens + 16) : first;
				const uint32_t size = read_u32(tokens + (ranged ? 20 : 12));
				if (operations && last >= out->constant_buffers.size())
					operations->resources_known = false;
				for (uint32_t slot = first; slot <= last && slot < out->constant_buffers.size(); ++slot) {
					auto& binding = out->constant_buffers[slot];
					binding.size = size;
					binding.type = DECODE_D3D10_SB_CONSTANT_BUFFER_ACCESS_PATTERN(token) == D3D10_SB_CONSTANT_BUFFER_DYNAMIC_INDEXED
						? ShaderConstantBufferType::DYNAMIC_INDEXED : ShaderConstantBufferType::IMMEDIATE_INDEXED;
					out->constant_buffer_slots.include(slot);
				}
				break;
			}

			case D3D10_SB_OPCODE_IF:
			case D3D10_SB_OPCODE_LOOP:
			case D3D10_SB_OPCODE_SWITCH:
				++branch_depth;
				break;
			case D3D10_SB_OPCODE_ENDIF:
			case D3D10_SB_OPCODE_ENDLOOP:
			case D3D10_SB_OPCODE_ENDSWITCH:
				if (!branch_depth)
					return false;
				--branch_depth;
				break;
			case D3D10_SB_OPCODE_DISCARD:
				++out->discard_count;
				break;
			case D3D10_SB_OPCODE_LD:
			case D3D10_SB_OPCODE_LD_MS:
			case D3D10_SB_OPCODE_SAMPLE:
			case D3D10_SB_OPCODE_SAMPLE_C:
			case D3D10_SB_OPCODE_SAMPLE_C_LZ:
			case D3D10_SB_OPCODE_SAMPLE_L:
			case D3D10_SB_OPCODE_SAMPLE_D:
			case D3D10_SB_OPCODE_SAMPLE_B:
			case D3D10_1_SB_OPCODE_GATHER4:
			case D3D11_SB_OPCODE_GATHER4_C:
			case D3D11_SB_OPCODE_GATHER4_PO:
			case D3D11_SB_OPCODE_GATHER4_PO_C:
			case D3DWDDM1_3_SB_OPCODE_GATHER4_FEEDBACK:
			case D3DWDDM1_3_SB_OPCODE_GATHER4_C_FEEDBACK:
			case D3DWDDM1_3_SB_OPCODE_GATHER4_PO_FEEDBACK:
			case D3DWDDM1_3_SB_OPCODE_GATHER4_PO_C_FEEDBACK:
			case D3DWDDM1_3_SB_OPCODE_LD_FEEDBACK:
			case D3DWDDM1_3_SB_OPCODE_LD_MS_FEEDBACK:
			case D3DWDDM1_3_SB_OPCODE_SAMPLE_L_FEEDBACK:
			case D3DWDDM1_3_SB_OPCODE_SAMPLE_C_LZ_FEEDBACK:
			case D3DWDDM1_3_SB_OPCODE_SAMPLE_CLAMP_FEEDBACK:
			case D3DWDDM1_3_SB_OPCODE_SAMPLE_B_CLAMP_FEEDBACK:
			case D3DWDDM1_3_SB_OPCODE_SAMPLE_D_CLAMP_FEEDBACK:
			case D3DWDDM1_3_SB_OPCODE_SAMPLE_C_CLAMP_FEEDBACK:
			{
				if (!track_access)
					break;
				++texture_read;
				if (!record_texture_access(op, first_operand, end, ranged, range_ids, *out, operations, decoded, previous)) {
					if (operations) {
						operations->textures.reads_complete = false;
						operations->texture_reads.fill(0);
					}
					out->sampled.clear();
					out->samples.clear();
					track_access = false;
				} else if (branch_depth && out->samples.size() != sample_count)
					out->samples.back().conditional_outputs = outputs;
				// A sample can write directly to an output. Only later samples see that write.
				[[fallthrough]];
			}
			default:
				// Only direct pixel output destinations carry a stable render-target index.
				if (track_access && end - first_operand >= 8) {
					const auto dst = read_u32(first_operand);
					if (DECODE_D3D10_SB_OPERAND_TYPE(dst) == D3D10_SB_OPERAND_TYPE_OUTPUT &&
					    !DECODE_IS_D3D10_SB_OPERAND_EXTENDED(dst) &&
					    DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(dst) == D3D10_SB_OPERAND_INDEX_1D &&
					    DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, dst) == D3D10_SB_OPERAND_INDEX_IMMEDIATE32 &&
					    read_u32(first_operand + 4) < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT) {
						const auto bit = static_cast<uint8_t>(1u << read_u32(first_operand + 4));
						repeated_outputs |= outputs & bit;
						outputs |= bit;
						if (out->samples.size() > sample_count && DECODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(dst) == D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL)
							out->samples.back().direct_outputs = bit;
					}
				}
				break;
			}

			tokens = end;
			remaining -= length;
		}

		if (operations) {
			if (branch_depth)
				return false;
			operations->resources_known &= !ranged;
			switch (stage) {
			case D3D11_SB_COMPUTE_SHADER:
				if (!declarations[D3D11_SB_OPCODE_DCL_THREAD_GROUP])
					return false;
				break;
			case D3D10_SB_GEOMETRY_SHADER:
				if (!declarations[D3D10_SB_OPCODE_DCL_GS_INPUT_PRIMITIVE] ||
					!declarations[D3D10_SB_OPCODE_DCL_GS_OUTPUT_PRIMITIVE_TOPOLOGY] ||
					!declarations[D3D10_SB_OPCODE_DCL_MAX_OUTPUT_VERTEX_COUNT])
					return false;
				break;
			case D3D11_SB_HULL_SHADER:
				if (!declarations[D3D11_SB_OPCODE_DCL_OUTPUT_CONTROL_POINT_COUNT] ||
					!declarations[D3D11_SB_OPCODE_DCL_TESS_PARTITIONING] ||
					!declarations[D3D11_SB_OPCODE_DCL_TESS_OUTPUT_PRIMITIVE])
					return false;
				[[fallthrough]];
			case D3D11_SB_DOMAIN_SHADER:
				if (!declarations[D3D11_SB_OPCODE_DCL_INPUT_CONTROL_POINT_COUNT] || !declarations[D3D11_SB_OPCODE_DCL_TESS_DOMAIN])
					return false;
				break;
			}
		}
		if (repeated_outputs)
			for (auto &sample : out->samples)
				sample.direct_outputs &= ~repeated_outputs;
		if (!execution.empty()) {
			std::ranges::sort(execution);
			operations->execution = fnv_64_buf(execution.data(), execution.size() * sizeof(uint64_t), operations->execution);
		}
		return true;
	}

	return false;
}
