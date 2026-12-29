#include "Spirv.h"

#include <algorithm>
#include <type_traits>
#include <unordered_map>
#include <vector>

enum {
	OpName = 5,
	OpEntryPoint = 15,
	OpTypeBool = 20,
	OpTypeInt = 21,
	OpTypeFloat = 22,
	OpTypeVector = 23,
	OpTypeMatrix = 24,
	OpTypeImage = 25,
	OpTypeSampler = 26,
	OpTypeSampledImage = 27,
	OpTypeArray = 28,
	OpTypeRuntimeArray = 29,
	OpTypeStruct = 30,
	OpTypePointer = 32,
	OpConstant = 43,
	OpConstantComposite = 44,
	OpConstantNull = 46,
	OpCompositeConstruct = 80,
	OpVariable = 59,
	OpFunctionCall = 57,
	OpLoad = 61,
	OpStore = 62,
	OpAccessChain = 65,
	OpInBoundsAccessChain = 66,
	OpSampledImage = 86,
	OpImageSampleImplicitLod = 87,
	OpImageSampleExplicitLod = 88,
	OpImageSampleDrefImplicitLod = 89,
	OpImageSampleDrefExplicitLod = 90,
	OpImageSampleProjDrefImplicitLod = 93,
	OpImageSampleProjDrefExplicitLod = 94,
	OpImageFetch = 95,
	OpImageGather = 96,
	OpImageDrefGather = 97,
	OpImage = 100,
	OpDecorate = 71,
	OpMemberDecorate = 72,
	OpLabel = 248,
	OpKill = 252,
	OpImageSparseSampleDrefImplicitLod = 307,
	OpImageSparseSampleDrefExplicitLod = 308,
	OpImageSparseSampleProjDrefImplicitLod = 311,
	OpImageSparseSampleProjDrefExplicitLod = 312,
	OpImageSparseDrefGather = 315,
	OpTerminateInvocation = 4416,
	OpDemoteToHelperInvocation = 5380,
	OpTypeAccelerationStructureKHR = 5341,
};

enum {
	DecorationBufferBlock = 3,
	DecorationArrayStride = 6,
	DecorationRowMajor = 4,
	DecorationMatrixStride = 7,
	DecorationBuiltIn = 11,
	DecorationNoPerspective = 13,
	DecorationFlat = 14,
	DecorationPatch = 15,
	DecorationCentroid = 16,
	DecorationSample = 17,
	DecorationNonWritable = 24,
	DecorationLocation = 30,
	DecorationComponent = 31,
	DecorationIndex = 32,
	DecorationBinding = 33,
	DecorationDescriptorSet = 34,
	DecorationOffset = 35,
};

enum {
	StorageUniformConstant = 0,
	StorageInput = 1,
	StorageUniform = 2,
	StorageOutput = 3,
	StoragePushConstant = 9,
	StorageStorageBuffer = 12,
};

const uint32_t SPIRV_MAGIC = 0x07230203;
const uint32_t NONE = 0xffffffff;
const uint32_t DIM_BUFFER = 5;

struct Id {
	// The instruction that defines the id, 0 if none of interest does
	uint32_t op;
	// Its operands after the result id. For a constant, its first word.
	const uint32_t *operands;
	uint32_t count;
	uint32_t value;

	const uint32_t *name_instruction;
	uint32_t set = NONE, binding = NONE, location = NONE;
	uint32_t array_stride;
	bool buffer_block, non_writable, flat;
	// By member, for a struct
	std::vector<uint32_t> offsets;
	struct MatrixLayout {
		uint32_t stride;
		bool row_major;
	};
	std::vector<MatrixLayout> matrices;
	// For a variable: which of SpirvInfo::bindings it is
	uint32_t described = NONE;
};

struct EntryId : Id {
	uint32_t uniform_offset = NONE;
	uint32_t texture_reads = 0;
	uint32_t component = 0;
	uint32_t index = 0;
	uint32_t builtin = NONE;
	bool no_perspective = false, centroid = false, sample = false;
	bool depth_image = false, comparison_sampler = false, patch = false;
};

static SpirvVarying::Scalar scalar_type(const Id &type, uint8_t *bits = nullptr)
{
	if (type.count) {
		const auto width = type.operands[0];
		if (width != 32 && (!bits || (width != 8 && width != 16 && width != 64)))
			return SpirvVarying::Unknown;
		if (bits)
			*bits = uint8_t(width);
		if (type.op == OpTypeFloat)
			return SpirvVarying::Float;
		if (type.op == OpTypeInt && type.count >= 2)
			return type.operands[1] ? SpirvVarying::Signed : SpirvVarying::Unsigned;
	}
	return SpirvVarying::Unknown;
}

static SpirvVarying::Scalar buffer_element(const auto &ids, const Id *type, uint8_t &bits, uint8_t &components)
{
	components = 1;
	if (type->op == OpTypeVector) {
		if (type->count != 2 || type->operands[0] >= ids.size() || type->operands[1] < 2 || type->operands[1] > 4)
			return SpirvVarying::Unknown;
		components = uint8_t(type->operands[1]);
		type = &ids[type->operands[0]];
	}
	return scalar_type(*type, &bits);
}

