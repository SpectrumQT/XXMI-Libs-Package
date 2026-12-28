#include "SpirvPatch.h"
#include "../../ShaderFingerprint/Features.h"
#include "../ShaderPatch.h"
#include "../ShaderControlFlow.h"
#include "../DxbcAssembly.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <expected>
#include <fstream>
#include <format>
#include <set>
#include <span>
#include <utility>
#include <unordered_map>

#include "Spirv.h"
#include "SpirvConvert.h"
#include "SpirvPatchCache.h"
#include "SpirvTools.h"
#include "VkDrawPath.h"
#include "../globals.h"

namespace {

enum : uint32_t {
	OP_NAME = 5,
	OP_EXT_INST_IMPORT = 11,
	OP_EXT_INST = 12,
	OP_MEMORY_MODEL = 14,
	OP_ENTRY_POINT = 15,
	OP_CAPABILITY = 17,
	OP_TYPE_VOID = 19,
	OP_TYPE_BOOL = 20,
	OP_TYPE_INT = 21,
	OP_TYPE_FLOAT = 22,
	OP_TYPE_VECTOR = 23,
	OP_TYPE_IMAGE = 25,
	OP_TYPE_SAMPLER = 26,
	OP_TYPE_SAMPLED_IMAGE = 27,
	OP_TYPE_POINTER = 32,
	OP_CONSTANT = 43,
	OP_CONSTANT_COMPOSITE = 44,
	OP_FUNCTION = 54,
	OP_FUNCTION_END = 56,
	OP_FUNCTION_PARAMETER = 55,
	OP_VARIABLE = 59,
	OP_LOAD = 61,
	OP_STORE = 62,
	OP_ACCESS_CHAIN = 65,
	OP_DECORATE = 71,
	OP_VECTOR_SHUFFLE = 79,
	OP_COMPOSITE_CONSTRUCT = 80,
	OP_COMPOSITE_EXTRACT = 81,
	OP_COMPOSITE_INSERT = 82,
	OP_CONVERT_F_TO_U = 109,
	OP_BITCAST = 124,
	OP_IADD = 128,
	OP_FADD = 129,
	OP_FSUB = 131,
	OP_FMUL = 133,
	OP_FDIV = 136,
	OP_VECTOR_TIMES_SCALAR = 142,
	OP_DOT = 148,
	OP_LOGICAL_AND = 167,
	OP_SELECT = 169,
	OP_FORD_LESS_THAN = 184,
	OP_FORD_GREATER_THAN_EQUAL = 190,
	OP_SHIFT_LEFT_LOGICAL = 196,
	OP_BITWISE_OR = 197,
	OP_BITWISE_AND = 199,
	OP_PHI = 245,
	OP_SELECTION_MERGE = 247,
	OP_BRANCH = 249,
	OP_BRANCH_CONDITIONAL = 250,
	OP_SWITCH = 251,
	OP_KILL = 252,
	OP_RETURN = 253,
	OP_SAMPLED_IMAGE = 86,
	OP_IMAGE_SAMPLE_IMPLICIT_LOD = 87,
	OP_IMAGE_SAMPLE_EXPLICIT_LOD = 88,
	OP_LINE = 8,
	OP_NO_LINE = 317,
	OP_LABEL = 248,
};

enum : uint32_t {
	GLSL_FABS = 4,
	GLSL_SQRT = 31,
	GLSL_INVERSE_SQRT = 32,
	GLSL_FMIN = 37,
	GLSL_FMAX = 40,
	GLSL_FCLAMP = 43,
	GLSL_FMA = 50,
	GLSL_LENGTH = 66,
	GLSL_NORMALIZE = 69,
	GLSL_NMIN = 79,
	GLSL_NMAX = 80,
};

enum : uint32_t {
	DECORATION_BUILT_IN = 11,
	DECORATION_LOCATION = 30,
	DECORATION_DESCRIPTOR_SET = 34,
};

enum : uint32_t {
	CAPABILITY_SAMPLED_BUFFER = 46,
	CAPABILITY_IMAGE_BUFFER = 47,
	CAPABILITY_IMAGE_QUERY = 50,
};

enum : uint32_t {
	EXECUTION_MODEL_VERTEX = 0,
	EXECUTION_MODEL_FRAGMENT = 4,
};

// What the DescriptorSet of a declared variable says until the patched code is
// given the number of the set: none a game would use
const uint32_t SET_PLACEHOLDER = 0x7a7a7a7a;

struct Instruction {
	size_t at;
	uint32_t opcode, words;
};

// Those of the module up to the end of the declarations, which is where an
// instruction that is no debug or annotation one and no type, constant or
// global variable comes
bool is_preamble(uint32_t opcode)
{
	switch (opcode) {
		case 2: case 3: case 4: case 5: case 6: case 7: // Source*, Name, MemberName, String
		case 10: case 11: case 14: case 15: case 16: case 17: // Extension, ExtInstImport, MemoryModel, EntryPoint, ExecutionMode, Capability
		case 330: case 331: // ModuleProcessed, ExecutionModeId
			return true;
	}
	return false;
}

bool is_annotation(uint32_t opcode)
{
	switch (opcode) {
		case 71: case 72: case 73: case 74: case 75: // Decorate, MemberDecorate, DecorationGroup, Group*Decorate
		case 332: case 5632: case 5633: // DecorateId, DecorateString, MemberDecorateString
			return true;
	}
	return false;
}

const char* storage_name(uint32_t storage)
{
	switch (storage) {
		case 0: return "UniformConstant";
		case 1: return "Input";
		case 2: return "Uniform";
		case 3: return "Output";
		case 4: return "Workgroup";
		case 6: return "Private";
		case 7: return "Function";
		case 9: return "PushConstant";
		case 12: return "StorageBuffer";
	}
	return NULL;
}

const char* built_in_name(uint32_t built_in)
{
	switch (built_in) {
		case 0: return "Position";
		case 1: return "PointSize";
		case 3: return "ClipDistance";
		case 4: return "CullDistance";
		case 7: return "PrimitiveId";
		case 9: return "Layer";
		case 10: return "ViewportIndex";
		case 15: return "FragCoord";
		case 16: return "PointCoord";
		case 17: return "FrontFacing";
		case 18: return "SampleId";
		case 19: return "SamplePosition";
		case 20: return "SampleMask";
		case 22: return "FragDepth";
		case 23: return "HelperInvocation";
		case 42: return "VertexIndex";
		case 43: return "InstanceIndex";
	}
	return NULL;
}

const char* image_dim_name(uint32_t dim)
{
	switch (dim) {
		case 0: return "1d";
		case 1: return "2d";
		case 2: return "3d";
		case 3: return "cube";
		case 5: return "buffer";
	}
	return NULL;
}

struct Module {
	std::span<const uint32_t> code;
	std::vector<Instruction> instructions;
	// The canonical names of ids, without the leading %
	std::unordered_map<uint32_t, std::string> names;
	std::set<std::string> taken;
	// The entry point a pipeline uses, by its name and execution model; the
	// first one if no name is given
	const char *entry_name;
	uint32_t execution_model;
	uint32_t entry;
	bool image_query, sampled_buffer, image_buffer, glsl;

	const uint32_t* operands(const Instruction &in) const { return code.data() + in.at + 1; }

	void name(uint32_t id, const std::string &wanted)
	{
		if (names.contains(id) || !taken.insert(wanted).second)
			return;
		names[id] = wanted;
	}

	const std::string* named(uint32_t id) const
	{
		auto i = names.find(id);
		return i == names.end() ? NULL : &i->second;
	}
};

std::expected<Module, const char*> parse(std::span<const uint32_t> code, const char *entry_name, uint32_t execution_model)
{
	if (code.size() < 5 || code[0] != 0x07230203)
		return std::unexpected("not SPIR-V");

	Module module{};
	module.code = code;
	module.entry_name = entry_name;
	module.execution_model = execution_model;
	for (size_t at = 5; at < code.size();) {
		uint32_t count = code[at] >> 16;
		if (!count || count > code.size() - at)
			return std::unexpected("an instruction runs past the end");
		module.instructions.push_back({ at, code[at] & 0xffff, count });
		at += count;
	}
	return module;
}

std::string literal_string(const uint32_t *words, size_t count)
{
	const char *chars = (const char*)words;

	return std::string(chars, strnlen(chars, count * 4));
}

// The names of the module's own ids the patterns may count on
void name_ids(Module *module)
{
	std::unordered_map<uint32_t, uint32_t> locations, built_ins;
	// The inputs and outputs of the entry point: another entry point of the
	// module may have its own at the same locations
	std::set<uint32_t> entry_interface;
	const std::string *base, *component;
	char text[64];

	module->entry = 0;
	module->image_query = module->sampled_buffer = module->image_buffer = module->glsl = false;
	for (const Instruction &in : module->instructions) {
		const uint32_t *op = module->operands(in);
		uint32_t n = in.words - 1;

		switch (in.opcode) {
			case OP_CAPABILITY:
				if (n >= 1 && op[0] == CAPABILITY_IMAGE_QUERY)
					module->image_query = true;
				if (n >= 1 && op[0] == CAPABILITY_SAMPLED_BUFFER)
					module->sampled_buffer = true;
				if (n >= 1 && op[0] == CAPABILITY_IMAGE_BUFFER)
					module->image_buffer = true;
				break;
			case OP_EXT_INST_IMPORT:
				if (n >= 2 && literal_string(op + 1, n - 1) == "GLSL.std.450") {
					module->name(op[0], "zz_glsl");
					module->glsl = true;
				}
				break;
			case OP_ENTRY_POINT:
				if (n >= 2 && !module->entry && (!module->entry_name
				    || (op[0] == module->execution_model && literal_string(op + 2, n - 2) == module->entry_name))) {
					module->entry = op[1];
					module->name(op[1], "zz_main");
					for (uint32_t i = 2 + (uint32_t)literal_string(op + 2, n - 2).size() / 4 + 1; i < n; i++)
						entry_interface.insert(op[i]);
				}
				break;
			case OP_DECORATE:
				if (n >= 3 && op[1] == DECORATION_LOCATION)
					locations[op[0]] = op[2];
				else if (n >= 3 && op[1] == DECORATION_BUILT_IN)
					built_ins[op[0]] = op[2];
				break;
			case OP_TYPE_VOID:
				module->name(op[0], "zz_void");
				break;
			case OP_TYPE_BOOL:
				module->name(op[0], "zz_bool");
				break;
			case OP_TYPE_INT:
				if (n >= 3) {
					_snprintf_s(text, _TRUNCATE, op[2] ? "zz_int%u" : "zz_uint%u", op[1]);
					if (op[1] == 32)
						text[strlen(text) - 2] = 0;
					module->name(op[0], text);
				}
				break;
			case OP_TYPE_FLOAT:
				if (n >= 2) {
					_snprintf_s(text, _TRUNCATE, "zz_float%u", op[1]);
					if (op[1] == 32)
						text[strlen(text) - 2] = 0;
					module->name(op[0], text);
				}
				break;
			case OP_TYPE_VECTOR:
				if (n >= 3 && (component = module->named(op[1])) && op[2] >= 2 && op[2] <= 4) {
					_snprintf_s(text, _TRUNCATE, "zz_v%u%s", op[2], component->c_str() + 3);
					module->name(op[0], text);
				}
				break;
			case OP_TYPE_IMAGE:
				// Sampled, not multisampled, of any format and either no
				// depth image or not saying
				if (n >= 8 && (component = module->named(op[1])) && image_dim_name(op[2])
				    && op[3] != 1 && !op[5] && op[6] == 1 && !op[7]) {
					_snprintf_s(text, _TRUNCATE, "zz_image%s%s_%s", image_dim_name(op[2]), op[4] ? "array" : "",
						component->c_str() + 3);
					module->name(op[0], text);
				}
				break;
			case OP_TYPE_SAMPLER:
				module->name(op[0], "zz_sampler");
				break;
			case OP_TYPE_SAMPLED_IMAGE:
				if (n >= 2 && (base = module->named(op[1])))
					module->name(op[0], "zz_sampled_" + base->substr(3));
				break;
			case OP_TYPE_POINTER:
				if (n >= 3 && storage_name(op[1]) && (base = module->named(op[2])))
					module->name(op[0], std::string("zz_ptr_") + storage_name(op[1]) + "_" + base->substr(3));
				break;
			case OP_VARIABLE:
				if (n >= 3 && (op[2] == 1 || op[2] == 3) && entry_interface.count(op[1])) {
					const char *way = op[2] == 1 ? "in" : "out";
					auto location = locations.find(op[1]);
					auto built_in = built_ins.find(op[1]);

					if (location != locations.end()) {
						_snprintf_s(text, _TRUNCATE, "zz_%s_loc%u", way, location->second);
						module->name(op[1], text);
					} else if (built_in != built_ins.end() && built_in_name(built_in->second)) {
						_snprintf_s(text, _TRUNCATE, "zz_%s_%s", way, built_in_name(built_in->second));
						module->name(op[1], text);
					}
				}
				break;
		}
	}
}

// %123 written as the name the id has, outside of string literals
std::string rename_ids(const std::string &line, const Module &module)
{
	std::string out;
	bool quoted = false;
	size_t i, end;

	out.reserve(line.size() + 16);
	for (i = 0; i < line.size(); i++) {
		char c = line[i];

		if (c == '"' && (i == 0 || line[i - 1] != '\\'))
			quoted = !quoted;
		if (quoted || c != '%' || i + 1 >= line.size() || !isdigit((unsigned char)line[i + 1])) {
			out += c;
			continue;
		}
		for (end = i + 1; end < line.size() && isdigit((unsigned char)line[end]); end++)
			;
		const std::string *name = module.named((uint32_t)strtoul(line.c_str() + i + 1, NULL, 10));
		if (name && (end == line.size() || !isalnum((unsigned char)line[end]) && line[end] != '_')) {
			out += '%';
			out += *name;
		} else {
			out.append(line, i, end - i);
		}
		i = end - 1;
	}
	return out;
}

struct SpirvOutputs {
	const Module &module;
	struct Choice {
		uint32_t condition, yes, no;
	};
	std::unordered_map<uint32_t, Choice> choices;
	std::unordered_map<uint32_t, const Instruction *> definitions;
	std::unordered_map<std::string_view, uint32_t> stores;
	std::vector<const uint32_t *> divisions;

	explicit SpirvOutputs(const Module &module);
	std::string octahedral_normal() const;
	std::optional<float> literal(uint32_t id) const {
		auto value = operands(id, OP_CONSTANT, 3);
		if (!value || !named(value[0], "zz_float") || !std::isfinite(std::bit_cast<float>(value[2])))
			return {};
		return std::bit_cast<float>(value[2]);
	}
	struct PackedNormal {
		unsigned target;
		uint32_t id;
	};
	std::optional<PackedNormal> packed_normal() const;
	ShaderCandidates<VectorNormalization, uint32_t> unit_vectors() const;
	bool visit_blocks(ShaderControlFlow<uint32_t> &flow, auto visit) const;
	void bind_vertex_rows(VertexSite &site, size_t insertion) const;
	bool available_at_store(uint32_t source, unsigned target) const;
	ShaderCandidates<ConstantBufferRow, SpirvNormalTransform> normal_transforms() const;
	std::optional<SpirvNormalTransform> view_transform(const std::string &header,
		std::span<const ShaderRegexGroup *const> providers, ShaderRegexScratch &scratch) const;
	std::vector<GuardSite> guard_sites(const std::vector<std::string> &lines) const;
	std::unordered_map<uint32_t, NormalDecode> normal_decodes() const;
	bool color_sample(unsigned target, SpirvProjectionInputs &inputs) const;
	std::optional<SampleIndex<const SpirvInfo::Sample *>> sample_index;
	SampleBlends<uint32_t> blends;
	unsigned textures = 0;
	void index_samples(const SpirvInfo &info);
	struct Buffer {
		unsigned slot, offset;
		bool scalar_in_vec4;
		uint32_t array_remaining;

