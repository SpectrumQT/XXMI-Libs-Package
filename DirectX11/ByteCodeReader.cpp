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

// Skip only operands with a known extent. A relative index may introduce
// another operand and cannot identify a unique texture register.
static bool record_texture_access(D3D10_SB_OPCODE_TYPE op, const uint8_t *tokens, const uint8_t *end, bool ranged,
		const std::array<uint32_t, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> &range_ids, ShaderBindings &bindings,
		DxbcOperations *operations)
{
	const bool feedback = op >= D3DWDDM1_3_SB_OPCODE_GATHER4_FEEDBACK;
	const bool offset = op == D3D11_SB_OPCODE_GATHER4_PO || op == D3D11_SB_OPCODE_GATHER4_PO_C ||
		op == D3DWDDM1_3_SB_OPCODE_GATHER4_PO_FEEDBACK || op == D3DWDDM1_3_SB_OPCODE_GATHER4_PO_C_FEEDBACK;
	unsigned before_resource = 2 + feedback + offset;
	while (tokens != end) {
		const auto operand = read_u32(tokens);
		do {
			tokens += 4;
			if (tokens == end)
				return false;
		} while (DECODE_IS_D3D10_SB_OPERAND_EXTENDED(read_u32(tokens - 4)));
		const auto type = DECODE_D3D10_SB_OPERAND_TYPE(operand);
		unsigned words = DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(operand);
		for (unsigned i = 0; i < words; ++i)
			if (DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(i, operand) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
				return false;
		if (type == D3D10_SB_OPERAND_TYPE_IMMEDIATE32 || type == D3D10_SB_OPERAND_TYPE_IMMEDIATE64) {
			const auto components = DECODE_D3D10_SB_OPERAND_NUM_COMPONENTS(operand);
			if (components != D3D10_SB_OPERAND_1_COMPONENT && components != D3D10_SB_OPERAND_4_COMPONENT)
				return false;
			words += (components == D3D10_SB_OPERAND_1_COMPONENT ? 1 : 4) *
				(type == D3D10_SB_OPERAND_TYPE_IMMEDIATE32 ? 1 : 2);
		}
		if (words > (end - tokens) / 4)
			return false;
		if (!before_resource) {
			if (type != D3D10_SB_OPERAND_TYPE_RESOURCE || words != (ranged ? 2u : 1u))
				return false;
			const uint32_t slot = read_u32(tokens + (ranged ? 4 : 0));
			if (slot >= bindings.resources.size() || bindings.resources[slot].type != ShaderResourceType::TYPED ||
			    (ranged && range_ids[slot] != read_u32(tokens)))
				return false;
			if (operations) {
				const bool load = op == D3D10_SB_OPCODE_LD || op == D3D10_SB_OPCODE_LD_MS ||
					op == D3DWDDM1_3_SB_OPCODE_LD_FEEDBACK || op == D3DWDDM1_3_SB_OPCODE_LD_MS_FEEDBACK;
				operations->texture_reads[slot] += load ? 65536 : 1;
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
		tokens += words * 4;
		--before_resource;
	}
	return false;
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
					offset = true;
					operations->access = fnv_64_buf(&extra, sizeof(extra), operations->access);
				}
				first_operand += 4;
			}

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
					if (operations->sink && !ranged)
						operations->sink->instruction(token, offset, first_operand, end);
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
				if (!record_texture_access(op, first_operand, end, ranged, range_ids, *out, operations)) {
					if (operations)
						operations->texture_reads.fill(0);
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