static void append_literal(std::string &text, const uint32_t *instruction, uint32_t first)
{
	const char *chars = reinterpret_cast<const char *>(instruction + first);
	const auto size = ((instruction[0] >> 16) - first) * sizeof(uint32_t);
	const size_t start = text.size();
	text.append(chars, strnlen(chars, size));

	// These end up in a CSV where a space separates entries
	for (size_t i = start; i < text.size(); ++i) {
		char &c = text[i];
		if (c == ',' || c == ' ' || c == ':' || (unsigned char)c < 0x20)
			c = '_';
	}
}

template<class T>
static uint32_t type_bytes(const std::vector<T> &ids, uint32_t type, Id::MatrixLayout matrix, int depth,
		SpirvUniformLayout *uniforms = nullptr, uint32_t offset = 0)
{
	auto *layout = std::is_same_v<T, EntryId> ? uniforms : nullptr;
	const Id *id;
	uint32_t bytes = 0, member, end, i;

	if (type >= ids.size() || depth > 16 || (layout && layout->members.size() + layout->matrices.size() >= 4096))
		return 0;
	id = &ids[type];

	switch (id->op) {
		case OpTypeBool:
			return layout ? 0 : 4;
		case OpTypeInt:
		case OpTypeFloat:
		case OpTypeVector: {
			if (!layout) {
				if (id->op == OpTypeVector)
					return id->count >= 2 ? id->operands[1] * type_bytes(ids, id->operands[0], {}, depth + 1) : 0;
				return id->count ? id->operands[0] / 8 : 0;
			}
			uint8_t components, bits;
			const auto scalar = buffer_element(ids, id, bits, components);
			if (scalar == SpirvVarying::Unknown)
				return 0;
			layout->members.push_back({offset, scalar, bits, components});
			return components * (bits / 8);
		}
		case OpTypeMatrix: {
			if (id->count < 2 || id->operands[0] >= ids.size())
				return 0;
			const auto &column = ids[id->operands[0]];
			if (column.op != OpTypeVector || column.count < 2)
				return 0;
			const auto rows = column.operands[1], columns = id->operands[1];
			const auto scalar = layout || !matrix.stride ? type_bytes(ids, column.operands[0], {}, depth + 1) : 0;
			if (layout) {
				if (!scalar || !matrix.stride || rows < 2 || rows > 4 || columns < 2 || columns > 4 ||
						matrix.stride > UINT32_MAX / (matrix.row_major ? rows : columns))
					return 0;
				layout->matrices.push_back({offset, matrix.stride, rows, columns, scalar * 8, matrix.row_major});
			}
			return matrix.stride ? (matrix.row_major ? rows : columns) * matrix.stride : rows * columns * scalar;
		}
		case OpTypeArray: {
			if (id->count < 2 || id->operands[1] >= ids.size())
				return 0;
			const auto &length = ids[id->operands[1]];
			const auto count = length.value;
			if (!layout)
				return count * (id->array_stride ? id->array_stride : type_bytes(ids, id->operands[0], matrix, depth + 1));
			if (length.op != OpConstant || length.count != 3 || !count || !id->array_stride ||
					count > UINT32_MAX / id->array_stride)
				return 0;
			const auto members = layout->members.size(), matrices = layout->matrices.size();
			if (!type_bytes(ids, id->operands[0], matrix, depth + 1, layout, offset))
				return 0;
			const SpirvArray array{count, id->array_stride};
			for (size_t j = members; j < layout->members.size(); ++j)
				layout->members[j].arrays.push_back(array);
			for (size_t j = matrices; j < layout->matrices.size(); ++j)
				layout->matrices[j].arrays.push_back(array);
			return count * id->array_stride;
		}
		case OpTypeStruct:
			for (i = 0; i < id->count; i++) {
				if (i >= id->offsets.size() || id->offsets[i] == NONE) {
					if (layout)
						return 0;
					continue;
				}
				if (layout && id->offsets[i] > UINT32_MAX - offset)
					return 0;
				member = type_bytes(ids, id->operands[i],
					i < id->matrices.size() ? id->matrices[i] : Id::MatrixLayout{}, depth + 1, layout, offset + id->offsets[i]);
				if (layout && (!member || member > UINT32_MAX - id->offsets[i]))
					return 0;
				end = id->offsets[i] + member;
				if (end > bytes)
					bytes = end;
			}
			return bytes;
	}

	return 0;
}