		ConstantBufferRow row() const { return {slot, offset / 16}; }
	};
	std::unordered_map<uint32_t, Buffer> buffers;
	std::unordered_map<uint32_t, Buffer> indexed_buffers;
	void index_buffers(const SpirvInfo &info, std::span<const SpirvBufferAccess> accesses);
	std::optional<ConstantBufferComponent> component(uint32_t id) const;
	std::optional<ConstantBufferRow> row(uint32_t id) const;
	std::vector<VertexSite> vertex_sites(const std::vector<std::string> &lines) const;
	std::vector<SampleContext> contexts(const SpirvInfo &info, bool sequence);
	bool replace_samples(std::string &text, const SpirvInfo &info, const std::vector<std::string> &lines,
		std::span<const SampleReplacement> replacements);

	const Instruction *definition(uint32_t id) const {
		auto found = definitions.find(id);
		return found == definitions.end() ? nullptr : found->second;
	}
	const uint32_t *operands(uint32_t id, uint32_t opcode, uint32_t count) const {
		auto inst = definition(id);
		if (!inst || inst->opcode != opcode || inst->words != count + 1)
			return nullptr;
		return module.operands(*inst);
	}
	bool named(uint32_t id, std::string_view type) const {
		auto name = module.named(id);
		return name && *name == type;
	}
};

std::vector<GuardSite> SpirvOutputs::guard_sites(const std::vector<std::string> &lines) const
{
	auto shift = [&](uint32_t id) -> std::pair<uint32_t, std::optional<float>> {
		auto add = operands(id, OP_FADD, 4);
		bool subtract = !add;
		if (subtract)
			add = operands(id, OP_FSUB, 4);
		if (!add)
			return {};
		auto offset = literal(add[3]);
		if (subtract && offset)
			*offset = -*offset;
		return {add[2], offset};
	};
	GuardThresholds<uint32_t> tests;
	for (const auto &[id, inst] : definitions) {
		auto record = [&](uint32_t arg, std::optional<uint32_t> mask = {}) {
			auto compare = operands(arg, OP_FORD_GREATER_THAN_EQUAL, 4);
			if (!compare || !named(compare[0], "zz_bool"))
				return;
			auto [source, offset] = shift(compare[2]);
			auto reference = literal(compare[3]);
			if (offset && reference)
				tests.record(source, *offset, *reference, inst->at, mask);
		};
		auto op = module.operands(*inst);
		if (inst->opcode == OP_LOGICAL_AND && inst->words == 5) {
			record(op[2]);
			record(op[3]);
		} else if (inst->opcode == OP_SELECT && inst->words == 6 && named(op[0], "zz_float")) {
			auto value = literal(op[3]), other = literal(op[4]);
			if (value && *value != 0 && other && !std::bit_cast<uint32_t>(*other))
				record(op[2], std::bit_cast<uint32_t>(*value));
		}
	}
	std::vector<GuardSite> sites;
	const auto &instructions = module.instructions;
	auto kill_branch = [&](size_t i) -> const uint32_t * {
		// Only guard a direct, empty kill arm. The other edge must be the merge.
		if (i < 3 || i >= instructions.size() || instructions[i].opcode != OP_KILL ||
		    instructions[i - 3].opcode != OP_SELECTION_MERGE || instructions[i - 3].words != 3 ||
		    instructions[i - 2].opcode != OP_BRANCH_CONDITIONAL || instructions[i - 2].words < 4 ||
		    instructions[i - 1].opcode != OP_LABEL || instructions[i - 1].words != 2)
			return nullptr;
		auto branch = module.operands(instructions[i - 2]);
		return branch[1] == module.operands(instructions[i - 1])[0] &&
		       branch[2] == module.operands(instructions[i - 3])[0] ? branch : nullptr;
	};
	auto limit = [&](const uint32_t *op) -> std::optional<GuardSite::Kind> {
		if (!op || !named(op[0], "zz_float") || !named(op[2], "zz_glsl"))
			return {};
		if (op[3] == GLSL_FMIN || op[3] == GLSL_NMIN)
			return GuardSite::Minimum;
		if (op[3] == GLSL_FMAX || op[3] == GLSL_NMAX)
			return GuardSite::Maximum;
		return {};
	};
	GuardReferences references;
	size_t block = 0;
	auto clip = [&](size_t i, uint32_t condition) {
		auto compare = operands(condition, OP_FORD_LESS_THAN, 4);
		if (!compare || !named(compare[0], "zz_bool") || i < 4 || module.operands(instructions[i - 4]) != compare)
			return;
		auto [source, offset] = shift(compare[2]);
		if (!offset)
			return;
		auto outer = operands(source, OP_EXT_INST, 6);
		auto outer_kind = limit(outer);
		if (!outer_kind || operands(outer[5], OP_CONSTANT, 3))
			return;
		auto inner = operands(outer[4], OP_EXT_INST, 6);
		auto inner_kind = limit(inner);
		if (!inner_kind || operands(inner[4], OP_CONSTANT, 3))
			return;
		auto bound = literal(inner[5]), reference = literal(compare[3]);
		if (!bound || !reference)
			return;
		for (auto id : {outer[4], source, compare[2], condition})
			if (!references.single_use(lines, std::to_string(id)))
				return;
		GuardSite::link_clip(sites, block, definition(outer[4])->at,
			*inner_kind, *outer_kind, *bound, *offset, *reference);
	};
	auto input = [&](uint32_t id) -> std::optional<GuardSite::Input> {
		auto source = component(id);
		if (!source)
			return {};
		if (auto extract = operands(id, OP_COMPOSITE_EXTRACT, 4))
			return GuardSite::Input{*source, "%" + std::to_string(extract[2])};
		auto pointer = operands(id, OP_LOAD, 3)[2];
		if (!buffers.at(pointer).scalar_in_vec4)
			return {};
		const auto *chain = definition(pointer);
		if (!chain || chain->opcode != OP_ACCESS_CHAIN || chain->words < 6)
			return {};
		auto access = module.operands(*chain);
		// Keep the static struct and array indices, excluding the final scalar lane.
		return GuardSite::Input{*source, std::vector<uint32_t>(access + 2, access + chain->words - 2)};
	};
	auto dither = [&](size_t i, const uint32_t *branch) -> std::optional<GuardSite::Dither> {
		auto compare = operands(branch[0], OP_FORD_LESS_THAN, 4);
		if (!compare || literal(compare[3]) != 0.0f || i + 4 >= instructions.size())
			return {};
		auto difference = operands(compare[2], OP_FSUB, 4);
		if (!difference)
			return {};
		auto product = operands(difference[2], OP_FMUL, 4);
		auto lookup = operands(difference[3], OP_LOAD, 3);
		if (!product || !lookup)
			return {};
		auto left = component(product[2]), right = component(product[3]);
		auto address = operands(lookup[2], OP_ACCESS_CHAIN, 4);
		if (!left)
			std::swap(left, right);
		if (!left || !address || literal(product[2]) || literal(product[3]))
			return {};
		auto packed = operands(address[3], OP_BITWISE_OR, 4);
		if (!packed)
			return {};
		auto high = operands(packed[2], OP_BITWISE_AND, 4), low = operands(packed[3], OP_BITWISE_AND, 4);
		if (!high || !low)
			return {};
		auto shift = operands(high[2], OP_SHIFT_LEFT_LOGICAL, 4);
		auto xmask = operands(high[3], OP_CONSTANT, 3), ymask = operands(low[3], OP_CONSTANT, 3);
		if (!shift || !xmask || !ymask)
			return {};
		auto width = operands(shift[3], OP_CONSTANT, 3);
		if (!width || !width[2] || width[2] > 6 || ymask[2] != (1u << width[2]) - 1 || xmask[2] != ymask[2] << width[2])
			return {};
		auto x = operands(shift[2], OP_COMPOSITE_EXTRACT, 4), y = operands(low[2], OP_COMPOSITE_EXTRACT, 4);
		if (!x || !y || x[2] != y[2] || x[3] != 0 || y[3] != 1)
			return {};
		auto coords = operands(x[2], OP_CONVERT_F_TO_U, 3);
		auto xy = coords ? operands(coords[2], OP_VECTOR_SHUFFLE, 6) : nullptr;
		if (!xy || xy[4] != 0 || xy[5] != 1)
			return {};
		auto position = operands(xy[2], OP_LOAD, 3);
		if (!position || !named(position[2], "zz_in_FragCoord"))
			return {};

		auto access = definition(lookup[2]);
		if (access == instructions.data() || access[-1].opcode != OP_STORE || access[-1].words != 3)
			return {};
		auto store = module.operands(access[-1]);
		const unsigned count = (1u << (2 * width[2]));
		auto table = operands(store[1], OP_CONSTANT_COMPOSITE, 2 + count);
		if (!table || store[0] != address[2])
			return {};
		size_t block = i - 3;
		while (block && instructions[block].opcode != OP_LABEL)
			--block;
		if (block < 2 || instructions[block - 2].opcode != OP_SELECTION_MERGE ||
		    instructions[block - 1].opcode != OP_BRANCH_CONDITIONAL || instructions[i + 1].opcode != OP_LABEL ||
		    instructions[i + 2].opcode != OP_BRANCH || instructions[i + 3].opcode != OP_LABEL)
			return {};
		auto outer = module.operands(instructions[block - 1]);
		if (outer[1] != module.operands(instructions[block])[0] || outer[2] != module.operands(instructions[block - 2])[0] ||
		    branch[2] != module.operands(instructions[i + 1])[0] || outer[2] != module.operands(instructions[i + 2])[0] ||
		    outer[2] != module.operands(instructions[i + 3])[0])
			return {};
		auto test = operands(outer[0], OP_FORD_LESS_THAN, 4);
		if (!test || test[2] != difference[2])
			return {};
		auto threshold = literal(test[3]);
		if (!threshold)
			return {};
		size_t next = i + 4;
		while (next < instructions.size() && instructions[next].opcode != OP_SELECTION_MERGE) {
			if (instructions[next].opcode == OP_LABEL || instructions[next].opcode == OP_FUNCTION_END)
				return {};
			++next;
		}
		if (next + 2 >= instructions.size() || instructions[next + 1].opcode != OP_BRANCH_CONDITIONAL ||
		    instructions[next + 2].opcode != OP_LABEL)
			return {};
		auto tail = module.operands(instructions[next + 1]);
		if (!operands(tail[0], OP_FORD_LESS_THAN, 4) || tail[1] != module.operands(instructions[next + 2])[0])
			return {};
		unsigned samples = 0;
		for (next += 3; next < instructions.size(); ++next) {
			auto opcode = instructions[next].opcode;
			if (opcode == OP_LABEL || opcode == OP_FUNCTION_END)
				break;
			samples += opcode == OP_IMAGE_SAMPLE_IMPLICIT_LOD || opcode == OP_IMAGE_SAMPLE_EXPLICIT_LOD;
		}
		if (samples < 2)
			return {};
		GuardSite::Dither result{*left, right, *threshold, width[2]};
		result.table.reserve(count);
		for (unsigned j = 0; j < count; ++j) {
			auto value = literal(table[j + 2]);
			if (!value)
				return {};
			result.table.push_back(*value);
		}
		return result;
	};
	auto discard_offset = [&](size_t i, const uint32_t *branch) -> std::optional<GuardSite::DiscardOffset> {
		auto first = operands(branch[0], OP_LOGICAL_AND, 4);
		if (!first || i < 4 || module.operands(instructions[i - 4]) != first)
			return {};
		auto next = [&](size_t kill, uint32_t merge) {
			if (kill + 1 >= instructions.size() || instructions[kill + 1].opcode != OP_LABEL ||
			    module.operands(instructions[kill + 1])[0] != merge)
				return instructions.size();
			size_t j = kill + 2;
			while (j < instructions.size() && (instructions[j].opcode == OP_COMPOSITE_EXTRACT || instructions[j].opcode == OP_BITCAST))
				++j;
			return j;
		};
		auto mad = next(i, branch[2]);
		auto second = kill_branch(mad + 5);
		if (!second)
			return {};
		auto compare = operands(second[0], OP_FORD_LESS_THAN, 4);
		if (!compare || module.operands(instructions[mad + 1]) != compare)
			return {};
		auto op = operands(compare[2], OP_EXT_INST, 7);
		if (!op || module.operands(instructions[mad]) != op || !named(op[0], "zz_float") ||
		    !named(op[2], "zz_glsl") || op[3] != GLSL_FMA || !references.single_use(lines, std::to_string(op[1])))
			return {};
		auto offset = literal(op[6]), reference = literal(compare[3]);
		auto tail = next(mad + 5, second[2]);
		auto arg = "%" + std::to_string(op[6]);
		if (!offset || !reference || !lines[mad].ends_with(" " + arg) || tail >= instructions.size() ||
		    (instructions[tail].opcode != OP_BITWISE_AND && instructions[tail].opcode != OP_LOGICAL_AND))
			return {};
		return GuardSite::DiscardOffset{lines[mad], arg, *offset, *reference};
	};
	auto discard_test = [&](uint32_t condition, bool terminal) -> std::optional<GuardSite::DiscardTest> {
		using Test = GuardSite::DiscardTest;
		auto both = operands(condition, OP_LOGICAL_AND, 4);
		auto less = operands(both ? both[3] : condition, OP_FORD_LESS_THAN, 4);
		if (!less)
			return {};
		auto threshold = literal(less[3]);
		if (!threshold)
			return {};
		if (both) {
			auto compare = operands(both[2], OP_FORD_GREATER_THAN_EQUAL, 4);
			auto bound = operands(less[2], OP_EXT_INST, 6);
			if (!compare || !bound || limit(bound) != GuardSite::Maximum || compare >= bound)
				return {};
			auto input = component(compare[2]), left = component(bound[4]), right = component(bound[5]);
			auto reference = literal(compare[3]);
			if (input && left && right && reference)
				return Test{Test::Maximum{*input, *left, *right, *reference}, *threshold, terminal};
			return {};
		}
		if (auto dot = operands(less[2], OP_DOT, 4)) {
			auto source = definition(dot[2]);
			if (source && named(module.operands(*source)[0], "zz_v2float"))
				return Test{Test::Dot2{}, *threshold, terminal};
		}
		auto sub = operands(less[2], OP_FSUB, 4);
		if (!sub || literal(sub[3]))
			return {};
		auto extract = operands(sub[2], OP_COMPOSITE_EXTRACT, 4);
		auto load = operands(extract ? extract[2] : sub[2], OP_LOAD, 3);
		if (!load || !named(load[0], extract ? "zz_v4float" : "zz_float"))
			return {};
		auto it = indexed_buffers.find(load[2]);
		if (it == indexed_buffers.end() || (extract && extract[3] >= 4))
			return {};
		return Test{Test::Difference{{it->second.row(), extract ? extract[3] : it->second.offset % 16 / 4}},
			*threshold, terminal};
	};
	auto predicate = [&](size_t i, const uint32_t *branch, GuardSite &site) {
		site.discard_test = discard_test(branch[0], i + 2 < instructions.size() &&
			instructions[i + 1].opcode == OP_LABEL && instructions[i + 1].words == 2 &&
			module.operands(instructions[i + 1])[0] == branch[2] && instructions[i + 2].opcode == OP_RETURN);
		auto compare = operands(branch[0], OP_FORD_GREATER_THAN_EQUAL, 4);
		if (!compare) {
			clip(i, branch[0]);
			return;
		}
		if (!named(compare[0], "zz_bool") || i < 4 || module.operands(instructions[i - 4]) != compare)
			return;
		auto source = component(compare[2]);
		auto reference = literal(compare[3]);
		if (!source || !reference)
			return;
		auto &following = site.predicate.emplace(*source, *reference).next;
		if (i + 1 >= instructions.size() || instructions[i + 1].opcode != OP_LABEL ||
		    instructions[i + 1].words != 2 || module.operands(instructions[i + 1])[0] != branch[2])
			return;
		for (size_t j = i + 2; j < instructions.size(); ++j) {
			const auto &inst = instructions[j];
			if (inst.opcode == OP_ACCESS_CHAIN || inst.opcode == OP_LOAD || inst.opcode == OP_COMPOSITE_EXTRACT || inst.opcode == OP_BITCAST)
				continue;
			auto op = module.operands(inst);
			if (inst.words != 5)
				break;
			if (auto next = kill_branch(j + 4); next && named(op[0], "zz_bool") && next[0] == op[1]) {
				following = GuardSite::Predicate::NextDiscard{};
			} else if ((inst.opcode == OP_FADD || inst.opcode == OP_FSUB) && named(op[0], "zz_float")) {
				auto [input, offset] = shift(op[1]);
				if (offset && !operands(input, OP_CONSTANT, 3))
					following = *offset;
			} else if (inst.opcode == OP_BITWISE_AND && named(op[0], "zz_uint")) {
				auto cast = operands(op[2], OP_BITCAST, 3);
				auto bits = operands(op[3], OP_CONSTANT, 3);
				if (cast && bits && bits[0] == op[0])
					if (auto mask = component(cast[2]))
						following = GuardSite::Predicate::Mask{*mask, bits[2]};
			}
			break;
		}
	};
	bool entry = false;
	unsigned kills = 0;
	for (size_t i = 0; i < instructions.size(); ++i) {
		const auto &inst = instructions[i];
		auto op = module.operands(inst);
		if (inst.opcode == OP_FUNCTION)
			entry = inst.words >= 3 && op[1] == module.entry;
		if (!entry)
			continue;
		if (inst.opcode == OP_FUNCTION_END)
			break;
		if (inst.opcode == OP_LABEL && (i + 1 >= instructions.size() || instructions[i + 1].opcode != OP_KILL))
			block = sites.size();
		if (inst.opcode == OP_KILL) {
			++kills;
			auto branch = kill_branch(i);
			if (!branch)
				continue;
			sites.push_back({GuardSite::Discard, lines[i - 3] + "\n" + lines[i - 2], "%" + std::to_string(branch[0])});
			sites.back().dither = dither(i, branch);
			sites.back().discard_offset = discard_offset(i, branch);
			predicate(i, branch, sites.back());
		} else if (inst.opcode == OP_EXT_INST && inst.words == 7) {
			auto kind = limit(op);
			if (!kind || operands(op[4], OP_CONSTANT, 3) || operands(op[5], OP_CONSTANT, 3))
				continue;
			sites.push_back({*kind, lines[i], "%" + std::to_string(op[1]),
				"%" + std::to_string(op[4]), "%" + std::to_string(op[5]), tests.find(op[1])});
			auto &site = sites.back();
			auto first = input(op[4]), second = input(op[5]);
			if (first && second)
				site.inputs = GuardSite::Inputs{std::move(*first), std::move(*second)};
			if (!site.threshold)
				continue;
			auto left = operands(op[4], OP_EXT_INST, 6), right = operands(op[5], OP_EXT_INST, 6);
			auto a = limit(left), b = limit(right);
			if (bool(a) == bool(b))
				continue;
			auto inner = a ? left : right;
			if (auto value = literal(inner[5]); value && !literal(inner[4]))
				site.bound = GuardSite::Bound{a ? *a : *b, *value, bool(b)};
		}
	}
	if (kills > 1)
		for (auto &site : sites)
			site.single_discard = false;
	return sites;
}

SpirvOutputs::SpirvOutputs(const Module &source) : module(source)
{
	bool entry = false;
	uint32_t merge = 0, label = 0;
	std::unordered_map<uint32_t, Choice> branches;
	for (const auto &inst : module.instructions) {
		const auto *op = module.operands(inst);
		if (inst.opcode == OP_FUNCTION)
			entry = inst.words >= 3 && op[1] == module.entry;
		if (entry && inst.opcode == OP_FUNCTION_END)
			break;
		if (entry && inst.opcode == OP_LABEL && inst.words == 2) {
			label = op[0];
			merge = 0;
		}
		if (inst.words < 3)
			continue;
		if (!entry && inst.opcode != OP_CONSTANT && inst.opcode != OP_CONSTANT_COMPOSITE)
			continue;
		switch (inst.opcode) {
		case OP_SELECTION_MERGE:
			merge = op[0];
			break;
		case OP_BRANCH_CONDITIONAL:
			if (merge && inst.words >= 4)
				branches.emplace(merge, Choice{op[0], op[1], op[2]});
			break;
		case OP_PHI:
			if (named(op[0], "zz_v4float"))
				definitions.emplace(op[1], &inst);
			// Only the two immediate arms of the selection prove which value is true.
			if (inst.words == 7 && named(op[0], "zz_v2float")) {
				auto it = branches.find(label);
				if (it == branches.end())
					break;
				const auto &branch = it->second;
				if (branch.yes == op[3] && branch.no == op[5])
					choices.emplace(op[1], Choice{branch.condition, op[2], op[4]});
				else if (branch.yes == op[5] && branch.no == op[3])
					choices.emplace(op[1], Choice{branch.condition, op[4], op[2]});
			}
			break;
		case OP_SELECT:
			if (inst.words == 6 && named(op[0], "zz_float"))
				definitions.emplace(op[1], &inst);
			else if (inst.words == 6 && named(op[0], "zz_v2float")) {
				auto mask = operands(op[2], OP_COMPOSITE_CONSTRUCT, 4);
				if (mask && mask[2] == mask[3])
					choices.emplace(op[1], Choice{mask[2], op[3], op[4]});
			}
			break;
		case OP_IADD: case OP_CONVERT_F_TO_U: case OP_SHIFT_LEFT_LOGICAL: case OP_BITWISE_OR: case OP_BITWISE_AND:
		case OP_ACCESS_CHAIN: case OP_CONSTANT: case OP_CONSTANT_COMPOSITE: case OP_EXT_INST: case OP_VECTOR_SHUFFLE:
		case OP_BITCAST: case OP_COMPOSITE_INSERT: case OP_FADD: case OP_FSUB: case OP_FORD_LESS_THAN: case OP_FORD_GREATER_THAN_EQUAL: case OP_LOGICAL_AND:
		case OP_COMPOSITE_CONSTRUCT: case OP_COMPOSITE_EXTRACT: case OP_DOT: case OP_LOAD: case OP_FMUL: case OP_VECTOR_TIMES_SCALAR:
		case OP_SAMPLED_IMAGE: case OP_IMAGE_SAMPLE_IMPLICIT_LOD: case OP_IMAGE_SAMPLE_EXPLICIT_LOD:
			definitions.emplace(op[1], &inst);
			break;
		case OP_FDIV:
			if (inst.words == 5 && named(op[0], "zz_v2float"))
				divisions.push_back(op);
			break;
		case OP_STORE:
			if (auto name = module.named(op[0]); name && name->starts_with("zz_out_loc")) {
				auto &value = stores[*name];
				value = value ? UINT32_MAX : op[1];
			}
			break;
		}
	}
}

bool SpirvOutputs::visit_blocks(ShaderControlFlow<uint32_t> &flow, auto visit) const
{
	uint32_t label = 0;
	bool entry = false;
	for (const auto &inst : module.instructions) {
		auto op = module.operands(inst);
		if (inst.opcode == OP_FUNCTION)
			entry = inst.words >= 3 && op[1] == module.entry;
		if (!entry)
			continue;
		if (inst.opcode == OP_FUNCTION_END)
			break;
		switch (inst.opcode) {
		case OP_LABEL:
			if (inst.words < 2)
				return false;
			label = op[0];
			break;
		case OP_BRANCH:
			if (inst.words < 2)
				return false;
			flow.predecessors[op[0]].push_back(label);
			break;
		case OP_BRANCH_CONDITIONAL:
			if (inst.words < 4)
				return false;
			flow.predecessors[op[1]].push_back(label);
			flow.predecessors[op[2]].push_back(label);
			break;
		case OP_SWITCH:
			// A default-only switch has no case literals of unknown integer width.
			if (inst.words != 3)
				return false;
			flow.predecessors[op[1]].push_back(label);
			break;
		}
		if (label && !visit(inst, label))
			return false;
	}
	return true;
}

bool SpirvOutputs::available_at_store(uint32_t source, unsigned target) const
{
	const auto *value = definition(source);
	const auto output = std::format("zz_out_loc{}", target);
	ShaderControlFlow<uint32_t> flow;
	uint32_t from = 0, to = 0;
	return visit_blocks(flow, [&](const Instruction &inst, uint32_t label) {
		if (&inst == value)
			from = label;
		if (inst.opcode == OP_STORE) {
			if (inst.words < 3)
				return false;
			if (named(module.operands(inst)[0], output)) {
				if (!from || to)
					return false;
				to = label;
			}
		}
		return true;
	}) && to && flow.dominates(from, to);
}

void SpirvOutputs::bind_vertex_rows(VertexSite &site, size_t insertion) const
{
	struct Load {
		std::string &source;
		uint32_t id, block;
	};
	std::vector<Load> loads;
	ShaderControlFlow<uint32_t> flow;
	uint32_t target = 0;
	if (!visit_blocks(flow, [&](const Instruction &inst, uint32_t label) {
		if (&inst == module.instructions.data() + insertion)
			target = label;
		if (target || inst.opcode != OP_LOAD || inst.words != 4)
			return true;
		auto load = module.operands(inst);
		auto buffer = buffers.find(load[2]);
		if (buffer == buffers.end() || buffer->second.offset % 16 || !named(load[0], "zz_v4float"))
			return true;
		auto row = site.rows.find(buffer->second.row());
		if (row != site.rows.end())
			loads.push_back({row->second, load[1], label});
		return true;
	}) || !target)
		return;
	for (const auto &load : loads)
		if (load.source.empty() && flow.dominates(load.block, target))
			load.source = std::format("%{}", load.id);
}

ShaderCandidates<VectorNormalization, uint32_t> SpirvOutputs::unit_vectors() const
{
	struct Candidate : VectorNormalization {
		uint32_t input;
	};
	std::unordered_map<uint32_t, Candidate> lengths;
	for (auto [id, inst] : definitions) {
		if (inst->opcode != OP_FMUL || inst->words != 5)
			continue;
		auto op = module.operands(*inst);
		for (unsigned i : {2u, 3u}) {
			auto dot = operands(op[i], OP_DOT, 4);
			if (!dot || dot[2] != dot[3])
				continue;
			auto scale = operands(op[5 - i], OP_EXT_INST, 5);
			if (!scale || !named(scale[2], "zz_glsl") || scale[3] != GLSL_INVERSE_SQRT)
				continue;
			Candidate candidate{{}, dot[2]};
			if (scale[4] != op[i]) {
				auto bound = operands(scale[4], OP_EXT_INST, 6);
				if (!bound || !named(bound[2], "zz_glsl") || (bound[3] != GLSL_FMAX && bound[3] != GLSL_NMAX))
					continue;
				unsigned side = bound[4] == op[i] ? 4 : 5;
				if (bound[side] != op[i] || !(candidate.minimum = literal(bound[9 - side])))
					continue;
			}
			lengths.emplace(op[5 - i], candidate);
		}
	}
	ShaderCandidates<VectorNormalization, uint32_t> result;
	auto packed = packed_normal();
	for (auto [id, inst] : definitions) {
		if (inst->opcode == OP_EXT_INST) {
			auto op = operands(id, OP_EXT_INST, 5);
			if (op && named(op[0], "zz_v3float") && named(op[2], "zz_glsl") && op[3] == GLSL_NORMALIZE)
				result.add({.has_length = false, .packed = packed && packed->id == id}, id);
			continue;
		}
		if (inst->opcode != OP_VECTOR_TIMES_SCALAR || inst->words != 5)
			continue;
		auto op = module.operands(*inst);
		auto length = lengths.find(op[3]);
		if (length == lengths.end() || !named(op[0], "zz_v3float") || length->second.input != op[2])
			continue;
		result.add(length->second, id);
	}
	return result;
}

std::optional<SpirvOutputs::PackedNormal> SpirvOutputs::packed_normal() const
{
	auto normalize = [&](uint32_t id) {
		auto op = operands(id, OP_EXT_INST, 5);
		return op && named(op[0], "zz_v3float") && named(op[2], "zz_glsl") && op[3] == GLSL_NORMALIZE ? op[4] : 0;
	};
	std::optional<PackedNormal> result;
	for (auto [name, value] : stores) {
		auto color = operands(value, OP_COMPOSITE_CONSTRUCT, 6);
		if (!color || !named(color[0], "zz_v4float"))
			continue;
		auto x = operands(color[2], OP_COMPOSITE_EXTRACT, 4);
		auto y = operands(color[3], OP_COMPOSITE_EXTRACT, 4);
		auto z = operands(color[4], OP_COMPOSITE_EXTRACT, 4);
		if (!x || !y || !z || x[3] || y[3] != 1 || z[3] != 2 || x[2] != y[2] || x[2] != z[2])
			continue;
		auto add = operands(x[2], OP_FADD, 4);
		if (!add)
			continue;
		auto bias = operands(add[3], OP_CONSTANT_COMPOSITE, 5);
		auto scale = operands(add[2], OP_VECTOR_TIMES_SCALAR, 4);
		if (!bias || !scale || bias[2] != bias[3] || bias[2] != bias[4] || bias[2] != scale[3] ||
		    literal(scale[3]) != 0.5f || !normalize(scale[2]))
			continue;
		auto output = DxbcAssembly::number<unsigned>(name.substr(std::string_view("zz_out_loc").size()));
		if (!output || result)
			return {};
		result.emplace(*output, scale[2]);
	}
	return result;
}

std::optional<SpirvNormalTransform> SpirvOutputs::view_transform(const std::string &header,
	std::span<const ShaderRegexGroup *const> providers, ShaderRegexScratch &scratch) const
{
	const auto packed = packed_normal();
	if (!packed)
		return {};
	std::optional<CameraPosition> camera;
	uint32_t pointer = 0, index = 0;
	for (auto [id, inst] : definitions) {
		if (inst->opcode != OP_EXT_INST)
			continue;
		auto operation = operands(id, OP_EXT_INST, 5);
		if (!operation || !named(operation[2], "zz_glsl") ||
		    (operation[3] != GLSL_NORMALIZE && operation[3] != GLSL_LENGTH))
			continue;
		auto delta = operands(operation[4], OP_FSUB, 4);
		if (!delta || !named(delta[0], "zz_v3float"))
			continue;
		auto origin = operands(delta[2], OP_VECTOR_SHUFFLE, 7);
		if (!origin || origin[4] || origin[5] != 1 || origin[6] != 2)
			continue;
		auto load = operands(origin[2], OP_LOAD, 3);
		if (!load || !named(load[0], "zz_v4float"))
			continue;
		auto buffer = buffers.find(load[2]);
		if (buffer == buffers.end() || !buffer->second.array_remaining)
			continue;
		auto chain = definition(load[2]);
		if (!chain || chain->opcode != OP_ACCESS_CHAIN || chain->words < 5)
			continue;
		auto element = operands(module.operands(*chain)[chain->words - 2], OP_CONSTANT, 3);
		if (!element)
			continue;
		CameraPosition candidate{buffer->second.row()};
		constexpr std::string_view prefix = "zz_in_loc";
		auto position = operands(delta[3], OP_COMPOSITE_CONSTRUCT, 5);
		if (!position) {
			auto xyz = operands(delta[3], OP_VECTOR_SHUFFLE, 7);
			if (xyz && (xyz[4] || xyz[5] != 1 || xyz[6] != 2))
				continue;
			auto input = operands(xyz ? xyz[2] : delta[3], OP_LOAD, 3);
			auto name = input ? module.named(input[2]) : nullptr;
			if (!name || !name->starts_with(prefix))
				continue;
			candidate.inputs = unsigned(input[2]);
		}
		unsigned lane = 0;
		for (; position && lane < 3; ++lane) {
			auto scalar = operands(position[lane + 2], OP_LOAD, 3);
			auto access = scalar ? operands(scalar[2], OP_ACCESS_CHAIN, 4) : nullptr;
			auto component = access ? operands(access[3], OP_CONSTANT, 3) : nullptr;
			auto name = access ? module.named(access[2]) : nullptr;
			if (!component || component[2] != 3 || !name || !name->starts_with(prefix))
				break;
			auto input = DxbcAssembly::number<unsigned>(std::string_view(*name).substr(prefix.size()));
			if (!input || *input >= 31)
				break;
			std::get<CameraPosition::Split>(candidate.inputs)[lane] = *input + 1;
		}
		if (position && lane != 3)
			continue;
		candidate.rows = candidate.row.index + buffer->second.array_remaining;
		if (camera && *camera != candidate)
			return {};
		camera = candidate;
		pointer = load[2];
		index = element[2];
	}
	if (!camera)
		return {};
	auto basis = InferViewBasis(header, *camera, packed->target, providers, scratch);
	if (!basis)
		return {};
	SpirvNormalTransform result{*basis, packed->id, {pointer, pointer, pointer}};
	result.array_index = index + (basis->index - camera->row.index);
	return result;
}

ShaderCandidates<ConstantBufferRow, SpirvNormalTransform> SpirvOutputs::normal_transforms() const
{
	auto term = [&](uint32_t product, SpirvNormalTransform &transform) {
		auto multiply = operands(product, OP_VECTOR_TIMES_SCALAR, 4);
		if (!multiply || !named(multiply[0], "zz_v2float"))
			return false;
		auto xy = operands(multiply[2], OP_VECTOR_SHUFFLE, 6);
		auto axis = operands(multiply[3], OP_COMPOSITE_EXTRACT, 4);
		if (!xy || xy[4] != 0 || xy[5] != 1 || !axis || axis[3] >= 3 || transform.pointers[axis[3]])
			return false;
		auto normal = operands(axis[2], OP_EXT_INST, 5);
		auto load = operands(xy[2], OP_LOAD, 3);
		if (!normal || !named(normal[0], "zz_v3float") || !named(normal[2], "zz_glsl") ||
		    normal[3] != GLSL_NORMALIZE || !load || !named(load[0], "zz_v4float"))
			return false;
		auto buffer = buffers.find(load[2]);
		if (buffer == buffers.end() || buffer->second.offset % 16)
			return false;
		auto row = buffer->second.row();
		if (row.index < axis[3])
			return false;
		row.index -= axis[3];
		if (transform.normal && (transform.normal != axis[2] || transform.first != row))
			return false;
		transform.first = row;
		transform.normal = axis[2];
		transform.pointers[axis[3]] = load[2];
		return true;
	};
	ShaderCandidates<ConstantBufferRow, SpirvNormalTransform> found;
	for (auto [id, inst] : definitions) {
		if (inst->opcode != OP_FADD || inst->words != 5)
			continue;
		auto op = module.operands(*inst);
		if (!named(op[0], "zz_v2float"))
			continue;
		for (unsigned i : {2u, 3u}) {
			auto sum = operands(op[i], OP_FADD, 4);
			SpirvNormalTransform transform{};
			if (!sum || !term(op[5 - i], transform) || !term(sum[2], transform) || !term(sum[3], transform))
				continue;
			found.add(transform.first, transform);
		}
	}
	return found;
}

// Octahedral projection divides two distinct axes of n by dot(abs(n), 1).
std::string SpirvOutputs::octahedral_normal() const
{
	std::string result;
	for (const auto *op : divisions) {
		auto axes = operands(op[2], OP_VECTOR_SHUFFLE, 6);
		auto divisor = operands(op[3], OP_COMPOSITE_CONSTRUCT, 4);
		if (!axes || axes[2] != axes[3] || axes[4] >= 3 || axes[5] >= 3 || axes[4] == axes[5] ||
		    !divisor || divisor[2] != divisor[3])
			continue;
		auto normal = operands(axes[2], OP_EXT_INST, 5);
		auto dot = operands(divisor[2], OP_DOT, 4);
		if (!normal || !named(normal[0], "zz_v3float") || !named(normal[2], "zz_glsl") ||
		    normal[3] != GLSL_NORMALIZE || !dot)
			continue;
		const auto abs_first = operands(dot[2], OP_EXT_INST, 5);
		auto absolute = abs_first ? abs_first : operands(dot[3], OP_EXT_INST, 5);
		auto ones = operands(dot[abs_first ? 3 : 2], OP_CONSTANT_COMPOSITE, 5);
		if (!absolute || absolute[2] != normal[2] || absolute[3] != GLSL_FABS || absolute[4] != axes[2] ||
		    !ones || ones[2] != ones[3] || ones[3] != ones[4])
			continue;
		auto one = operands(ones[2], OP_CONSTANT, 3);
		if (!one || one[2] != std::bit_cast<uint32_t>(1.0f))
			continue;
		auto id = "%" + std::to_string(axes[2]);
		if (!result.empty() && result != id)
			return {};
		result = std::move(id);
	}
	return result;
}

bool SpirvOutputs::color_sample(unsigned target, SpirvProjectionInputs &inputs) const
{
	auto store = stores.find("zz_out_loc" + std::to_string(target));
	if (store == stores.end())
		return false;
	auto factor = [&](uint32_t id) {
		auto inst = definition(id);
		if (!inst)
			return false;
		if (inst->opcode == OP_CONSTANT_COMPOSITE || inst->opcode == OP_CONSTANT)
			return true;
		if (inst->opcode != OP_LOAD || inst->words < 4)
			return false;
		auto name = module.named(module.operands(*inst)[2]);
		return name && name->starts_with("zz_in_");
	};
	auto value = definition(store->second);
	while (value && (value->opcode == OP_FMUL || value->opcode == OP_VECTOR_TIMES_SCALAR) && value->words == 5) {
		auto operands = module.operands(*value);
		auto next = factor(operands[2]) ? definition(operands[3]) : factor(operands[3]) ? definition(operands[2]) : nullptr;
		if (!next || next >= value)
			return false;
		value = next;
	}
	if (!value || value->words < 5 ||
	    (value->opcode != OP_IMAGE_SAMPLE_IMPLICIT_LOD && value->opcode != OP_IMAGE_SAMPLE_EXPLICIT_LOD))
		return false;
	auto sample = module.operands(*value);
	auto image = definition(sample[2]);
	if (!named(sample[0], "zz_v4float") || !image || !named(module.operands(*image)[0], "zz_sampled_image2d_float"))
		return false;
	inputs.sample = "%" + std::to_string(sample[1]);
	inputs.uv = "%" + std::to_string(sample[3]);
	return true;
}

void SpirvOutputs::index_samples(const SpirvInfo &info)
{
	auto &index = sample_index.emplace();
	std::vector<unsigned> registers(info.bindings.size());
	unsigned samplers = 0;
	for (size_t i = 0; i < info.bindings.size(); ++i) {
		const auto &binding = info.bindings[i];
		if (binding.is_view())
			registers[i] = textures++;
		if (binding.is_sampler())
			registers[i] = samplers++;
	}
	for (const auto &sample : info.samples) {
		auto inst = definition(sample.result);
		if (!inst || inst->words < 5 || !sample.sampler || sample.sampler_binding >= info.bindings.size() ||
		    info.bindings[sample.binding].kind != SPIRV_TEXTURE || info.bindings[sample.sampler_binding].kind != SPIRV_SAMPLER)
			continue;
		const auto *op = module.operands(*inst);
		auto pair = definition(op[2]);
		if (!named(op[0], "zz_v4float") || !pair || pair->opcode != OP_SAMPLED_IMAGE ||
		    !named(module.operands(*pair)[0], "zz_sampled_image2d_float"))
			continue;
		SampleMethod method;
		if (inst->opcode == OP_IMAGE_SAMPLE_IMPLICIT_LOD)
			method = sample.biased ? SampleMethod::Bias : SampleMethod::Implicit;
		else if (inst->words >= 6 && (op[4] & 6u))
			method = (op[4] & 2u) ? SampleMethod::Level : SampleMethod::Grad;
		else
			continue;
		index.add({method, registers[sample.binding], registers[sample.sampler_binding]}, &sample);
	}
}

std::unordered_map<uint32_t, NormalDecode> SpirvOutputs::normal_decodes() const
{
	std::unordered_map<uint32_t, NormalDecode> result;
	auto literal = [&](uint32_t id, float expected) {
		auto value = operands(id, OP_CONSTANT, 3);
		return value && named(value[0], "zz_float") && value[2] == std::bit_cast<uint32_t>(expected);
	};
	auto extract = [&](uint32_t id, unsigned lane) {
		auto value = operands(id, OP_COMPOSITE_EXTRACT, 4);
		return value && value[3] == lane ? value[2] : 0u;
	};
	for (const auto &[id, inst] : definitions) {
		if (inst->opcode != OP_EXT_INST || inst->words != 6)
			continue;
		const auto *root = module.operands(*inst);
		if (root[3] != GLSL_SQRT || !named(root[2], "zz_glsl") || !named(root[0], "zz_float"))
			continue;
		auto sub = operands(root[4], OP_FSUB, 4);
		if (!sub || !literal(sub[2], 1))
			continue;
		uint32_t length;
		if (auto clamp = operands(sub[3], OP_EXT_INST, 7); clamp && clamp[2] == root[2] &&
		    clamp[3] == GLSL_FCLAMP && literal(clamp[5], 0) && literal(clamp[6], 1))
			length = clamp[4];
		else if (auto minimum = operands(sub[3], OP_EXT_INST, 6); minimum && minimum[2] == root[2] &&
		         (minimum[3] == GLSL_FMIN || minimum[3] == GLSL_NMIN))
			length = literal(minimum[5], 1) ? minimum[4] : literal(minimum[4], 1) ? minimum[5] : 0;
		else
			continue;
		auto dot = operands(length, OP_DOT, 4);
		if (!dot || dot[2] != dot[3])
			continue;
		auto xy = dot[2];
		if (auto copy = operands(xy, OP_VECTOR_SHUFFLE, 6); copy && copy[4] == 0 && copy[5] == 1)
			xy = copy[2];
		auto remap = operands(xy, OP_FSUB, 4);
		if (!remap || !named(remap[0], "zz_v2float"))
			continue;
		auto ones = operands(remap[3], OP_CONSTANT_COMPOSITE, 4);
		auto scale = operands(remap[2], OP_VECTOR_TIMES_SCALAR, 4);
		if (!ones || ones[2] != ones[3] || !literal(ones[2], 1) || !scale || !literal(scale[3], 2))
			continue;
		uint32_t sample, product;
		if (auto shuffle = operands(scale[2], OP_VECTOR_SHUFFLE, 6)) {
			sample = shuffle[2];
			if (shuffle[4] == 0 && shuffle[5] == 1) {
				result[sample].rg = true;
				continue;
			}
			if (shuffle[4] == 2 && shuffle[5] == 3) {
				result[sample].ba = true;
				continue;
			}
			auto insert = operands(sample, OP_COMPOSITE_INSERT, 5);
			if (!insert || !named(insert[0], "zz_v4float") || shuffle[5] != 1 ||
			    (shuffle[4] != 0 && shuffle[4] != 3) || insert[4] != shuffle[4])
				continue;
			product = insert[2];
			sample = insert[3];
		} else if (auto pair = operands(scale[2], OP_COMPOSITE_CONSTRUCT, 4)) {
			sample = extract(pair[3], 1);
			if (!sample)
				continue;
			product = pair[2];
		} else
			continue;
		auto mul = operands(product, OP_FMUL, 4);
		if (mul && ((extract(mul[2], 0) == sample && extract(mul[3], 3) == sample) ||
		            (extract(mul[3], 0) == sample && extract(mul[2], 3) == sample)))
			result[sample].red_alpha_green = true;
	}
	return result;
}

void SpirvOutputs::index_buffers(const SpirvInfo &info, std::span<const SpirvBufferAccess> accesses)
{
	std::vector<unsigned> registers(info.bindings.size());
	unsigned slot = 0;
	for (size_t i = 0; i < info.bindings.size(); ++i)
		if (info.bindings[i].kind == SPIRV_UBO)
			registers[i] = slot++;
	for (const auto &access : accesses) {
		auto offset = access.offset;
		if (access.index_id) {
			if (auto add = operands(access.index_id, OP_IADD, 4)) {
				auto base = operands(add[2], OP_CONSTANT, 3);
				if (!base)
					base = operands(add[3], OP_CONSTANT, 3);
				if (!base || uint64_t(base[2]) * 16 + offset >= info.bindings[access.binding].bytes)
					continue;
				offset += base[2] * 16;
			}
		}
		(access.index_id ? indexed_buffers : buffers).emplace(access.pointer,
			Buffer{registers[access.binding], offset, access.scalar_in_vec4, access.array_remaining});
	}
}

std::optional<ConstantBufferComponent> SpirvOutputs::component(uint32_t id) const
{
	auto extract = operands(id, OP_COMPOSITE_EXTRACT, 4);
	if (extract && extract[3] >= 4)
		return {};
	auto load = operands(extract ? extract[2] : id, OP_LOAD, 3);
	if (!load || !named(load[0], extract ? "zz_v4float" : "zz_float"))
		return {};
	auto buffer = buffers.find(load[2]);
	if (buffer == buffers.end() || buffer->second.offset % (extract ? 16 : 4))
		return {};
	return ConstantBufferComponent{buffer->second.row(), extract ? extract[3] : buffer->second.offset % 16 / 4};
}

std::optional<ConstantBufferRow> SpirvOutputs::row(uint32_t id) const
{
	auto load = operands(id, OP_LOAD, 3);
	if (!load || !named(load[0], "zz_v4float"))
		return {};
	auto buffer = buffers.find(load[2]);
	if (buffer == buffers.end() || buffer->second.offset % 16)
		return {};
	return buffer->second.row();
}

std::vector<VertexSite> SpirvOutputs::vertex_sites(const std::vector<std::string> &lines) const
{
	auto product = [&](const Instruction &start, const std::array<uint32_t, 4> &dots) -> std::optional<VertexSite::MatrixProduct> {
		std::array<ConstantBufferRow, 4> rows{};
		unsigned index = 0;
		uint32_t sum = 0, term = 0;
		for (auto &inst : std::span(module.instructions).subspan(&start - module.instructions.data())) {
			if (inst.opcode == OP_ACCESS_CHAIN || inst.opcode == OP_LOAD || inst.opcode == OP_COMPOSITE_CONSTRUCT)
				continue;
			auto op = module.operands(inst);
			if (term) {
				if (inst.opcode != OP_FADD || inst.words != 5 ||
				    !((op[2] == sum && op[3] == term) || (op[2] == term && op[3] == sum)))
					return {};
				sum = op[1];
				term = 0;
			} else {
				auto factor = dots[index < 2 ? 1 - index : index];
				std::optional<ConstantBufferRow> weight;
				if (inst.opcode == OP_VECTOR_TIMES_SCALAR && inst.words == 5 && op[3] == factor) {
					weight = row(op[2]);
					if (!index)
						sum = op[1];
					else
						term = op[1];
				} else if (index && inst.opcode == OP_EXT_INST && inst.words == 8 && named(op[2], "zz_glsl") &&
				           op[3] == GLSL_FMA && op[6] == sum) {
					for (unsigned side : {4u, 5u}) {
						auto splat = operands(op[side], OP_COMPOSITE_CONSTRUCT, 6);
						if (splat && std::ranges::all_of(std::span(splat + 2, 4), [&](auto v) { return v == factor; }))
							weight = row(op[9 - side]);
					}
					sum = op[1];
				}
				if (!weight)
					return {};
				rows[index++] = *weight;
			}
			if (index == 4 && !term)
				return VertexSite::MatrixProduct::match(rows);
		}
		return {};
	};
	std::vector<VertexSite> sites;
	std::array<uint32_t, 4> dots{};
	unsigned count = 0;
	uint32_t position = 0;
	auto append = [&](auto op) {
		if (op) {
			auto anchor = definition(dots[3]);
			sites.push_back({*op, lines[anchor - module.instructions.data()],
				VertexSite::Scalars{std::format("%{}", dots[0]), std::format("%{}", dots[1]), std::format("%{}", dots[2])}});
		}
	};
	for (const auto &inst : module.instructions) {
		auto source = count == 4 ? definition(position) : nullptr;
		const bool transformed = source && named(module.operands(*source)[0], "zz_v4float");
		if (transformed && inst.opcode == OP_VECTOR_TIMES_SCALAR)
			append(product(inst, dots));
		if (transformed && inst.opcode == OP_SELECT) {
			auto remaining = std::span(module.instructions).subspan(&inst - module.instructions.data());
			auto factors = dots;
			unsigned lane = 0;
			while (lane < 3 && lane < remaining.size()) {
				const auto &select = remaining[lane];
				auto args = module.operands(select);
				if (select.opcode != OP_SELECT || select.words != 6 || !named(args[0], "zz_float") ||
				    args[2] != module.operands(inst)[2] || !operands(args[3], OP_CONSTANT, 3) || args[4] != dots[lane])
					break;
				factors[lane++] = args[1];
			}
			if (lane == 3 && remaining.size() > 3) {
				if (auto matrix = product(remaining[3], factors)) {
					matrix->selected = true;
					sites.push_back({*matrix, lines[&remaining[2] - module.instructions.data()],
						VertexSite::Scalars{std::format("%{}", factors[0]), std::format("%{}", factors[1]), std::format("%{}", factors[2])}});
				}
			}
		}
		if (inst.opcode == OP_DOT && inst.words == 5) {
			auto dot = module.operands(inst);
			auto weights = operands(dot[2], OP_COMPOSITE_CONSTRUCT, 5);
			auto xyz = operands(dot[3], OP_VECTOR_SHUFFLE, 7);
			if (transformed &&
			    weights && xyz && named(weights[0], "zz_v3float") &&
			    xyz[2] == xyz[3] && xyz[4] == 0 && xyz[5] == 1 && xyz[6] == 2) {
				auto vector = operands(xyz[2], OP_COMPOSITE_CONSTRUCT, 6);
				if (vector && named(vector[0], "zz_v4float") && std::ranges::equal(std::span(vector + 2, 4), dots))
					append(VertexSite::DotTransform::match({component(weights[2]), component(weights[3]), component(weights[4])}));
			}
			if (position != dot[3]) {
				position = dot[3];
				count = 0;
			}
			if (count < dots.size())
				dots[count] = dot[1];
			++count;
		} else if (inst.opcode != OP_ACCESS_CHAIN && inst.opcode != OP_LOAD && inst.opcode != OP_COMPOSITE_CONSTRUCT &&
		           inst.opcode != OP_COMPOSITE_EXTRACT && inst.opcode != OP_VECTOR_SHUFFLE &&
		           inst.opcode != OP_FORD_LESS_THAN && inst.opcode != OP_FORD_GREATER_THAN_EQUAL)
			count = 0;
		if (inst.opcode != OP_VECTOR_TIMES_SCALAR || inst.words != 5)
			continue;
		auto multiply = module.operands(inst);
		auto extract = operands(multiply[3], OP_COMPOSITE_EXTRACT, 4);
		if (!extract || extract[3] >= 3)
			continue;
		auto add = operands(extract[2], OP_FADD, 4);
		if (!add || !named(add[0], "zz_v4float"))
			continue;
		auto scale = row(multiply[2]);
		auto offset = row(add[3]);
		auto local = definition(add[2]);
		if (!scale || !offset || !local || (local->opcode != OP_FMUL && local->opcode != OP_FADD &&
		    local->opcode != OP_VECTOR_TIMES_SCALAR && local->opcode != OP_COMPOSITE_CONSTRUCT))
			continue;
		auto anchor = definition(add[1]);
		if (anchor >= &inst || !std::ranges::all_of(std::span(anchor + 1, &inst), [&](const auto &between) {
			    return between.opcode == OP_ACCESS_CHAIN || between.opcode == OP_LOAD || &between == definition(extract[1]);
		    }))
			continue;
		sites.push_back({VertexSite::Translation{*offset, *scale, extract[3]}, lines[anchor - module.instructions.data()],
			VertexSite::Vectors{std::format("%{}", add[1]), std::format("%{}", add[2])}});
	}
	return sites;
}

static std::string sample_operations(const Instruction *first, const Instruction *next)
{
	std::string result;
	for (auto inst = first + 1; inst < next; ++inst) {
		switch (inst->opcode) {
		case OP_LINE: case OP_NO_LINE: case OP_LOAD: case OP_ACCESS_CHAIN: case OP_SAMPLED_IMAGE:
		case OP_VECTOR_SHUFFLE: case OP_COMPOSITE_EXTRACT: case OP_COMPOSITE_INSERT: case OP_COMPOSITE_CONSTRUCT:
			continue;
		case OP_FMUL: case OP_VECTOR_TIMES_SCALAR:
			result += "mul _\n";
			break;
		case OP_FADD: case OP_FSUB:
			result += "add _\n";
			break;
		case OP_FDIV:
			result += "div _\n";
			break;
		default:
			// Preserve gaps for bounded wildcards without claiming an equivalent DXBC opcode.
			result += "unknown _\n";
		}
	}
	return result;
}

std::vector<SampleContext> SpirvOutputs::contexts(const SpirvInfo &info, bool sequence)
{
	if (!sample_index)
		index_samples(info);
	struct Multiplier {
		Buffer buffer;
		unsigned mask = 0;
	};
	std::unordered_map<uint32_t, Multiplier> multipliers;
	if (!buffers.empty()) {
		for (const auto &[id, inst] : definitions) {
			if (inst->opcode != OP_FMUL || inst->words != 5)
				continue;
			const auto *op = module.operands(*inst);
			const bool rgb = named(op[0], "zz_v3float"), alpha = named(op[0], "zz_float");
			auto source = [&](uint32_t operand) -> uint32_t {
				auto value = definition(operand);
				if (!value)
					return 0;
				const auto *args = module.operands(*value);
				if (alpha) {
					if (value->opcode == OP_LOAD)
						return operand;
					return value->opcode == OP_COMPOSITE_EXTRACT && value->words == 5 && args[3] == 3 ? args[2] : 0;
				}
				if (!rgb)
					return operand;
				if (value->opcode != OP_VECTOR_SHUFFLE || value->words != 8)
					return 0;
				return args[4] == 0 && args[5] == 1 && args[6] == 2 ? args[2] : 0;
			};
			const uint32_t operands[] = { source(op[2]), source(op[3]) };
			if (!operands[0] || !operands[1])
				continue;
			for (unsigned i = 0; i < 2; ++i) {
				auto factor = definition(operands[i]);
				if (!factor || factor->opcode != OP_LOAD)
					continue;
				const auto *load = module.operands(*factor);
				auto buffer = buffers.find(load[2]);
				if (buffer == buffers.end())
					continue;
				const auto &cb = buffer->second;
				if (named(load[0], "zz_v4float") ? cb.offset % 16 != 0 :
				    !alpha || !named(load[0], "zz_float") || cb.offset % 16 != 12)
					continue;
				auto &item = multipliers[operands[1 - i]];
				if (!item.mask)
					item.buffer = cb;
				const unsigned mask = alpha ? 8 : rgb ? 7 : 15;
				if (item.buffer.slot != cb.slot || item.buffer.offset / 16 != cb.offset / 16 || (item.mask & mask))
					item.mask = UINT32_MAX;
				else
					item.mask |= mask;
			}
		}
	}
	auto term = [&](uint32_t id) -> std::optional<SampleBlends<uint32_t>::Term> {
		auto product = operands(id, OP_VECTOR_TIMES_SCALAR, 4);
		if (!product || !named(product[0], "zz_v4float"))
			return {};
		auto factor = operands(product[3], OP_CONSTANT, 3);
		if (!factor || !named(factor[0], "zz_float"))
			return {};
		auto weight = std::bit_cast<float>(factor[2]);
		if (!std::isfinite(weight))
			return {};
		return SampleBlends<uint32_t>::Term{product[2], weight};
	};
	for (const auto &[id, inst] : definitions) {
		if (inst->opcode != OP_FADD || inst->words != 5)
			continue;
		auto sum = module.operands(*inst);
		auto a = term(sum[2]), b = term(sum[3]);
		if (a && b)
			for (unsigned lane = 0; lane < 4; ++lane)
				blends.record(*a, *b, lane, id);
	}
	auto normals = normal_decodes();
	auto contexts = sample_index->contexts([&](SampleKey key, const SpirvInfo::Sample *sample, std::vector<SampleContext> &result) {
		auto inst = definition(sample->result);
		auto op = module.operands(*inst);
		// An implicit lookup can omit Image Operands or encode an explicit None mask.
		const bool implicit = inst->words == 5 || (inst->words == 6 && op[4] == 0);
		if (!implicit && (inst->words != 7 || (op[4] != 1 && op[4] != 2)))
			return;
		auto uv = definition(op[3]);
		UVTransform transform = InputUV{0, 1};
		if (auto it = choices.find(op[3]); it != choices.end()) {
			const auto &choice = it->second;
			auto zw = operands(choice.yes, OP_VECTOR_SHUFFLE, 6);
			auto xy = operands(choice.no, OP_VECTOR_SHUFFLE, 6);
			if (!zw || !xy || zw[4] != 2 || zw[5] != 3 || xy[4] != 0 || xy[5] != 1)
				return;
			auto first = operands(zw[2], OP_LOAD, 3);
			auto second = operands(xy[2], OP_LOAD, 3);
			if (!first || !second || first[2] != second[2] || !named(first[0], "zz_v4float"))
				return;
			uv = definition(xy[2]);
			transform = SelectedUV{choice.condition};
		} else if (auto product = operands(op[3], OP_VECTOR_TIMES_SCALAR, 4)) {
			auto scale = component(product[3]);
			if (!scale || !named(product[0], "zz_v2float"))
				return;
			transform = *scale;
			uv = definition(product[2]);
		} else if (uv && uv->words == 5 && (uv->opcode == OP_FSUB || uv->opcode == OP_FADD)) {
			const auto *combine = module.operands(*uv);
			if (!named(combine[0], "zz_v2float"))
				return;
			const bool subtract = uv->opcode == OP_FSUB;
			auto base = combine[2], offset = combine[3];
			if (!subtract && operands(base, OP_VECTOR_TIMES_SCALAR, 4))
				std::swap(base, offset);
			auto product = operands(offset, OP_VECTOR_TIMES_SCALAR, 4);
			if (!product || operands(product[2], OP_CONSTANT_COMPOSITE, 4) || operands(product[3], OP_CONSTANT, 3))
				return;
			uv = definition(base);
			transform = subtract ? UVOffset::Subtract : UVOffset::Add;
		}
		if (uv && uv->opcode == OP_VECTOR_SHUFFLE) {
			auto shuffle = module.operands(*uv);
			if (uv->words != 7)
				return;
			uv = definition(shuffle[2]);
			if (shuffle[4] != 0 || shuffle[5] != 1) {
				if (!uv || uv->opcode != OP_LOAD || !std::holds_alternative<InputUV>(transform))
					return;
				auto type = module.operands(*uv)[0];
				const unsigned width = named(type, "zz_v4float") ? 4 : named(type, "zz_v3float") ? 3 : 2;
				if (shuffle[4] >= width || shuffle[5] >= width)
					return;
				transform = InputUV{shuffle[4], shuffle[5]};
			}
		}
		if (!uv || uv->opcode != OP_LOAD)
			return;
		auto input = module.named(module.operands(*uv)[2]);
		constexpr std::string_view prefix = "zz_in_loc";
		if (!input || !input->starts_with(prefix))
			return;
		auto location = DxbcAssembly::number<unsigned>(std::string_view(*input).substr(prefix.size()));
		if (!location || *location >= 31)
			return;
		SampleContext context{key, *location + 1, sample->sequence, transform};
		if (auto it = normals.find(sample->result); it != normals.end())
			context.normal = it->second;
		if (inst->words == 7) {
			auto arg = definition(op[5]);
			if (!arg)
				return;
			const auto *value = module.operands(*arg);
			if (arg->opcode == OP_CONSTANT && arg->words == 4 && named(value[0], "zz_float"))
				context.argument = std::bit_cast<float>(value[2]);
			else if (auto source = component(op[5]); source && !source->lane)
				context.argument = source->row;
			else if (arg->opcode == OP_FADD && arg->words == 5) {
				auto a = component(value[2]), b = component(value[3]);
				if (!a || !b || a->lane || b->lane)
					return;
				context.argument.emplace<BufferSum>(a->row, b->row);
			} else
				return;
		}
		if (!result.empty() && context.forms_pair_with(result.back()))
			if (auto first = sample_index->resolve(result.back().key))
				if (auto blend = blends.find((*first)->result, sample->result)) {
					context.blend_with_previous = blend->weights;
					for (auto [name, value] : stores) {
						if (value != blend->result[0])
							continue;
						if (context.blend_target) {
							context.blend_target.reset();
							break;
						}
						context.blend_target = DxbcAssembly::number<unsigned>(name.substr(std::string_view("zz_out_loc").size()));
					}
				}
		if (auto it = multipliers.find(sample->result); it != multipliers.end() && (it->second.mask == 7 || it->second.mask == 15)) {
			context.multiplier = it->second.buffer.row();
			if (it->second.mask == 7)
				context.mask = "xyz";
		}
		result.push_back(std::move(context));
	});
	if (sequence) {
		SampleContext::link_sequence(contexts, [&](const SampleContext &first, const SampleContext &next, bool consecutive) {
			auto from = definition(sample_index->resolve(first.key).value()->result);
			auto to = definition(sample_index->resolve(next.key).value()->result);
			return consecutive ? sample_operations(from, to) : SampleContext::opaque_interval(to - from - 1);
		});
	}
	return contexts;
}

bool SpirvOutputs::replace_samples(std::string &text, const SpirvInfo &info, const std::vector<std::string> &lines,
	std::span<const SampleReplacement> replacements)
{
	if (!sample_index)
		index_samples(info);
	for (const auto &request : replacements) {
		auto sample = sample_index->resolve(request.source).value_or(nullptr);
		if (!sample || request.replacement < textures)
			return false;
		auto inst = definition(sample->result);
		const auto &line = lines[inst - module.instructions.data()];
		const auto id = std::to_string(sample->result);
		const auto result = "%" + id;
		const auto prefix = SampleReplacement::prefix(id, request.layers);
		std::string select;
		if (request.layers > 1) {
			const auto previous = SampleReplacement::prefix(id, request.layers - 1);
			select = std::format("{0} = OpSelect %zz_v4float {1}condition {1}replacement {1}original", result, previous);
		}
		const auto &fallback = request.layers > 1 ? select : line;
		const auto at = text.find("\n" + fallback + "\n");
		if (at == text.npos)
			return false;
		const auto pair = "%" + std::to_string(module.operands(*inst)[2]);
		const auto split = line.find(" " + pair + " ");
		if (split == line.npos || !line.starts_with(result + " = "))
			return false;
		auto code = std::format(
			"{0}original{1}\n"
			"{0}image = OpLoad %zz_image2d_float %t{2}\n"
			"{0}size = OpImageQuerySizeLod %zz_v2int {0}image {0}zero\n"
			"{0}width = OpCompositeExtract %zz_int {0}size 0\n"
			"{0}active = OpINotEqual %zz_bool {0}width {0}zero\n"
			"{0}condition = OpCompositeConstruct %zz_v4bool {0}active {0}active {0}active {0}active\n"
			"{0}pair = OpSampledImage %zz_sampled_image2d_float {0}image %{3}\n"
			"{0}replacement{4} {0}pair{5}\n"
			"{6} = OpSelect %zz_v4float {0}condition {0}replacement {0}original",
			prefix, fallback.substr(result.size()), request.replacement, sample->sampler,
			line.substr(result.size(), split - result.size()), line.substr(split + 1 + pair.size()), result);
		text.replace(at + 1, fallback.size(), code);
		const auto global = text.find("@zz_globals\n");
		if (global == text.npos)
			return false;
		text.insert(global, prefix + "zero = OpConstant %zz_int 0\n");
	}
	return true;
}

struct Wanted {
	std::string name;
	std::string definition;
};

// The types the patterns can count on, those an earlier one is made of first
std::vector<Wanted> wanted_types(const std::vector<SpirvDeclaration> &declarations)
{
	static const char *const scalars[] = { "bool", "int", "uint", "float" };
	std::vector<Wanted> types = {
		{ "zz_void", "OpTypeVoid" },
		{ "zz_bool", "OpTypeBool" },
		{ "zz_int", "OpTypeInt 32 1" },
		{ "zz_uint", "OpTypeInt 32 0" },
		{ "zz_float", "OpTypeFloat 32" },
	};
	for (int n = 2; n <= 4; n++)
		for (auto scalar : scalars)
			types.push_back({ "zz_v" + std::to_string(n) + scalar,
				std::string("OpTypeVector %zz_") + scalar + " " + std::to_string(n) });

	const bool samplers = std::ranges::contains(declarations, SpirvDeclarationKind::SAMPLER, &SpirvDeclaration::kind);
	if (samplers) {
		types.push_back({ "zz_sampler", "OpTypeSampler" });
		types.push_back({ "zz_ptr_UniformConstant_sampler", "OpTypePointer UniformConstant %zz_sampler" });
	}
	for (auto kind : {SpirvDeclarationKind::TEXTURE2D, SpirvDeclarationKind::TEXTURE2DARRAY,
	                  SpirvDeclarationKind::TEXTURECUBE, SpirvDeclarationKind::FLOAT_BUFFER, SpirvDeclarationKind::RAW_UAV_READ}) {
		auto texture = std::ranges::find(declarations, kind, &SpirvDeclaration::kind);
		if (texture == declarations.end())
			continue;
		const std::string name = texture->image_type();
		const bool raw = kind == SpirvDeclarationKind::RAW_UAV_READ;
		const auto dim = raw || kind == SpirvDeclarationKind::FLOAT_BUFFER ? "Buffer 0 0" :
			kind == SpirvDeclarationKind::TEXTURECUBE ? "Cube 0 0" :
			kind == SpirvDeclarationKind::TEXTURE2DARRAY ? "2D 0 1" : "2D 0 0";
		types.push_back({ "zz_" + name, std::string(raw ? "OpTypeImage %zz_uint " : "OpTypeImage %zz_float ") + dim + " 0 1 Unknown" });
		types.push_back({ "zz_ptr_UniformConstant_" + name, "OpTypePointer UniformConstant %zz_" + name });
		if (texture->texture() && (samplers || kind != SpirvDeclarationKind::TEXTURE2D))
			types.push_back({ "zz_sampled_" + name, "OpTypeSampledImage %zz_" + name });
	}
	if (std::ranges::contains(declarations, SpirvDeclarationKind::RAW_UAV_WRITE, &SpirvDeclaration::kind)) {
		types.push_back({ "zz_storagebuffer_uint", "OpTypeImage %zz_uint Buffer 0 0 0 2 R32ui" });
		types.push_back({ "zz_ptr_UniformConstant_storagebuffer_uint", "OpTypePointer UniformConstant %zz_storagebuffer_uint" });
	}
	if (std::ranges::contains(declarations, SpirvDeclarationKind::INI_PARAMS, &SpirvDeclaration::kind))
		types.push_back({ "zz_ptr_Uniform_v4float", "OpTypePointer Uniform %zz_v4float" });
	return types;
}

// The text of the module with the names, the declarations and the places the
// patterns can count on
bool make_prelude(const Module &module, const std::vector<std::string> &lines,
		const std::vector<SpirvDeclaration> &declarations, unsigned ini_params, std::string *text, std::string *why)
{
	std::string annotations, globals, interface_ids;
	size_t first_global = SIZE_MAX, first_function = SIZE_MAX, memory_model = SIZE_MAX, last_capability = SIZE_MAX;
	size_t i, entry_function = SIZE_MAX;
	bool image_query = false, buffers = false, storage = false;

	for (i = 0; i < module.instructions.size(); i++) {
		uint32_t opcode = module.instructions[i].opcode;

		if (opcode == OP_CAPABILITY)
			last_capability = i;
		if (opcode == OP_MEMORY_MODEL)
			memory_model = i;
		if (first_global == SIZE_MAX && !is_preamble(opcode) && !is_annotation(opcode))
			first_global = i;
		if (opcode == OP_FUNCTION) {
			if (first_function == SIZE_MAX)
				first_function = i;
			if (module.operands(module.instructions[i])[1] == module.entry)
				entry_function = i;
		}
	}
	if (!module.entry || entry_function == SIZE_MAX || memory_model == SIZE_MAX || first_global > first_function) {
		*why = "no entry point function";
		if (!module.entry && module.entry_name)
			*why += std::string(" named ") + module.entry_name + " for the stage";
		return false;
	}

	for (const Wanted &type : wanted_types(declarations)) {
		if (!module.taken.count(type.name))
			globals += std::string("%") + type.name + " = " + type.definition + "\n";
	}
	for (const SpirvDeclaration &declaration : declarations) {
		std::string name = declaration.variable();
		std::string set = " DescriptorSet " + std::to_string(SET_PLACEHOLDER) + "\n";
		std::string binding = " Binding " + std::to_string(SpirvPatchBinding(declaration, module.execution_model == EXECUTION_MODEL_VERTEX)) + "\n";

		annotations += "OpDecorate %" + name + set + "OpDecorate %" + name + binding;
		switch (declaration.kind) {
			case SpirvDeclarationKind::INI_PARAMS:
				annotations += "OpDecorate %zz_iniparams_array ArrayStride 16\n"
					"OpMemberDecorate %zz_iniparams_block 0 Offset 0\n"
					"OpDecorate %zz_iniparams_block Block\n";
				globals += "%zz_iniparams_count = OpConstant %zz_uint " + std::to_string(ini_params ? ini_params : 1) + "\n"
					"%zz_iniparams_array = OpTypeArray %zz_v4float %zz_iniparams_count\n"
					"%zz_iniparams_block = OpTypeStruct %zz_iniparams_array\n"
					"%zz_ptr_Uniform_iniparams_block = OpTypePointer Uniform %zz_iniparams_block\n"
					"%" + name + " = OpVariable %zz_ptr_Uniform_iniparams_block Uniform\n";
				break;
			case SpirvDeclarationKind::RAW_UAV_WRITE:
				globals += "%" + name + " = OpVariable %zz_ptr_UniformConstant_storagebuffer_uint UniformConstant\n";
				storage = true;
				image_query = true;
				break;
			case SpirvDeclarationKind::TEXTURE2D:
			case SpirvDeclarationKind::TEXTURE2DARRAY:
			case SpirvDeclarationKind::TEXTURECUBE:
			case SpirvDeclarationKind::FLOAT_BUFFER:
			case SpirvDeclarationKind::RAW_UAV_READ:
				globals += "%" + name + " = OpVariable %zz_ptr_UniformConstant_" + declaration.image_type() + " UniformConstant\n";
				image_query |= declaration.kind != SpirvDeclarationKind::FLOAT_BUFFER;
				buffers |= !declaration.texture();
				break;
			case SpirvDeclarationKind::SAMPLER:
				globals += "%" + name + " = OpVariable %zz_ptr_UniformConstant_sampler UniformConstant\n";
				break;
		}
		interface_ids += " %" + name;
	}
	globals += "@zz_globals\n";

	text->clear();
	for (i = 0; i < module.instructions.size(); i++) {
		const std::string &line = lines[i];

		if (i == memory_model && !module.glsl)
			*text += "%zz_glsl = OpExtInstImport \"GLSL.std.450\"\n";
		if (i == first_global)
			*text += annotations;
		if (i == first_function)
			*text += globals;

		if (module.instructions[i].opcode == OP_ENTRY_POINT && module.operands(module.instructions[i])[1] == module.entry
		    && module.code[1] >= 0x00010400) {
			// From 1.4 the interface of an entry point has every global
			// variable it uses
			*text += line + interface_ids + "\n";
		} else {
			*text += line + "\n";
		}

		if (i == last_capability && image_query && !module.image_query)
			*text += "OpCapability ImageQuery\n";
		if (i == last_capability && buffers && !module.sampled_buffer)
			*text += "OpCapability SampledBuffer\n";
		if (i == last_capability && storage && !module.image_buffer)
			*text += "OpCapability ImageBuffer\n";

		if (i == entry_function) {
			size_t label, j;

			// A block of our own comes first, with the variables of the
			// function, which have to be in the first: what the shader
			// had as its first stays as it was, OpPhi that name it too
			for (label = i + 1; label < module.instructions.size() && module.instructions[label].opcode == OP_FUNCTION_PARAMETER; label++)
				*text += lines[label] + "\n";
			if (label >= module.instructions.size() || module.instructions[label].opcode != OP_LABEL) {
				*why = "the entry point function has no block";
				return false;
			}
			*text += "%zz_entry = OpLabel\n";
			for (j = label + 1; j < module.instructions.size(); j++) {
				uint32_t opcode = module.instructions[j].opcode;

				if (opcode != OP_VARIABLE && opcode != OP_LINE && opcode != OP_NO_LINE)
					break;
				*text += lines[j] + "\n";
			}
			*text += "@zz_entry\n";
			*text += "OpBranch %" + std::to_string(module.operands(module.instructions[label])[0]) + "\n";
			*text += lines[label] + "\n";
			i = j - 1;
		}
	}
	return true;
}

SpirvPatchOutcome patch_failure(SpirvError error)
{
	return error == SpirvError::Transient ? SpirvPatchOutcome::TRANSIENT : SpirvPatchOutcome::FAILED;
}

// How the module passes the validator, if it does at all
std::expected<SpirvLayoutRules, SpirvPatchOutcome> layout_rules_of(std::span<const uint32_t> code, std::string &why)
{
	std::string error, first;

	for (int i = 0; i < SPIRV_LAYOUT_COUNT; i++) {
		auto rules = static_cast<SpirvLayoutRules>(i);
		auto status = SpirvValidate(code.data(), code.size(), rules, &error);
		if (status)
			return rules;
		if (status.error() == SpirvError::Transient) {
			why = std::move(error);
			return std::unexpected(SpirvPatchOutcome::TRANSIENT);
		}
		if (first.empty())
			first = error;
	}
	why = "the shader as it is does not pass the validator: " + first;
	return std::unexpected(SpirvPatchOutcome::FAILED);
}

bool patch_sample(std::string &text, uint32_t result_id, const ShaderRegexPattern &pattern,
		const std::string &replacement, ShaderRegexScratch &scratch)
{
	const auto result = std::to_string(result_id);
	const auto definition = "\n%" + result + " = ";
	auto pos = text.find(definition);
	if (pos != text.npos && std::string_view(text).substr(pos + definition.size()).starts_with("OpFunctionCall "))
		pos = text.find("\n" + SpirvColorInput(result) + " = ");
	if (pos == text.npos)
		return false;
	++pos;
	const auto length = text.find('\n', pos) - pos;
	auto instruction = text.substr(pos, length);
	if (!pattern.patch_with(&instruction, replacement, scratch))
		return false;
	text.replace(pos, length, instruction);
	return true;
}

bool patch_output_stores(std::string &text, const ShaderRegexPattern &pattern, const std::string &replacement,
		ShaderRegexScratch &scratch)
{
	// The shared emission values dominate only the entry point. Each store needs its own SSA IDs.
	const auto entry = text.find("\n@zz_entry\n");
	const auto end = text.find("\nOpFunctionEnd", entry);
	if (end == text.npos)
		return false;
	std::string patched;
	size_t copied = 0;
	for (auto pos = entry; (pos = text.find("\nOpStore %zz_out_loc", pos)) < end; ) {
		const auto start = pos + 1;
		pos = text.find('\n', start);
		auto instruction = text.substr(start, pos - start);
		auto replace = replacement;
		substitute_shader_regex_temp(replace, "store", std::to_string(start));
		if (!pattern.patch_with(&instruction, replace, scratch))
			continue;
		patched.append(text, copied, start - copied);
		patched += instruction;
		copied = pos;
	}
	if (!copied)
		return false;
	patched.append(text, copied);
	text.swap(patched);
	return true;
}

SpirvPatchOutcome patch(std::span<const uint32_t> code, const char *stage, const char *entry,
		const SpirvPatchCandidates &candidates, const std::string *shader_declarations, std::span<const MaterialAlias> aliases, unsigned ini_params,
		bool keep_text, SpirvPatched *patched, std::string *why)
{
	std::vector<SpirvDeclaration> declarations;
	std::vector<std::string> lines;
	std::string raw, text, error, out;
	size_t start, end;

	*patched = SpirvPatched();
	why->clear();
	TextureSlots load_alpha;
	auto collect = [&](const ShaderRegexGroup *group) {
		SpirvCollectLoadAlphaSlots(*group, load_alpha);
		for (const SpirvDeclaration &declaration : group->spirv_declarations) {
			if (!std::ranges::contains(declarations, declaration))
				declarations.push_back(declaration);
		}
	};
	for (const SpirvPatchCandidate &candidate : candidates) {
		collect(candidate.group);
		if (candidate.group->projection)
			for (auto provider : candidate.group->projection->providers)
				collect(provider);
	}
	if (load_alpha.any() && !std::ranges::contains(declarations, SpirvDeclarationKind::INI_PARAMS, &SpirvDeclaration::kind))
		declarations.push_back({SpirvDeclarationKind::INI_PARAMS, 0});
	std::ranges::sort(declarations, {}, [](const auto &d) { return SpirvPatchBinding(d); });

	const auto &names = ShaderFingerprint::StageNames;
	auto model = std::ranges::find(names, stage);
	if (model == std::end(names)) {
		*why = "unknown shader stage";
		return SpirvPatchOutcome::FAILED;
	}
	auto parsed = parse(code, entry, uint32_t(model - names));
	if (!parsed) {
		*why = parsed.error();
		return SpirvPatchOutcome::FAILED;
	}
	Module &module = *parsed;
	if (auto status = SpirvDisassemble(code.data(), code.size(), false, &raw, &error); !status) {
		*why = "could not be disassembled: " + error;
		return patch_failure(status.error());
	}
	for (start = 0; start < raw.size(); start = end + 1) {
		end = raw.find('\n', start);
		if (end == std::string::npos)
			end = raw.size();
		if (end > start)
			lines.push_back(raw.substr(start, end - start));
	}
	if (lines.size() != module.instructions.size()) {
		*why = "the text is not a line an instruction";
		return SpirvPatchOutcome::FAILED;
	}
	name_ids(&module);
	for (std::string &line : lines)
		line = rename_ids(line, module);
	if (!make_prelude(module, lines, declarations, ini_params + load_alpha.any(), &text, why))
		return SpirvPatchOutcome::FAILED;
	if (keep_text)
		patched->before = text;

	// Select original instruction IDs before any group inserts additional samples.
	SpirvInfo info;
	constexpr auto limit = PixelMapPatch::sample_limit;
	std::array<const SpirvInfo::Sample *, 2 * limit> samples{};
	std::optional<SpirvOutputs> outputs;
	std::optional<std::string> inferred_normal;
	std::vector<const ShaderRegexGroup *> inferred;
	ShaderPatchInference inference_state;
	std::string sampler_variable;
	std::array<uint32_t, 16> sampler_variables{};
	const bool projecting = std::ranges::any_of(candidates, [](const auto &item) { return item.group->projection.has_value(); });
	const bool infer = std::ranges::any_of(candidates, [](const auto &item) { return item.group->inference; });
	const bool infer_samples = std::ranges::any_of(candidates, [](const auto &item) { return item.group->infers_samples(); });
	const bool infer_buffers = std::ranges::any_of(candidates, [](const auto &item) {
		return item.group->inference == ShaderRegexGroup::GuardInstruction || item.group->inference == ShaderRegexGroup::TransformNormal ||
			item.group->inference == ShaderRegexGroup::NormalizeVector || item.group->inference == ShaderRegexGroup::TranslateVertex ||
			item.group->inference == ShaderRegexGroup::TransformVertex || item.group->inference == ShaderRegexGroup::MatrixProduct;
	});
	std::vector<SpirvBufferAccess> accesses;
	if (projecting || infer || std::ranges::any_of(candidates, [](const auto &item) { return item.group->spirv_sample_key.has_value(); })) {
		SpirvReflect(code.data(), code.size(), &info, infer_samples || infer_buffers ? &accesses : nullptr);
		unsigned slot = 0;
		for (const auto &binding : info.bindings)
			if (binding.is_sampler() && slot < sampler_variables.size())
				sampler_variables[slot++] = binding.sampler_variable;
		if (projecting && slot == 1 && sampler_variables[0])
			sampler_variable = "%" + std::to_string(sampler_variables[0]);
		unsigned biased = 0, index = 0;
		for (const auto &sample : info.samples) {
			if (sample.biased && biased < limit)
				samples[biased++] = &sample;
			if (index < limit)
				samples[limit + index++] = &sample;
		}
	}

	ShaderRegexScratch scratch;
	std::vector<const ShaderRegexGroup *> applied_groups;
	size_t unchanged = 0;
	std::vector<SpirvDeclaration> projected_resources;
	TextureSlots applied_slots;
	unsigned next_ordinal = candidates.empty() ? 0 : candidates.back().ordinal + 1;
	ColorPatchChain colors(applied_groups, [&](const ShaderPatch &program, auto) {
		auto trial = text;
		if (!PatchSpirvProgram(trial, program, next_ordinal, ini_params))
			return false;
		text.swap(trial);
		++next_ordinal;
		return true;
	});
	for (const SpirvPatchCandidate &candidate : candidates) {
		if (colors.queue(*candidate.group))
			continue;
		if (candidate.group->inference) {
			inferred.push_back(candidate.group);
			continue;
		}
		const auto slot = candidate.group->spirv_material_slot;
		if (slot && applied_slots.contains(*slot))
			continue;
		std::string saved = text, replace;
		bool applied = !candidate.group->translated || PatchSpirvProgram(text, *candidate.group->translated, candidate.ordinal, ini_params);

		for (auto &entry : candidate.group->spirv_patterns) {
			const auto &pattern = entry.second;

			if (pattern.do_replace) {
				replace = pattern.replace;
				for (const std::string &temp : candidate.group->temp_regs)
					substitute_shader_regex_temp(replace, temp, "%zz" + std::to_string(candidate.ordinal) + "_" + temp);
				if (candidate.group->spirv_sample_key && entry.first == L"SpirvPatternSample") {
					const auto *sample = samples[*candidate.group->spirv_sample_key];
					applied = sample && sample->sampler;
					if (applied) {
						substitute_shader_regex_temp(replace, "sampler", "%" + std::to_string(sample->sampler));
						applied = patch_sample(text, sample->result, pattern, replace, scratch);
					}
				} else if (candidate.group->spirv_color_sample && entry.first == L"SpirvPatternB") {
					unsigned index = 0;
					applied = false;
					for (const auto &instruction : module.instructions) {
						if ((instruction.opcode == OP_IMAGE_SAMPLE_IMPLICIT_LOD || instruction.opcode == OP_IMAGE_SAMPLE_EXPLICIT_LOD) &&
						    index++ == *candidate.group->spirv_color_sample) {
							applied = instruction.words >= 5 && patch_sample(text, module.operands(instruction)[1], pattern, replace, scratch);
							break;
						}
					}
				} else if (candidate.group->spirv_material_slot && entry.first.starts_with(L"SpirvPatternOutput"))
					applied = patch_output_stores(text, pattern, replace, scratch);
				else
					applied = pattern.patch_with(&text, replace, scratch);
			} else {
				applied = pattern.matches(text, scratch);
			}
			if (!applied)
				break;
		}
		if (applied && candidate.group->projection) {
			const auto &projection = *candidate.group->projection;
			if ((projection.normal || projection.sample || projection.uv) && !outputs)
				outputs.emplace(module);
			SpirvProjectionInputs inputs;
			inputs.sampler = sampler_variable;
			if (projection.normal) {
				if (!inferred_normal)
					inferred_normal = outputs->octahedral_normal();
				if (inferred_normal->empty()) {
					text.swap(saved);
					continue;
				}
				inputs.normal = *inferred_normal;
			}
			const auto prefix = "%zz" + std::to_string(candidate.ordinal) + "_";
			applied = ApplyShaderProjections(*shader_declarations, *candidate.group, candidate.group->projection->providers,
					applied_groups, G->IniParamsReg, scratch,
					[&](const ShaderPatch &program) {
				if (program.reads_sample && !outputs->color_sample(program.colors.begin()->first, inputs))
					return false;
				auto trial = text;
				if (!program.sample_overrides.empty()) {
					if (!outputs)
						outputs.emplace(module);
					if (!outputs->replace_samples(trial, info, lines, program.sample_overrides))
						return false;
					inference_state.commit(*shader_declarations, program.sample_overrides);
				} else if (!PatchSpirvProgram(trial, program, next_ordinal, ini_params, prefix, inputs))
					return false;
				projected_resources.append_range(program.resources);
				text.swap(trial);
				++next_ordinal;
				return true;
			});
			if (!applied)
				text.swap(saved);
			continue;
		}
		if (applied) {
			// The standalone patch tool uses an unnamed group to request the assembled prelude.
			if (!candidate.group->ini_section.empty() && candidate.group->spirv_declarations.empty() && text == saved)
				++unchanged;
			applied_groups.push_back(candidate.group);
			if (slot)
				applied_slots.include(*slot);
		} else
			text = saved;
	}
	colors.flush();
	const auto textures = std::ranges::count_if(info.bindings, &SpirvBinding::is_view);
	if (!inferred.empty() && !strcmp(stage, "vs")) {
		if (applied_groups.empty()) {
			outputs.emplace(module).index_buffers(info, accesses);
			auto patch = InferVertexPatch(*shader_declarations, text, outputs->vertex_sites(lines), inferred, scratch);
			if (patch && std::ranges::none_of(patch->program->resources, [&](auto resource) {
				    return resource.srv() && resource.reg < textures;
			    })) {
				if (!patch->site.rows.empty())
					outputs->bind_vertex_rows(patch->site, std::ranges::find(lines, patch->site.instruction) - lines.begin());
				auto trial = text;
				if (PatchSpirvProgram(trial, *patch->program, next_ordinal, ini_params, {}, {.vertex = &patch->site})) {
					text.swap(trial);
					projected_resources.append_range(patch->program->resources);
					applied_groups.push_back(patch->provider);
				}
			}
		}
	} else if (!inferred.empty()) {
		const bool guards_needed = std::ranges::contains(inferred, ShaderRegexGroup::GuardInstruction, &ShaderRegexGroup::inference);
		if (infer_samples || infer_buffers) {
			if (!outputs)
				outputs.emplace(module);
			if (!accesses.empty())
				outputs->index_buffers(info, accesses);
		}
		std::vector<SampleContext> contexts;
		const bool needs_transform = std::ranges::contains(inferred, ShaderRegexGroup::TransformNormal, &ShaderRegexGroup::inference);
		const bool needs_unit = std::ranges::contains(inferred, ShaderRegexGroup::NormalizeVector, &ShaderRegexGroup::inference);
		if (infer_samples || needs_transform || needs_unit)
			contexts = outputs->contexts(info, std::ranges::contains(inferred, ShaderRegexGroup::SelectSamples, &ShaderRegexGroup::inference));
		std::vector<GuardSite> guards;
		if (guards_needed)
			guards = outputs->guard_sites(lines);
		ShaderCandidates<ConstantBufferRow, SpirvNormalTransform> transforms;
		if (needs_transform) {
			transforms = outputs->normal_transforms();
			if (transforms.shapes.empty() && std::ranges::contains(inferred, ShaderRegexGroup::InitializeNormal, &ShaderRegexGroup::inference))
				if (auto view = outputs->view_transform(*shader_declarations, inferred, scratch))
					transforms.add(view->first, std::move(*view));
		}
		ShaderCandidates<VectorNormalization, uint32_t> units;
		if (needs_unit)
			units = outputs->unit_vectors();
		inference_state.compose(*shader_declarations, contexts, contexts, aliases, guards, transforms.shapes, units.shapes,
			inferred, applied_groups, scratch,
			[&](std::span<const ShaderPatch> programs) {
				auto trial = text;
				for (const auto &program : programs) {
					if (program.sample_overrides.empty() && std::ranges::any_of(program.resources, [&](auto resource) {
							return resource.srv() && resource.reg < textures;
						}))
						return false;
					if (program.sample_update) {
						auto source = outputs->sample_index->resolve(program.sample_update->source).value_or(nullptr);
						if (!source)
							return false;
						auto inst = outputs->definition(source->result);
						if (!trial.contains("\n" + lines[inst - module.instructions.data()] + "\n"))
							return false;
						const auto sampler = "%" + std::to_string(source->sampler);
						SpirvProjectionInputs inputs{.sampler = sampler, .sample = "%" + std::to_string(source->result),
							.uv = "%" + std::to_string(module.operands(*inst)[3])};
						if (inst->words == 7)
							inputs.argument = "%" + std::to_string(module.operands(*inst)[5]);
						if (auto key = program.sample_update->previous) {
							auto first = outputs->sample_index->resolve(*key).value_or(nullptr);
							if (!first)
								return false;
							auto lookup = outputs->definition(first->result);
							if (!trial.contains("\n" + lines[lookup - module.instructions.data()] + "\n"))
								return false;
							auto blend = outputs->blends.find(first->result, source->result);
							inputs.blend_samples = {"%" + std::to_string(first->result), inputs.sample};
							inputs.sample = "%" + std::to_string(blend->result[0]);
						}
						if (!PatchSpirvProgram(trial, program, next_ordinal++, ini_params, {}, inputs))
							return false;
					} else if (program.sample_overrides.empty()) {
						SpirvProjectionInputs inputs{.sampler_variables = sampler_variables};
						SpirvNormalTransform basis{};
						if (program.normalized_basis) {
							auto found = std::ranges::find_if(accesses, [&](const auto &access) {
								return access.matrix_type && outputs->buffers.at(access.pointer).row() == *program.normalized_basis;
							});
							if (found == accesses.end())
								return false;
							basis.first = *program.normalized_basis;
							basis.normal = units.sources[*program.normal_source];
							basis.pointers[0] = found->pointer;
							basis.matrix_type = found->matrix_type;
							basis.row_major = found->row_major;
							inputs.transform = &basis;
						} else if (program.normal_source)
							inputs.transform = &transforms.sources[*program.normal_source];
						if (inputs.transform && !std::ranges::all_of(program.colors, [&](const auto &output) {
							    return outputs->available_at_store(inputs.transform->normal, output.first);
						    }))
							return false;
						if (!PatchSpirvProgram(trial, program, next_ordinal++, ini_params, {}, inputs))
							return false;
					} else if (!outputs->replace_samples(trial, info, lines, program.sample_overrides))
						return false;
				}
				projected_resources.append_range(programs.front().resources);
				text.swap(trial);
				return true;
			});
	}
	if (applied_groups.empty() && !candidates.empty())
		return SpirvPatchOutcome::NO_MATCH;
	for (const auto *group : applied_groups)
		patched->groups.push_back(group->ini_section);
	if (unchanged && unchanged == applied_groups.size())
		return SpirvPatchOutcome::MATCH_ONLY;

	for (start = 0; start < text.size(); start = end + 1) {
		end = text.find('\n', start);
		if (end == std::string::npos)
			end = text.size();
		size_t first = text.find_first_not_of(" \t", start);
		if (first < end && !text.compare(first, 4, "@zz_"))
			continue;
		out.append(text, start, end - start);
		out += '\n';
	}
	if (keep_text)
		patched->after = out;

	auto rules = layout_rules_of(code, *why);
	if (!rules)
		return rules.error();
	if (auto status = SpirvAssemble(out, code[1], true, &patched->code, &error); !status) {
		*why = "could not be assembled: " + error;
		return patch_failure(status.error());
	}
	for (start = 5; start < patched->code.size(); start += patched->code[start] >> 16) {
		const uint32_t *word = &patched->code[start];

		if (!(word[0] >> 16))
			break;
		if ((word[0] & 0xffff) == OP_DECORATE && (word[0] >> 16) == 4 && word[2] == DECORATION_DESCRIPTOR_SET
		    && word[3] == SET_PLACEHOLDER) {
			patched->set_words.push_back(start + 3);
			patched->code[start + 3] = 0;
		}
	}
	if (auto status = SpirvValidate(patched->code.data(), patched->code.size(), *rules, &error); !status) {
		*why = "the patched shader does not pass the validator: " + error;
		return patch_failure(status.error());
	}
	// The prelude includes every candidate. Projected updates can use a subset of their declarations.
	for (const SpirvDeclaration &declaration : declarations) {
		if (std::ranges::contains(projected_resources, declaration) ||
		    std::ranges::any_of(applied_groups, [&](const ShaderRegexGroup *group) {
			    return !group->projection_provider &&
				    std::ranges::contains(group->spirv_declarations, declaration);
		    }))
			patched->declarations.push_back(declaration);
	}
	if (std::ranges::contains(patched->declarations, SpirvDeclarationKind::RAW_UAV_WRITE, &SpirvDeclaration::kind)) {
		for (const auto *group : applied_groups) {
			if (std::ranges::any_of(group->spirv_patterns, [](const auto &p) { return p.second.do_replace; })) {
				*why = "native SPIR-V replacements cannot share a translated writable buffer";
				return SpirvPatchOutcome::FAILED;
			}
		}
		for (auto binding : patched->declarations) {
			if (binding.kind == SpirvDeclarationKind::RAW_UAV_READ &&
			    std::ranges::contains(patched->declarations, SpirvDeclaration{SpirvDeclarationKind::RAW_UAV_WRITE, binding.reg})) {
				*why = "a raw buffer cannot have separate read-only and writable bindings";
				return SpirvPatchOutcome::FAILED;
			}
		}
	}
	return SpirvPatchOutcome::PATCHED;
}

}