template<class T, class Info>
static void describe_resource(const std::vector<T> &ids, T *variable, uint32_t storage, Info *info)
{
	constexpr bool fingerprint = std::is_same_v<Info, SpirvEntryInfo>;
	static const char *const kinds[] = { "ubo", "ssbo", "tex", "samp", "texsamp", "img", "tbuf", "itbuf", "as" };
	const Id *pointer, *type = NULL, *image = NULL;
	typename decltype(info->bindings)::value_type binding{};
	uint32_t type_id;
	const uint32_t *name = variable->name_instruction;
	char text[64];
	int depth;

	if (variable->operands[0] >= ids.size())
		return;
	pointer = &ids[variable->operands[0]];
	if (pointer->op != OpTypePointer || pointer->count < 2)
		return;

	// An array of textures is declared like one texture
	type_id = pointer->operands[1];
	for (depth = 0; depth < 8; depth++) {
		if (type_id >= ids.size())
			return;
		type = &ids[type_id];
		if ((type->op != OpTypeArray && type->op != OpTypeRuntimeArray) || type->count < 1)
			break;
		type_id = type->operands[0];
	}
	if (!type)
		return;
	if constexpr (fingerprint)
		info->incomplete_bindings |= depth != 0;

	switch (type->op) {
		case OpTypeStruct:
			if (storage == StoragePushConstant) {
				if constexpr (!fingerprint) {
					_snprintf_s(text, _TRUNCATE, "pc:%u ", type_bytes(ids, type_id, {}, 0));
					info->resources += text;
				}
				return;
			}
			binding.kind = (storage == StorageStorageBuffer || type->buffer_block) ? SPIRV_SSBO : SPIRV_UBO;
			if constexpr (fingerprint) {
				if (binding.kind == SPIRV_UBO) {
					binding.bytes = type_bytes(ids, type_id, {}, 0, &binding.uniforms);
					if (!binding.bytes)
						info->incomplete_bindings = true;
				}
			} else
				binding.bytes = type_bytes(ids, type_id, {}, 0);
			if (binding.kind == SPIRV_SSBO) {
				binding.read_only = type->non_writable || variable->non_writable;
				const uint32_t last = type->count ? type->operands[type->count - 1] : NONE;
				if (last >= ids.size() || (ids[last].op != OpTypeRuntimeArray && ids[last].op != OpTypeArray)) {
					if constexpr (fingerprint)
						info->incomplete_bindings = true;
					break;
				}
				const auto &array = ids[last];
				binding.stride = array.array_stride;
				if constexpr (fingerprint) {
					if (type->count != 1 || type->offsets.empty() || type->offsets[0] == NONE ||
							!binding.stride || !array.count || array.operands[0] >= ids.size()) {
						info->incomplete_bindings = true;
						break;
					}
					binding.array_offset = type->offsets[0];
					binding.element_type = buffer_element(ids, &ids[array.operands[0]], binding.element_bits, binding.element_components);
					if (binding.element_type == SpirvVarying::Unknown) {
						auto bytes = type_bytes(ids, array.operands[0], {}, 0, &binding.uniforms);
						if (!bytes || bytes > binding.stride)
							info->incomplete_bindings = true;
					}
					if (array.op == OpTypeArray) {
						const auto length = array.count >= 2 ? array.operands[1] : NONE;
						if (length >= ids.size() || ids[length].op != OpConstant || ids[length].count != 3 || !ids[length].value)
							info->incomplete_bindings = true;
						else
							binding.array_count = ids[length].value;
					}
				}
			}
			// Compilers name the block and leave its instance without
			if (!name)
				name = type->name_instruction;
			break;
		case OpTypeSampledImage:
			binding.kind = SPIRV_TEXTURE_SAMPLER;
			if (type->count >= 1 && type->operands[0] < ids.size() && ids[type->operands[0]].op == OpTypeImage) {
				image = &ids[type->operands[0]];
				if (image->count >= 2 && image->operands[1] == DIM_BUFFER)
					binding.kind = SPIRV_TEXEL_BUFFER;
			}
			break;
		case OpTypeImage:
			if (type->count < 6)
				return;
			image = type;
			if (type->operands[1] == DIM_BUFFER)
				binding.kind = type->operands[5] == 2 ? SPIRV_STORAGE_TEXEL_BUFFER : SPIRV_TEXEL_BUFFER;
			else
				binding.kind = type->operands[5] == 2 ? SPIRV_STORAGE_IMAGE : SPIRV_TEXTURE;
			break;
		case OpTypeSampler:
			binding.kind = SPIRV_SAMPLER;
			if (!depth)
				binding.sampler_variable = variable->operands[1];
			break;
		case OpTypeAccelerationStructureKHR:
			binding.kind = SPIRV_ACCELERATION_STRUCTURE;
			break;
		default:
			return;
	}
	// Sampled type, Dim, Depth, Arrayed, ...
	if (image && image->count >= 4) {
		binding.dim = image->operands[1];
		binding.arrayed = !!image->operands[3];
		if constexpr (fingerprint) {
			if (image->operands[0] < ids.size())
				binding.sampled_type = scalar_type(ids[image->operands[0]]);
			binding.depth = image->operands[2] == 1 || variable->depth_image;
			binding.multisampled = image->count >= 5 && image->operands[4];
			binding.image_format = image->count >= 7 ? image->operands[6] : 0;
		}
	}

	if (variable->set == NONE || variable->binding == NONE)
		return;

	binding.set = variable->set;
	binding.binding = variable->binding;
	variable->described = (uint32_t)info->bindings.size();
	if constexpr (fingerprint)
		binding.comparison = variable->comparison_sampler;
	else {
		_snprintf_s(text, _TRUNCATE, "s%ub%u:%s", variable->set, variable->binding, kinds[binding.kind]);
		info->resources += text;
		if (type->op == OpTypeStruct) {
			_snprintf_s(text, _TRUNCATE, ":%u", binding.bytes);
			info->resources += text;
		}
		if (name) {
			info->named++;
			info->resources += ':';
			append_literal(info->resources, name, 2);
		} else
			info->unnamed++;
		info->resources += " ";
	}
	if constexpr (fingerprint)
		binding.texture_reads = variable->texture_reads;
	info->bindings.push_back(std::move(binding));
}

// Base, then the indexes: how far into its ubo an access chain reaches
static void note_access(auto &ids, const uint32_t *chain, uint32_t count, auto *info,
	uint32_t pointer, std::vector<SpirvBufferAccess> *accesses)
{
	const Id *variable, *type, *index;
	Id::MatrixLayout matrix{};
	uint32_t type_id, offset = 0, component = 0, end, i;
	uint32_t array_remaining = 0;
	bool scalar_in_vec4 = false;
	SpirvBinding *binding;

	if (!count || chain[0] >= ids.size())
		return;
	variable = &ids[chain[0]];
	if (variable->op != OpVariable || variable->described == NONE)
		return;
	binding = &info->bindings[variable->described];
	if (binding->kind != SPIRV_UBO || variable->operands[0] >= ids.size())
		return;
	type = &ids[variable->operands[0]];
	if (type->op != OpTypePointer || type->count < 2)
		return;
	type_id = type->operands[1];

	for (i = 1; i < count; i++) {
		if (type_id >= ids.size() || chain[i] >= ids.size())
			return;
		type = &ids[type_id];
		index = &ids[chain[i]];

		if (type->op == OpTypeStruct) {
			if (index->op != OpConstant || index->value >= type->count
			    || index->value >= type->offsets.size() || type->offsets[index->value] == NONE)
				return;
			offset += type->offsets[index->value];
			matrix = index->value < type->matrices.size() ? type->matrices[index->value] : Id::MatrixLayout{};
			type_id = type->operands[index->value];
		} else if (type->op == OpTypeArray && type->count >= 1) {
			// The whole array counts where the index is not known
			if (index->op != OpConstant) {
				binding->dynamic = true;
				if (accesses && type->array_stride == 16 && offset % 16 == 0 && offset < binding->bytes &&
				    type->operands[0] < ids.size() && ids[type->operands[0]].op == OpTypeVector &&
				    ids[type->operands[0]].count == 2 && ids[type->operands[0]].operands[1] == 4) {
					SpirvBufferAccess access{pointer, variable->described, offset};
					access.index_id = chain[i];
					if (i + 2 == count && chain[i + 1] < ids.size() && ids[chain[i + 1]].op == OpConstant &&
					    ids[chain[i + 1]].value < 4) {
						access.offset += ids[chain[i + 1]].value * 4;
						access.scalar_in_vec4 = true;
					}
					if (i + 1 == count || access.scalar_in_vec4)
						accesses->push_back(access);
				}
				break;
			}
			if (accesses && i + 1 == count && type->array_stride == 16 && type->count >= 2 && type->operands[1] < ids.size()) {
				const auto &length = ids[type->operands[1]];
				if (length.op == OpConstant && index->value < length.value)
					array_remaining = length.value - index->value;
			}
			offset += index->value * (type->array_stride ? type->array_stride
				: type_bytes(ids, type->operands[0], matrix, 0));
			type_id = type->operands[0];
		} else {
			// Declaration sizes count the whole vector even for a scalar load.
			if (type->op == OpTypeVector && type->count >= 2 && i + 1 == count && index->op == OpConstant &&
			    index->value < type->operands[1] && type_bytes(ids, type->operands[0], {}, 0) == sizeof(float)) {
				component = index->value;
				scalar_in_vec4 = type->operands[1] == 4;
				++i;
			}
			break;
		}
	}

	end = offset + type_bytes(ids, type_id, matrix, 0);
	if (end > binding->used)
		binding->used = end;
	if constexpr (std::is_same_v<decltype(info), SpirvEntryInfo *>) {
		if (i == count && pointer < ids.size() && end >= offset && end <= binding->bytes)
			ids[pointer].uniform_offset = offset + component * 4;
		return;
	}
	if (accesses && i + 1 == count && type_id < ids.size() && ids[type_id].op == OpTypeMatrix &&
	    !matrix.row_major && matrix.stride == 16 && ids[type_id].count == 2 &&
	    index->op == OpConstant && index->value < ids[type_id].operands[1]) {
		offset += index->value * matrix.stride;
		type_id = ids[type_id].operands[0];
		++i;
	}
	if (!accesses || i != count || offset % 16 || end > binding->bytes || type_id >= ids.size())
		return;
	SpirvBufferAccess access{pointer, variable->described, offset + component * 4};
	access.scalar_in_vec4 = scalar_in_vec4;
	access.array_remaining = array_remaining;
	const auto &value = ids[type_id];
	if (value.op == OpTypeMatrix && matrix.stride == 16 && value.count == 2 && value.operands[1] == 4 && value.operands[0] < ids.size()) {
		const auto &column = ids[value.operands[0]];
		if (column.op == OpTypeVector && column.count == 2 && column.operands[1] == 4 &&
		    type_bytes(ids, column.operands[0], {}, 0) == 4) {
			access.matrix_type = type_id;
			access.row_major = matrix.row_major;
		}
	}
	accesses->push_back(access);
}

template<class T, class Varying>
static void describe_varying(const std::vector<T> &ids, const T *variable, std::vector<Varying> *list, const Id *element = nullptr)
{
	Varying varying{};
	varying.location = variable->location;
	varying.flat = variable->flat;
	varying.components = 4;
	const Id *type = element;
	if (!type) {
		if (variable->operands[0] >= ids.size())
			return;
		const auto &pointer = ids[variable->operands[0]];
		if (pointer.op != OpTypePointer || pointer.count < 2 || pointer.operands[1] >= ids.size())
			return;
		type = &ids[pointer.operands[1]];
	}
	if constexpr (std::is_same_v<T, EntryId>) {
		varying.component = variable->component;
		varying.index = variable->index;
		varying.builtin = variable->builtin;
		varying.no_perspective = variable->no_perspective;
		varying.centroid = variable->centroid;
		varying.sample = variable->sample;
	}
	if (type->op == OpTypeVector && type->count >= 2 && type->operands[0] < ids.size()) {
		varying.components = type->operands[1];
		type = &ids[type->operands[0]];
	} else if (type->op == OpTypeInt || type->op == OpTypeFloat || type->op == OpTypeBool)
		varying.components = 1;
	if constexpr (std::is_same_v<T, EntryId>)
		varying.scalar = scalar_type(*type);
	if (varying.components < 1 || varying.components > 4)
		varying.components = 4;
	list->push_back(varying);
}