std::optional<VertexTransfer> VertexTransfer::from_spirv(std::span<const uint32_t> code)
{
	SpirvInfo info;
	std::vector<SpirvBufferAccess> accesses;
	SpirvReflect(code.data(), code.size(), &info, &accesses);
	if (!info.valid || info.entry_count != 1 || info.in.size() != 2 || info.out.size() != 2 ||
	    info.bindings.size() != 2 || !std::ranges::all_of(info.bindings, [](auto &b) { return b.kind == SPIRV_UBO; }))
		return {};
	std::ranges::sort(info.in, {}, &SpirvVarying::location);
	std::ranges::sort(info.out, {}, &SpirvVarying::location);
	if (info.in[0].components != 3 || info.in[1].components != 2 ||
	    info.out[0].components != 2 || info.out[1].components != 4)
		return {};
	auto module = parse(code, info.entry.c_str(), EXECUTION_MODEL_VERTEX);
	if (!module)
		return {};
	name_ids(&*module);
	if (!module->entry || std::ranges::count(module->instructions, OP_LABEL, &Instruction::opcode) != 1)
		return {};
	SpirvOutputs ops(*module);
	ops.index_buffers(info, accesses);
	VertexTransfer transfer{{}, {}, info.in[0].location, info.in[1].location, 0,
		info.out[0].location + 1, info.out[1].location + 1};
	uint32_t clip = 0, uv = 0, extra = 0;
	const auto coord_name = std::format("zz_out_loc{}", info.out[0].location);
	const auto extra_name = std::format("zz_out_loc{}", info.out[1].location);
	for (const auto &inst : module->instructions) {
		if (inst.opcode != OP_STORE)
			continue;
		const auto op = module->operands(inst);
		if (inst.words != 3)
			return {};
		if (!clip && ops.named(op[0], "zz_out_Position"))
			clip = op[1];
		else if (!uv && ops.named(op[0], coord_name))
			uv = op[1];
		else if (!extra && ops.named(op[0], extra_name))
			extra = op[1];
		else
			return {};
	}
	auto input = [&](uint32_t id, unsigned location) {
		auto load = ops.operands(id, OP_LOAD, 3);
		return load && ops.named(load[2], std::format("zz_in_loc{}", location));
	};
	auto zero = ops.operands(extra, OP_CONSTANT_COMPOSITE, 6);
	if (!input(uv, transfer.uv) || !zero || !ops.named(zero[0], "zz_v4float") ||
	    !std::ranges::all_of(std::span(zero + 2, 4), [&](auto v) { return ops.literal(v) == 0.0f; }))
		return {};
	uint32_t sum = clip;
	for (bool object : {false, true}) {
		auto &rows = object ? transfer.object : transfer.scene;
		uint32_t source = 0;
		if (object) {
			auto add = ops.operands(sum, OP_FADD, 4);
			if (!add)
				return {};
			auto offset = ops.row(add[3]);
			if (!offset)
				return {};
			rows[3] = *offset;
			sum = add[2];
		}
		for (unsigned step = object ? 2 : 3; step; --step) {
			auto mad = ops.operands(sum, OP_EXT_INST, 7);
			if (!mad || !ops.named(mad[2], "zz_glsl") || mad[3] != GLSL_FMA)
				return {};
			auto row = ops.row(mad[4]);
			auto splat = ops.operands(mad[5], OP_VECTOR_SHUFFLE, 8);
			const unsigned axis = step == 1 ? 0 : step;
			if (!row || !splat || splat[2] != splat[3] || (source && source != splat[2]) ||
			    !std::ranges::all_of(std::span(splat + 4, 4), [&](auto v) { return v == axis; }))
				return {};
			source = splat[2];
			rows[step] = *row;
			sum = mad[6];
		}
		auto mul = ops.operands(sum, OP_VECTOR_TIMES_SCALAR, 4);
		auto factor = mul ? ops.operands(mul[3], OP_COMPOSITE_EXTRACT, 4) : nullptr;
		if (!factor || factor[2] != source || factor[3] != 1)
			return {};
		auto row = ops.row(mul[2]);
		if (!row)
			return {};
		rows[0] = *row;
		sum = source;
	}
	if (!input(sum, transfer.position))
		return {};
	return transfer;
}