static bool stage_varyings(const std::vector<EntryId> &ids, const EntryId &variable,
	const std::unordered_map<uint32_t, std::vector<uint32_t>> &members, std::vector<SpirvEntryVarying> &fields)
{
	if (variable.operands[0] >= ids.size())
		return false;
	const auto &pointer = ids[variable.operands[0]];
	if (pointer.op != OpTypePointer || pointer.count != 2 || pointer.operands[1] >= ids.size())
		return false;
	auto unwrap = [&](uint32_t &type, uint32_t &count) {
		if (type >= ids.size())
			return false;
		const auto &array = ids[type];
		if (array.op != OpTypeArray)
			return true;
		if (array.count != 2 || array.operands[0] >= ids.size() || array.operands[1] >= ids.size())
			return false;
		const auto &length = ids[array.operands[1]];
		if (length.op != OpConstant || length.count != 3 || !length.value)
			return false;
		count = length.value;
		type = array.operands[0];
		return true;
	};
	uint32_t type = pointer.operands[1], count = 0;
	if (!unwrap(type, count))
		return false;
	auto block = members.find(type);
	if (block == members.end()) {
		describe_varying(ids, &variable, &fields, &ids[type]);
		fields.back().array_count = count;
		fields.back().patch = variable.patch;
		return true;
	}
	// gl_PerVertex can itself be an array and contain clip/cull distance arrays.
	if (ids[type].op != OpTypeStruct || ids[type].count != block->second.size())
		return false;
	for (size_t i = 0; i < block->second.size(); ++i) {
		uint32_t member = ids[type].operands[i], elements = 0;
		if (block->second[i] == NONE || !unwrap(member, elements))
			return false;
		describe_varying(ids, &variable, &fields, &ids[member]);
		auto &field = fields.back();
		field.builtin = block->second[i];
		field.array_count = count;
		field.member_count = elements;
	}
	return true;
}

static void resolve_samples(const std::vector<Id> &ids, const std::vector<uint32_t> &origins,
		const std::vector<uint32_t> &sampled, const uint32_t (&output_values)[8], SpirvInfo *info)
{
	for (uint32_t variable : sampled) {
		if (ids[variable].described != NONE)
			info->sampled.push_back(ids[variable].described);
	}

	for (auto &sample : info->samples) {
		auto &variable = sample.binding;
		if (variable == NONE || ids[variable].described == NONE) {
			info->samples.clear();
			break;
		}
		variable = ids[variable].described;
		if (sample.sampler < origins.size() && origins[sample.sampler] < ids.size())
			sample.sampler_binding = ids[origins[sample.sampler]].described;
		for (const auto &output : info->out)
			if (output.components == 4 && output.location < ARRAYSIZE(output_values) && output_values[output.location] == sample.result)
				sample.direct_outputs |= static_cast<uint8_t>(1u << output.location);
	}
	std::erase_if(info->samples, [&](const auto &sample) {
		const auto &image = info->bindings[sample.binding];
		return image.dim != 1 || image.arrayed;
	});
}

static void image_operands(const std::vector<EntryId> &ids, const uint32_t *ins,
		const SpirvEntryBinding &binding, uint32_t read_index, ShaderFingerprint::TextureAccess &access)
{
	using Access = ShaderFingerprint::TextureAccess;
	const unsigned count = ins[0] >> 16, op = ins[0] & 0xffff;
	auto scalar = [&](uint32_t id) -> std::optional<uint32_t> {
		if (id < ids.size()) {
			if (ids[id].op == OpConstant && ids[id].count == 3)
				return ids[id].value;
			if (ids[id].op == OpConstantNull)
				return 0;
		}
		return {};
	};
	const bool dref = op == OpImageSampleDrefImplicitLod || op == OpImageSampleDrefExplicitLod ||
		op == OpImageSampleProjDrefImplicitLod || op == OpImageSampleProjDrefExplicitLod || op == OpImageDrefGather;
	if (op == OpImageGather)
		access.record(Access::Gather, count > 5 ? scalar(ins[5]) : std::nullopt);
	else if (op == OpImageDrefGather)
		access.record(Access::Gather, 0);
	if (binding.arrayed && count >= 5 && ins[4] < ids.size()) {
		const auto &coord = ids[ins[4]];
		access.record(Access::Slice, (coord.op == OpCompositeConstruct || coord.op == OpConstantComposite) &&
			coord.count >= 3 ? scalar(coord.operands[coord.count - 1]) : std::nullopt);
	}
	unsigned pos = 5 + (dref || op == OpImageGather);
	if (pos >= count)
		return;
	const auto mask = ins[pos++];
	pos += mask & 1;
	if (mask & 2) {
		if (op != OpImageFetch)
			access.record(Access::Lod, pos < count ? scalar(ins[pos]) : std::nullopt);
		++pos;
	}
	if (mask & 4)
		pos += 2;
	if (!(mask & 8)) {
		if (mask & (16 | 32))
			access.record(Access::Offset, {});
		return;
	}
	if (pos >= count || ins[pos] >= ids.size())
		return access.record(Access::Offset, {});
	const auto &offset = ids[ins[pos]];
	std::array<uint32_t, 3> values{};
	if (auto value = scalar(ins[pos]))
		values[0] = *value;
	else if (offset.op == OpConstantComposite && offset.count >= 3 && offset.count <= 5) {
		for (unsigned i = 2; i < offset.count; ++i) {
			auto component = scalar(offset.operands[i]);
			if (!component)
				return access.record(Access::Offset, {});
			values[i - 2] = *component;
		}
	} else
		return access.record(Access::Offset, {});
	access.offset(read_index, values);
}

template<class Info>
static void reflect(const uint32_t *code, size_t words, Info *info, std::vector<SpirvBufferAccess> *accesses,
		const SpirvEntry *entry)
{
	static const uint32_t stages[] = {
		VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT,
		VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, VK_SHADER_STAGE_GEOMETRY_BIT,
		VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_COMPUTE_BIT,
	};
	constexpr bool fingerprint = std::is_same_v<Info, SpirvEntryInfo>;
	using Variable = std::conditional_t<fingerprint, EntryId, Id>;
	std::vector<Variable> ids;
	std::conditional_t<fingerprint, std::unordered_map<uint32_t, std::vector<uint32_t>>, std::nullptr_t> builtin_members{};
	std::vector<uint32_t> variables;
	std::vector<const uint32_t*> chains;
	std::vector<const uint32_t*> loads;
	std::vector<const uint32_t*> images;
	// The variable an id was loaded from or made of
	std::vector<uint32_t> origins;
	std::vector<uint32_t> sampled;
	uint32_t output_values[8]{};
	uint32_t sequence = 0;
	size_t pos;
	char text[32];

	*info = {};

	if (words < 5 || code[0] != SPIRV_MAGIC || code[3] > (1u << 22))
		return;
	if constexpr (!fingerprint) {
		info->version = code[1];
		info->generator = code[2];
	}
	ids.resize(code[3]);
	origins.resize(code[3], NONE);

	bool skip_function = false;
	for (pos = 5; pos < words;) {
		const uint32_t *ins = &code[pos];
		uint32_t count = ins[0] >> 16, op = ins[0] & 0xffff;
		uint32_t result = NONE, first = 0;

		if (!count || pos + count > words)
			return;
		pos += count;
		if constexpr (fingerprint) {
			if (op == 54 && count >= 3) // OpFunction
				skip_function = !entry->functions.contains(ins[2]);
			else if (op == 56) // OpFunctionEnd
				skip_function = false;
			if (skip_function)
				continue;
		}

		// Keep gaps for control flow and image operations that reflection
		// may discard. Only adjacent lookups can form a projected pair.
		if (!fingerprint && (op == OpLabel || op == OpFunctionCall || (op >= OpImageSampleImplicitLod && op <= OpImageDrefGather)))
			++sequence;
		switch (op) {
			case OpEntryPoint:
				if constexpr (!fingerprint) {
					++info->entry_count;
					if (count >= 4 && !info->stage && ins[1] < ARRAYSIZE(stages)) {
						info->stage = stages[ins[1]];
						append_literal(info->entry, ins, 3);
					}
				}
				break;
			case OpName:
				if (!fingerprint && count >= 3 && ins[1] < ids.size())
					ids[ins[1]].name_instruction = (ins[2] & 0xff) ? ins : nullptr;
				break;
			case OpDecorate:
				if (count < 3 || ins[1] >= ids.size())
					break;
				if (ins[2] == DecorationBufferBlock)
					ids[ins[1]].buffer_block = true;
				if (ins[2] == DecorationNonWritable)
					ids[ins[1]].non_writable = true;
				if (ins[2] == DecorationFlat)
					ids[ins[1]].flat = true;
				if constexpr (fingerprint) {
					if (ins[2] == DecorationPatch)
						ids[ins[1]].patch = true;
					if (ins[2] == DecorationNoPerspective)
						ids[ins[1]].no_perspective = true;
					if (ins[2] == DecorationCentroid)
						ids[ins[1]].centroid = true;
					if (ins[2] == DecorationSample)
						ids[ins[1]].sample = true;
				}
				if (count < 4)
					break;
				if (ins[2] == DecorationDescriptorSet)
					ids[ins[1]].set = ins[3];
				else if (ins[2] == DecorationBinding)
					ids[ins[1]].binding = ins[3];
				else if (ins[2] == DecorationLocation)
					ids[ins[1]].location = ins[3];
				else if (ins[2] == DecorationArrayStride)
					ids[ins[1]].array_stride = ins[3];
				else if constexpr (fingerprint) {
					if (ins[2] == DecorationComponent)
						ids[ins[1]].component = ins[3];
					else if (ins[2] == DecorationIndex)
						ids[ins[1]].index = ins[3];
					else if (ins[2] == DecorationBuiltIn)
						ids[ins[1]].builtin = ins[3];
				}
				break;
			case OpMemberDecorate:
				if (count >= 4 && ins[1] < ids.size() && ins[3] == DecorationNonWritable)
					ids[ins[1]].non_writable = true;
				if (count < 4 || ins[1] >= ids.size() || ins[2] >= 4096)
					break;
				if constexpr (fingerprint) {
					if (ins[3] == DecorationBuiltIn && count >= 5) {
						auto &members = builtin_members[ins[1]];
						if (members.size() <= ins[2])
							members.resize(ins[2] + 1, NONE);
						members[ins[2]] = ins[4];
					}
				}
				if (ins[3] == DecorationOffset && count >= 5) {
					if (ids[ins[1]].offsets.size() <= ins[2])
						ids[ins[1]].offsets.resize(ins[2] + 1, NONE);
					ids[ins[1]].offsets[ins[2]] = ins[4];
				} else if (ins[3] == DecorationRowMajor || (ins[3] == DecorationMatrixStride && count >= 5)) {
					auto &matrices = ids[ins[1]].matrices;
					if (matrices.size() <= ins[2])
						matrices.resize(ins[2] + 1);
					if (ins[3] == DecorationRowMajor)
						matrices[ins[2]].row_major = true;
					else
						matrices[ins[2]].stride = ins[4];
				}
				break;
			case OpTypeBool:
			case OpTypeInt:
			case OpTypeFloat:
			case OpTypeVector:
			case OpTypeMatrix:
			case OpTypeImage:
			case OpTypeSampler:
			case OpTypeSampledImage:
			case OpTypeArray:
			case OpTypeRuntimeArray:
			case OpTypeStruct:
			case OpTypePointer:
			case OpTypeAccelerationStructureKHR:
				// Result id, then the operands
				result = count >= 2 ? ins[1] : NONE;
				first = 2;
				break;
			case OpAccessChain:
			case OpInBoundsAccessChain:
				// Type, result id, base, indexes
				if (count >= 4)
					chains.push_back(ins);
				// Fall through
			case OpLoad:
			case OpSampledImage:
			case OpImage:
				if constexpr (fingerprint) {
					if (op == OpLoad && count >= 4 && ins[3] < ids.size() && ins[1] < ids.size())
						loads.push_back(ins);
				}
				// Type, result id, what it is of
				if (count >= 4 && ins[2] < ids.size() && ins[3] < ids.size())
					origins[ins[2]] = ids[ins[3]].op == OpVariable ? ins[3] : origins[ins[3]];
				if (op == OpSampledImage && count >= 5 && ins[2] < ids.size()) {
					result = ins[2];
					first = 3;
				}
				break;
			case OpStore:
				if (!fingerprint && count >= 3 && ins[1] < ids.size()) {
					const auto pointer = ins[1];
					const auto variable = ids[pointer].op == OpVariable ? pointer : origins[pointer];
					if (variable < ids.size() && ids[variable].location < ARRAYSIZE(output_values) &&
					    ids[variable].count >= 3 && ids[variable].operands[2] == StorageOutput) {
						auto &value = output_values[ids[variable].location];
						value = value || pointer != variable ? NONE : ins[2];
					}
				}
				break;
			case OpKill:
			case OpTerminateInvocation:
			case OpDemoteToHelperInvocation:
				++info->discard_count;
				break;
			case OpImageSampleDrefImplicitLod:
			case OpImageSampleDrefExplicitLod:
			case OpImageSampleProjDrefImplicitLod:
			case OpImageSampleProjDrefExplicitLod:
			case OpImageDrefGather:
			case OpImageSparseSampleDrefImplicitLod:
			case OpImageSparseSampleDrefExplicitLod:
			case OpImageSparseSampleProjDrefImplicitLod:
			case OpImageSparseSampleProjDrefExplicitLod:
			case OpImageSparseDrefGather:
				if constexpr (fingerprint) {
					// DXC can declare Depth as unknown even for comparison sampling.
					if (count < 4 || ins[3] >= ids.size())
						return;
					const auto &image = ids[ins[3]];
					const auto sampler = image.op == OpSampledImage ? image.operands[1] : ins[3];
					if (origins[ins[3]] == NONE || sampler >= origins.size() || origins[sampler] == NONE)
						info->incomplete_bindings = true;
					else {
						ids[origins[ins[3]]].depth_image = true;
						ids[origins[sampler]].comparison_sampler = true;
					}
				}
				[[fallthrough]];
			default:
				if constexpr (fingerprint) {
					if (op >= OpImageSampleImplicitLod && op <= OpImageDrefGather) {
						if (count >= 5 && ins[3] < origins.size() && origins[ins[3]] < ids.size()) {
							ids[origins[ins[3]]].texture_reads += op == OpImageFetch ? 65536 : 1;
							images.push_back(ins);
						} else
							info->textures.reads_complete = false;
					}
				} else {
					// Type, result id, the image, the coordinate
					if (op < OpImageSampleImplicitLod || op > OpImageDrefGather || count < 4 || ins[3] >= ids.size())
						break;
					first = ids[ins[3]].op == OpVariable ? ins[3] : origins[ins[3]];
					if (op == OpImageSampleImplicitLod || op == OpImageSampleExplicitLod) {
						const auto &image = ids[ins[3]];
						const uint32_t sampler = image.op == OpSampledImage ? image.operands[1] : 0;
						info->samples.push_back({first, info->discard_count, ins[2], sampler, sequence,
							op == OpImageSampleImplicitLod && count >= 7 && (ins[5] & 1u)});
					}
					if (first != NONE && std::find(sampled.begin(), sampled.end(), first) == sampled.end())
						sampled.push_back(first);
					first = 0;
				}
				break;
			case OpConstantComposite:
			case OpConstantNull:
			case OpCompositeConstruct:
				if (!fingerprint || count < 3)
					break;
				[[fallthrough]];
			case OpConstant:
			case OpVariable:
				// Type, result id, then the operands. The type is kept
				// as the first of them.
				result = count >= 3 ? ins[2] : NONE;
				first = 1;
				break;
		}

		if (result == NONE || result >= ids.size())
			continue;

		ids[result].op = op;
		ids[result].operands = &ins[first];
		ids[result].count = count - first;
		if (op == OpVariable) {
			ids[result].operands = &ins[1];
			variables.push_back(result);
		} else if (op == OpConstant) {
			ids[result].value = count >= 4 ? ins[3] : 0;
		}
	}

	if constexpr (fingerprint) {
		const uint32_t *dimensions = entry->local_size_ids;
		if (entry->workgroup_size) {
			// WorkgroupSize overrides both LocalSize and LocalSizeId.
			if (entry->workgroup_size >= ids.size())
				return;
			const auto &size = ids[entry->workgroup_size];
			if (size.op != OpConstantComposite || size.count != 5 || size.operands[0] >= ids.size())
				return;
			const auto &type = ids[size.operands[0]];
			if (type.op != OpTypeVector || type.count != 2 || type.operands[1] != 3)
				return;
			dimensions = size.operands + 2;
		}
		if (entry->workgroup_size || dimensions[0]) {
			for (size_t i = 0; i < std::size(info->local_size); ++i) {
				const auto id = dimensions[i];
				if (id >= ids.size() || ids[id].op != OpConstant || ids[id].count != 3 || !ids[id].value)
					return;
				const auto type = ids[id].operands[0];
				if (type >= ids.size() || ids[type].op != OpTypeInt || ids[type].count != 2 || ids[type].operands[0] != 32)
					return;
				info->local_size[i] = ids[id].value;
			}
		}
	}

	for (uint32_t variable : variables) {
		auto *id = &ids[variable];
		// Type, result id, storage class
		uint32_t storage = id->count >= 3 ? id->operands[2] : NONE;
		if (fingerprint && (code[1] >= 0x10400 || storage == StorageInput || storage == StorageOutput) &&
				!entry->variables.contains(variable))
			continue;

		if constexpr (fingerprint) {
			if (entry->stage_interface && (storage == StorageInput || storage == StorageOutput)) {
				auto &fields = storage == StorageInput ? info->in : info->out;
				if (!stage_varyings(ids, *id, builtin_members, fields))
					return;
				continue;
			}
		}
		switch (storage) {
			case StorageInput:
				if constexpr (!fingerprint) {
					if (id->location != NONE) {
						_snprintf_s(text, _TRUNCATE, "%u:", id->location);
						info->inputs += text;
						if (id->name_instruction)
							append_literal(info->inputs, id->name_instruction, 2);
						info->inputs += " ";
					}
				}
				if (fingerprint || id->location != NONE)
					describe_varying(ids, id, &info->in);
				break;
			case StorageOutput:
				if (id->location != NONE)
					describe_varying(ids, id, &info->out);
				else if constexpr (fingerprint) {
					if (id->operands[0] >= ids.size())
						return;
					const auto &pointer = ids[id->operands[0]];
					if (pointer.op != OpTypePointer || pointer.count < 2 || pointer.operands[1] >= ids.size())
						return;
					const auto type = pointer.operands[1];
					// GLSL groups built-ins in gl_PerVertex. DXC emits individual variables.
					if (auto it = builtin_members.find(type); it != builtin_members.end()) {
						const auto &block = ids[type];
						if (block.op != OpTypeStruct || block.count != it->second.size())
							return;
						for (uint32_t i = 0; i < block.count; ++i)
							info->builtin_outputs.push_back({it->second[i], type_bytes(ids, block.operands[i], {}, 0)});
					} else
						info->builtin_outputs.push_back({id->builtin, type_bytes(ids, type, {}, 0)});
				}
				break;
			case StorageUniformConstant:
			case StorageUniform:
			case StorageStorageBuffer:
			case StoragePushConstant: {
				describe_resource(ids, id, storage, info);
				if constexpr (fingerprint)
					info->incomplete_bindings |= id->described == NONE;
				break;
			}
		}
	}

	for (const uint32_t *chain : chains)
		note_access(ids, &chain[3], (chain[0] >> 16) - 3, info, chain[2], accesses);
	if constexpr (fingerprint) {
		for (uint32_t i = 0; i < images.size(); ++i) {
			const auto *image = images[i];
			const auto index = ids[origins[image[3]]].described;
			if (index < info->bindings.size())
				image_operands(ids, image, info->bindings[index], i, info->textures);
			else
				info->textures.reads_complete = false;
		}
		for (auto *load : loads) {
			auto offset = ids[load[3]].uniform_offset;
			if (offset != NONE)
				info->uniform_reads.push_back({offset, type_bytes(ids, load[1], {}, 0)});
		}
	} else
		resolve_samples(ids, origins, sampled, output_values, info);
	info->valid = true;
}

void SpirvReflect(const uint32_t *code, size_t words, SpirvInfo *info, std::vector<SpirvBufferAccess> *accesses)
{
	reflect(code, words, info, accesses, nullptr);
}

void SpirvReflectEntry(const uint32_t *code, size_t words, const SpirvEntry &entry, SpirvEntryInfo *info)
{
	reflect(code, words, info, nullptr, &entry);
}