void SpirvCollectLoadAlphaSlots(const ShaderRegexGroup &group, TextureSlots &slots)
{
	if (group.translated) {
		const auto &values = group.translated->values;
		for (const auto &value : values) {
			if (value.op == ShaderPatch::Op::Component && value.b == 3 && values[value.a - 1].op == ShaderPatch::Op::Load)
				slots.include(values[value.a - 1].a);
		}
	} else if (group.projection_provider || group.inference) {
		// The final instructions depend on the matched game shader.
		for (const auto &declaration : group.spirv_declarations)
			if (declaration.kind == SpirvDeclarationKind::TEXTURE2D)
				slots.include(declaration.reg);
	}
}

uint32_t SpirvPatchBinding(const SpirvDeclaration &declaration, bool vertex)
{
	constexpr auto after_samplers = 1 + D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT + D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT;
	switch (declaration.kind) {
		case SpirvDeclarationKind::INI_PARAMS:
			return 0;
		case SpirvDeclarationKind::TEXTURE2D:
			return 1 + declaration.reg;
		case SpirvDeclarationKind::TEXTURE2DARRAY:
			return after_samplers + declaration.reg;
		case SpirvDeclarationKind::TEXTURECUBE:
			return after_samplers + D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT + declaration.reg;
		case SpirvDeclarationKind::FLOAT_BUFFER:
			return after_samplers + (vertex ? 3 : 2) * D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT + declaration.reg;
		case SpirvDeclarationKind::RAW_UAV_READ:
			return after_samplers + 4 * D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT + declaration.reg;
		case SpirvDeclarationKind::RAW_UAV_WRITE:
			return after_samplers + 4 * D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT + D3D11_1_UAV_SLOT_COUNT + declaration.reg;
	}
	return 1 + D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT + declaration.reg;
}

static bool matches_stage(const ShaderRegexGroup &group, const char *stage)
{
	size_t length = strlen(stage);
	return std::any_of(group.shader_models.begin(), group.shader_models.end(), [&](const std::string &model) {
		return !model.compare(0, length, stage) && model[length] == '_';
	});
}

static bool matches_declarations(const ShaderRegexGroup &group, const std::string *declarations, ShaderRegexScratch &scratch)
{
	if (group.projection && (!declarations || group.projection->providers.empty()))
		return false;
	if (!group.spirv() && !group.translated && !group.inference)
		return false;
	if (group.inference)
		return declarations && group.inference_matches(*declarations, scratch);
	if (group.translated)
		return declarations && group.translated->matches(*declarations, scratch);
	if (declarations) {
		for (auto &pattern : group.patterns) {
			if (!pattern.second.matches(*declarations, scratch))
				return false;
		}
	}
	return true;
}

bool SpirvGroupMatches(const ShaderRegexGroup &group, const char *stage, const std::string *declarations, ShaderRegexScratch &scratch)
{
	return matches_stage(group, stage) && matches_declarations(group, declarations, scratch);
}

SpirvPatchCandidates SpirvShaderGroups(const SpirvPatchCandidates &groups, const std::string &declarations)
{
	SpirvPatchCandidates eligible;
	ShaderRegexScratch scratch;
	for (const auto &candidate : groups)
		if (matches_declarations(*candidate.group, &declarations, scratch))
			eligible.push_back(candidate);
	return eligible;
}

SpirvPatchCandidates SpirvStageGroups(const char *stage)
{
	SpirvPatchCandidates candidates;
	unsigned ordinal = 0;

	for (const ShaderRegexGroups *groups : { &shader_regex_groups, &vk_converted_regex_groups }) {
		for (auto &entry : *groups) {
			if (!entry.second.spirv() && groups != &vk_converted_regex_groups)
				continue;
			const auto &group = entry.second.inference ? shader_regex_groups.at(entry.first) : entry.second;
			if (matches_stage(group, stage))
				candidates.push_back({ ordinal, &group });
			ordinal++;
		}
	}
	return candidates;
}

SpirvPatchOutcome SpirvValidatePatch(std::span<const uint32_t> code, const SpirvPatched &patched)
{
	std::string error;
	auto rules = layout_rules_of(code, error);
	if (!rules)
		return rules.error();
	auto status = SpirvValidate(patched.code.data(), patched.code.size(), *rules, &error);
	return status ? SpirvPatchOutcome::PATCHED : patch_failure(status.error());
}

uint64_t SpirvPatchGroupsKey(const SpirvPatchCandidates &candidates, MaterialSlots materials)
{
	uint64_t key = 0xcbf29ce484222325;

	if (candidates.empty())
		return 0;
	auto hash_group = [&](const ShaderRegexGroup *group) {
		if (std::ranges::contains(group->spirv_declarations, SpirvDeclarationKind::RAW_UAV_WRITE, &SpirvDeclaration::kind))
			return false;
		key = SpirvPatchCacheHash(&group->text_hash, sizeof(group->text_hash), key);
		key = SpirvPatchCacheHash(group->ini_section.c_str(), (group->ini_section.size() + 1) * sizeof(wchar_t), key);
		return true;
	};
	for (const SpirvPatchCandidate &candidate : candidates) {
		key = SpirvPatchCacheHash(&candidate.ordinal, sizeof(candidate.ordinal), key);
		if (!hash_group(candidate.group))
			return 0;
		if (candidate.group->translated || candidate.group->projection)
			key = SpirvPatchCacheHash(&ShaderPatch::cache_version, sizeof(ShaderPatch::cache_version), key);
		if (candidate.group->inference)
			key = SpirvPatchCacheHash(&ShaderPatchInference::cache_version, sizeof(ShaderPatchInference::cache_version), key);
		if (candidate.group->projection)
			for (auto provider : candidate.group->projection->providers)
				if (!hash_group(provider))
					return 0;
	}
	key = SpirvPatchCacheHash(materials.words.data(), sizeof(materials.words), key);
	if (auto aliases = materials.aliases(); !aliases.empty())
		key = SpirvPatchCacheHash(aliases.data(), aliases.size_bytes(), key);
	return key ? key : 1;
}

SpirvPatchOutcome SpirvPatchShader(const uint32_t *code, size_t words, const char *stage, const char *entry,
		const SpirvPatchCandidates &candidates, const std::string *declarations, MaterialSlots materials, unsigned ini_params, bool keep_text,
		SpirvPatched *patched, std::string *why)
{

	if (candidates.empty()) {
		*patched = SpirvPatched();
		*why = "no group is for it";
		return SpirvPatchOutcome::NO_MATCH;
	}
	return patch({ code, words }, stage, entry, candidates, declarations, materials.aliases(), ini_params, keep_text, patched, why);
}

std::vector<uint32_t> SpirvPatchedCode(const SpirvPatched &patched, uint32_t set)
{
	std::vector<uint32_t> code = patched.code;

	for (size_t word : patched.set_words)
		code[word] = set;
	return code;
}

// For local-patches/spirv-regex: the same as the DLL does to a shader, to a
// file of one.
//
//   mode 0: disassembled with the ids as numbers and assembled again, which
//           has to give the same words. Returns 0 if it does, 1 if not.
//   mode 1: the rules for block layouts it passes the validator with
//           (SpirvLayoutRules), -1 for none.
//   mode 2: the group given patches it, or with no SpirvPattern only the
//           prelude: 0 patched, 1 no match, 2 failed. The prelude, what the
//           patterns made and the patched code go to <out>.before.spvasm,
//           <out>.after.spvasm and <out>.spv if out is given.
//   mode 3: infer a patch for a legacy replacement with the same
//           output files and result codes as mode 2.
//
// The group: shader_model and temps as in its main section, the lines of its
// InsertDeclarations, and its Pattern and SpirvPattern subsections as records
// that end in \x1e, of fields that end in \x1f: S for SpirvPattern or P for
// Pattern, the pattern, and the replacement or nothing.
extern "C" __declspec(dllexport) int VkSpirvPatchFile(const wchar_t *in_path, int mode, const char *shader_model,
		const char *temps, const char *declarations, const char *patterns, int ini_params_reg, unsigned ini_params,
		const wchar_t *out_path, char *why, unsigned why_size)
{
	std::ifstream file(in_path, std::ios::binary);
	std::vector<uint32_t> code;
	std::string error, text, line;
	std::vector<std::string> fields;
	ShaderRegexGroup group;
	SpirvPatched patched;
	SpirvPatchOutcome outcome;
	unsigned spirv_patterns = 0, d3d_patterns = 0;
	size_t start, end;
	int result;

	auto answer = [&](int value, const std::string &message) {
		strncpy_s(why, why_size, message.c_str(), _TRUNCATE);
		return value;
	};

	text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
	if (text.size() < 20 || text.size() % 4)
		return answer(mode == 1 ? -1 : 2, "not SPIR-V");
	code.resize(text.size() / 4);
	memcpy(code.data(), text.data(), text.size());

	if (mode == 0) {
		std::vector<uint32_t> again;

		if (!SpirvDisassemble(code.data(), code.size(), false, &text, &error))
			return answer(2, "could not be disassembled: " + error);
		if (!SpirvAssemble(text, code[1], true, &again, &error))
			return answer(2, "could not be assembled: " + error);
		// The assembler writes a generator and an id bound of its own
		again[2] = code[2];
		again[3] = code[3];
		return answer(again == code ? 0 : 1, again == code ? "same" : "different words");
	}
	if (mode == 1) {
		auto rules = layout_rules_of(code, error);
		if (!rules)
			return answer(-1, error);
		return answer(static_cast<int>(*rules), "valid");
	}

	auto words_of = [](const char *list) {
		std::set<std::string> words;
		std::string word;

		for (const char *c = list ? list : ""; ; c++) {
			if (*c && *c != ' ') {
				word += *c;
				continue;
			}
			if (!word.empty())
				words.insert(word);
			word.clear();
			if (!*c)
				return words;
		}
	};
	group.shader_models = words_of(shader_model);
	group.temp_regs = words_of(temps);
	for (start = 0; declarations && declarations[start]; start = end + 1) {
		const char *newline = strchr(declarations + start, '\n');
		SpirvDeclaration declaration;

		end = newline ? newline - declarations : strlen(declarations);
		line.assign(declarations + start, end - start);
		if (!line.empty()) {
			if (mode == 3)
				group.declarations.push_back(line);
			else if (parse_spirv_declaration(line, ini_params_reg, &declaration))
				group.spirv_declarations.push_back(declaration);
			else
				return answer(2, "not a declaration for SPIR-V: " + line);
		}
		if (!newline)
			break;
	}
	for (start = 0; patterns && patterns[start]; start = end + 1) {
		const char *record = strchr(patterns + start, '\x1e');
		std::string pattern;
		size_t field;

		if (!record)
			return answer(2, "a pattern record does not end");
		end = record - patterns;
		fields.clear();
		for (field = start; field < end;) {
			const char *stop = (const char*)memchr(patterns + field, '\x1f', end - field);
			size_t stop_at = stop ? stop - patterns : end;

			fields.push_back(std::string(patterns + field, stop_at - field));
			field = stop_at + 1;
		}
		while (fields.size() < 3)
			fields.push_back("");
		wchar_t name[32];
		swprintf_s(name, L"%c%04u", fields[0][0], spirv_patterns + d3d_patterns);
		ShaderRegexPattern *made = fields[0] == "S" ? &group.spirv_patterns[name] : &group.patterns[name];
		if (fields[0] == "S")
			spirv_patterns++;
		else
			d3d_patterns++;
		pattern = fields[1];
		if (!made->compile(&pattern))
			return answer(2, "the pattern does not compile: " + fields[1]);
		if (!fields[2].empty()) {
			made->replace = fields[2];
			made->do_replace = true;
		}
	}

	if (mode == 3) {
		if (ParsePatchResources(group, ini_params_reg, group.spirv_declarations))
			return answer(1, "unsupported resources for automatic translation");
		group.prepare_inference();
		if (spirv_patterns || !group.inference)
			return answer(1, "not an automatic shader patch");
	} else if (!spirv_patterns) {
		// Only the prelude: a group with a pattern that matches anything
		// and changes nothing
		std::string anything = "^";
		group.spirv_patterns[L"S"].compile(&anything);
	}
	std::string declared;
	const std::string *declared_for = NULL;
	if (d3d_patterns) {
		declared = VkShaderDeclarations(code.data(), code.size() * 4);
		declared_for = &declared;
	}
	std::string stage = group.shader_models.empty() ? "ps" : group.shader_models.begin()->substr(0, 2);
	ShaderRegexScratch scratch;
	if (!SpirvGroupMatches(group, stage.c_str(), declared_for, scratch))
		return answer(1, "the Pattern subsections do not match what it declares");
	outcome = patch(code, stage.c_str(), NULL, { { 0, &group } }, declared_for, {}, ini_params, true, &patched, &error);
	if (out_path && *out_path && !patched.before.empty()) {
		std::wstring out = out_path;
		std::ofstream(out + L".before.spvasm", std::ios::binary) << patched.before;
		if (!patched.after.empty())
			std::ofstream(out + L".after.spvasm", std::ios::binary) << patched.after;
		if (outcome == SpirvPatchOutcome::PATCHED) {
			std::vector<uint32_t> final_code = SpirvPatchedCode(patched, 7);
			std::ofstream(out + L".spv", std::ios::binary).write((const char*)final_code.data(), final_code.size() * 4);
		}
	}
	result = outcome == SpirvPatchOutcome::PATCHED ? 0 : outcome == SpirvPatchOutcome::NO_MATCH ? 1 : 2;
	return answer(result, outcome == SpirvPatchOutcome::PATCHED ? "patched" : error);
}
