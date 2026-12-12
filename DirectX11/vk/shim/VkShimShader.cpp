#include "VkShimShader.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <string_view>
#include <utility>

namespace {

constexpr int stage_count = 6;
constexpr int pixel_stage = 1;

struct RegisterRange {
	uint32_t base, count;
	const wchar_t *shift;
};

constexpr RegisterRange register_ranges[] = {
	{ 0, 16, L"-fvk-b-shift" },
	{ 16, 16, L"-fvk-s-shift" },
	{ 32, 128, L"-fvk-t-shift" },
	{ 160, 64, L"-fvk-u-shift" },
};

enum {
	OpUndef = 1,
	OpName = 5,
	OpExtension = 10,
	OpCapability = 17,
	OpTypeBool = 20,
	OpTypeInt = 21,
	OpTypeFloat = 22,
	OpTypeVector = 23,
	OpTypeImage = 25,
	OpTypeArray = 28,
	OpTypeRuntimeArray = 29,
	OpTypeStruct = 30,
	OpTypePointer = 32,
	OpConstant = 43,
	OpSpecConstant = 50,
	OpFunctionParameter = 55,
	OpFunctionCall = 57,
	OpVariable = 59,
	OpImageTexelPointer = 60,
	OpLoad = 61,
	OpAccessChain = 65,
	OpInBoundsAccessChain = 66,
	OpPtrAccessChain = 67,
	OpInBoundsPtrAccessChain = 70,
	OpDecorate = 71,
	OpCompositeExtract = 81,
	OpCopyObject = 83,
	OpImageRead = 98,
	OpImageWrite = 99,
	OpImage = 100,
	OpSelect = 169,
	OpPhi = 245,
	OpDecorateId = 332,
	OpCopyLogical = 400,
	OpDecorateString = 5632,
	OpMemberDecorateString = 5633,
};

enum {
	StorageInput = 1,
	StorageOutput = 3,
	DecorationBuiltIn = 11,
	DecorationLocation = 30,
	DecorationBinding = 33,
	DecorationDescriptorSet = 34,
	DecorationHlslCounterBufferGOOGLE = 5634,
	DecorationUserSemantic = 5635,
	DecorationUserTypeGOOGLE = 5636,
	CapabilityStorageImageReadWithoutFormat = 55,
	CapabilityStorageImageWriteWithoutFormat = 56,
};

constexpr uint32_t spirv_magic = 0x07230203;
constexpr uint32_t storage_image = 2;
constexpr uint32_t unknown_format = 0;

struct Instruction {
	const uint32_t *words;
	uint32_t op, count;
	bool remove = false;
};

struct Id {
	const uint32_t *definition = nullptr;
	uint32_t type = 0;
	uint32_t location = UINT32_MAX;
	uint32_t set = UINT32_MAX;
	uint32_t binding = UINT32_MAX;
	bool built_in = false;
	bool atomic_image = false;
	std::string_view name, semantic;
};

uint32_t opcode(const uint32_t *words)
{
	return words[0] & 0xffff;
}

bool read_string(const uint32_t *words, uint32_t count, std::string_view *out)
{
	const char *start = reinterpret_cast<const char*>(words);
	const char *end = static_cast<const char*>(memchr(start, 0, count * sizeof(uint32_t)));
	if (!end)
		return false;
	*out = std::string_view(start, end - start);
	return true;
}

bool valid_id(uint32_t id, const std::vector<Id> &ids)
{
	return id && id < ids.size();
}

bool read_instruction(Instruction *instruction, std::vector<Id> *ids, std::vector<uint32_t> *variables)
{
	const uint32_t *ins = instruction->words;
	uint32_t count = instruction->count;
	uint32_t result_word = 0;
	uint32_t minimum = 0;
	std::string_view literal;

	switch (instruction->op) {
		case OpTypeBool:
		case OpTypeStruct:
			result_word = 1;
			minimum = 2;
			break;
		case OpTypeFloat:
		case OpTypeRuntimeArray:
			result_word = 1;
			minimum = 3;
			break;
		case OpTypeInt:
		case OpTypeVector:
		case OpTypeArray:
		case OpTypePointer:
			result_word = 1;
			minimum = 4;
			break;
		case OpTypeImage:
			result_word = 1;
			minimum = 9;
			break;
		case OpUndef:
		case OpFunctionParameter:
			result_word = 2;
			minimum = 3;
			break;
		case OpConstant:
		case OpSpecConstant:
		case OpFunctionCall:
		case OpVariable:
		case OpLoad:
		case OpAccessChain:
		case OpInBoundsAccessChain:
		case OpCopyObject:
		case OpCopyLogical:
		case OpImage:
			result_word = 2;
			minimum = 4;
			break;
		case OpPtrAccessChain:
		case OpInBoundsPtrAccessChain:
		case OpCompositeExtract:
		case OpImageRead:
		case OpPhi:
			result_word = 2;
			minimum = 5;
			break;
		case OpImageTexelPointer:
		case OpSelect:
			result_word = 2;
			minimum = 6;
			break;
		case OpImageWrite:
			return count >= 4;
		case OpCapability:
			return count == 2;
		case OpExtension:
			if (count < 2 || !read_string(ins + 1, count - 1, &literal))
				return false;
			instruction->remove = literal == "SPV_GOOGLE_hlsl_functionality1" || literal == "SPV_GOOGLE_user_type";
			return true;
		case OpName:
			if (count < 3 || !valid_id(ins[1], *ids))
				return false;
			return read_string(ins + 2, count - 2, &(*ids)[ins[1]].name);
		case OpDecorate: {
			if (count < 3 || !valid_id(ins[1], *ids))
				return false;
			Id &id = (*ids)[ins[1]];
			switch (ins[2]) {
				case DecorationBuiltIn:
				case DecorationLocation:
				case DecorationBinding:
				case DecorationDescriptorSet:
					if (count != 4)
						return false;
					break;
			}
			if (ins[2] == DecorationBuiltIn)
				id.built_in = true;
			if (ins[2] == DecorationLocation)
				id.location = ins[3];
			if (ins[2] == DecorationBinding)
				id.binding = ins[3];
			if (ins[2] == DecorationDescriptorSet)
				id.set = ins[3];
			return true;
		}
		case OpDecorateId:
			if (count < 3)
				return false;
			instruction->remove = ins[2] == DecorationHlslCounterBufferGOOGLE;
			return !instruction->remove || count == 4;
		case OpDecorateString:
		case OpMemberDecorateString: {
			uint32_t decoration = instruction->op == OpDecorateString ? 2 : 3;
			if (count <= decoration + 1 || !valid_id(ins[1], *ids)
			    || !read_string(ins + decoration + 1, count - decoration - 1, &literal))
				return false;
			instruction->remove = ins[decoration] == DecorationUserSemantic || ins[decoration] == DecorationUserTypeGOOGLE;
			if (instruction->op == OpDecorateString && ins[decoration] == DecorationUserSemantic)
				(*ids)[ins[1]].semantic = literal;
			return true;
		}
		default:
			return true;
	}

	if (count < minimum || !valid_id(ins[result_word], *ids)
	    || (result_word == 2 && !valid_id(ins[1], *ids)))
		return false;
	Id &id = (*ids)[ins[result_word]];
	if (id.definition)
		return false;
	id.definition = ins;
	if (result_word == 2)
		id.type = ins[1];
	if (instruction->op == OpVariable)
		variables->push_back(ins[2]);
	return true;
}

const uint32_t *definition_of(const std::vector<Id> &ids, uint32_t id)
{
	return valid_id(id, ids) ? ids[id].definition : nullptr;
}

const uint32_t *type_of(const std::vector<Id> &ids, uint32_t value)
{
	return valid_id(value, ids) ? definition_of(ids, ids[value].type) : nullptr;
}

const uint32_t *pointee_of(const std::vector<Id> &ids, uint32_t value)
{
	const uint32_t *pointer = type_of(ids, value);
	return pointer && opcode(pointer) == OpTypePointer ? definition_of(ids, pointer[3]) : nullptr;
}

bool unknown_storage_image(const uint32_t *type, const std::vector<Id> &ids)
{
	return type[7] == storage_image && (type[8] == unknown_format || !ids[type[1]].atomic_image);
}

void append_capability(std::vector<uint32_t> *code, uint32_t capability)
{
	code->push_back((2u << 16) | OpCapability);
	code->push_back(capability);
}

bool describe_varying(const std::vector<Id> &ids, uint32_t variable, std::vector<VkShimVarying> *varyings)
{
	const Id &id = ids[variable];
	const uint32_t *type = pointee_of(ids, variable);
	uint32_t count = 1;
	if (type && opcode(type) == OpTypeArray) {
		const uint32_t *length = definition_of(ids, type[3]);
		if (!length || (opcode(length) != OpConstant && opcode(length) != OpSpecConstant)
		    || ((length[0] >> 16) > 4 && length[4]))
			return false;
		count = length[3];
		type = definition_of(ids, type[2]);
	}
	if (!type || !count || count - 1 > UINT32_MAX - id.location)
		return false;

	VkShimVarying varying = { id.location, 1, {}, 0 };
	switch (opcode(type)) {
		case OpTypeBool:
		case OpTypeInt:
		case OpTypeFloat:
			break;
		case OpTypeVector:
			varying.components = type[3];
			break;
		default:
			return false;
	}

	size_t digits = id.semantic.size();
	while (digits && id.semantic[digits - 1] >= '0' && id.semantic[digits - 1] <= '9')
		digits--;
	if (digits < id.semantic.size()
	    && std::from_chars(id.semantic.data() + digits, id.semantic.data() + id.semantic.size(), varying.index).ec != std::errc())
		return false;
	varying.semantic = id.semantic.substr(0, digits);
	for (char &c : varying.semantic) {
		if (c >= 'a' && c <= 'z')
			c -= 'a' - 'A';
	}
	for (uint32_t i = 0; i < count; i++) {
		varying.location = id.location + i;
		varyings->push_back(varying);
	}
	return true;
}

std::string_view resource_name(const std::vector<Id> &ids, uint32_t variable)
{
	if (!ids[variable].name.empty())
		return ids[variable].name;
	const uint32_t *pointer = type_of(ids, variable);
	if (!pointer || opcode(pointer) != OpTypePointer)
		return {};
	uint32_t type_id = pointer[3];
	for (int depth = 0; depth < 8 && valid_id(type_id, ids); depth++) {
		const uint32_t *type = ids[type_id].definition;
		if (!type || (opcode(type) != OpTypeArray && opcode(type) != OpTypeRuntimeArray))
			break;
		type_id = type[2];
	}
	return valid_id(type_id, ids) ? ids[type_id].name : std::string_view{};
}

bool fail(std::string *error, const std::string &message)
{
	*error = message;
	return false;
}

}

uint32_t VkShimBinding(int stage, VkShimRegisterClass cls, uint32_t reg)
{
	if (stage < 0 || stage >= stage_count || static_cast<unsigned>(cls) >= ARRAYSIZE(register_ranges))
		return UINT32_MAX;
	const RegisterRange &range = register_ranges[cls];
	if (reg >= range.count)
		return UINT32_MAX;
	return stage * VK_SHIM_STAGE_BINDINGS + range.base + reg;
}

bool VkShimRegisterOf(uint32_t binding, int *stage, VkShimRegisterClass *cls, uint32_t *reg)
{
	uint32_t shader_stage = binding / VK_SHIM_STAGE_BINDINGS;
	uint32_t slot = binding % VK_SHIM_STAGE_BINDINGS;
	if (shader_stage >= stage_count)
		return false;
	for (uint32_t i = 0; i < ARRAYSIZE(register_ranges); i++) {
		const RegisterRange &range = register_ranges[i];
		if (slot >= range.base && slot < range.base + range.count) {
			*stage = static_cast<int>(shader_stage);
			*cls = static_cast<VkShimRegisterClass>(i);
			*reg = slot - range.base;
			return true;
		}
	}
	return false;
}

std::vector<std::wstring> VkShimSpirvArgs(int stage)
{
	if (stage < 0 || stage >= stage_count)
		return {};
	std::vector<std::wstring> args = {
		L"-spirv", L"-fspv-target-env=vulkan1.1", L"-fvk-use-dx-layout", L"-fvk-auto-shift-bindings",
		L"-fvk-support-nonzero-base-vertex", L"-fvk-support-nonzero-base-instance", L"-fspv-reflect",
	};
	if (stage == pixel_stage)
		args.emplace_back(L"-fvk-use-dx-position-w");
	for (uint32_t i = 0; i < ARRAYSIZE(register_ranges); i++) {
		args.emplace_back(register_ranges[i].shift);
		args.push_back(std::to_wstring(VkShimBinding(stage, static_cast<VkShimRegisterClass>(i), 0)));
		args.emplace_back(L"0");
	}
	return args;
}

bool VkShimFinishSpirv(std::vector<uint32_t> *code, int stage, VkShimShaderInfo *info, std::string *error)
{
	error->clear();
	if (stage < 0 || stage >= stage_count)
		return fail(error, "Invalid shader stage");
	if (code->size() < 5 || (*code)[0] != spirv_magic || !(*code)[3] || (*code)[3] > (1u << 22) || (*code)[4])
		return fail(error, "Invalid SPIR-V header");

	std::vector<Id> ids((*code)[3]);
	std::vector<Instruction> instructions;
	std::vector<uint32_t> variables;
	size_t capability_end = 0;
	bool has_read_capability = false, has_write_capability = false;
	for (size_t pos = 5; pos < code->size();) {
		const uint32_t *words = code->data() + pos;
		Instruction instruction = { words, opcode(words), words[0] >> 16 };
		if (!instruction.count || instruction.count > code->size() - pos
		    || !read_instruction(&instruction, &ids, &variables))
			return fail(error, "Malformed SPIR-V instruction at word " + std::to_string(pos));
		instructions.push_back(instruction);
		pos += instruction.count;
		if (instruction.op == OpCapability) {
			capability_end = instructions.size();
			has_read_capability |= words[1] == CapabilityStorageImageReadWithoutFormat;
			has_write_capability |= words[1] == CapabilityStorageImageWriteWithoutFormat;
		}
	}

	for (const Instruction &instruction : instructions) {
		if (instruction.op != OpImageTexelPointer)
			continue;
		const uint32_t *type = pointee_of(ids, instruction.words[3]);
		if (!type || opcode(type) != OpTypeImage)
			return fail(error, "Invalid OpImageTexelPointer image type");
		ids[type[1]].atomic_image = true;
	}

	VkShimShaderInfo reflected = {};
	reflected.stage = stage;
	reflected.read_without_format = has_read_capability;
	reflected.write_without_format = has_write_capability;
	for (const Instruction &instruction : instructions) {
		if (instruction.op != OpImageRead && instruction.op != OpImageWrite)
			continue;
		bool read = instruction.op == OpImageRead;
		const uint32_t *type = type_of(ids, instruction.words[read ? 3 : 1]);
		if (!type || opcode(type) != OpTypeImage)
			return fail(error, read ? "Invalid OpImageRead image type" : "Invalid OpImageWrite image type");
		if (unknown_storage_image(type, ids)) {
			if (read)
				reflected.read_without_format = true;
			else
				reflected.write_without_format = true;
		}
	}

	std::vector<uint32_t> finished(code->begin(), code->begin() + 5);
	finished.reserve(code->size());
	for (size_t i = 0; i <= instructions.size(); i++) {
		if (i == capability_end) {
			if (reflected.read_without_format && !has_read_capability)
				append_capability(&finished, CapabilityStorageImageReadWithoutFormat);
			if (reflected.write_without_format && !has_write_capability)
				append_capability(&finished, CapabilityStorageImageWriteWithoutFormat);
		}
		if (i == instructions.size())
			break;
		const Instruction &instruction = instructions[i];
		if (instruction.remove)
			continue;
		size_t pos = finished.size();
		const uint32_t *words = instruction.words;
		finished.insert(finished.end(), words, words + instruction.count);
		if (instruction.op == OpTypeImage && unknown_storage_image(words, ids))
			finished[pos + 8] = unknown_format;
	}

	SpirvInfo spirv;
	SpirvReflect(finished.data(), finished.size(), &spirv);
	if (!spirv.valid)
		return fail(error, "Could not reflect SPIR-V");
	// SpirvReflect emits bindings in variable declaration order, including aliases of the same binding.
	size_t next_variable = 0;
	for (const SpirvBinding &binding : spirv.bindings) {
		VkShimResource resource = { binding.binding };
		while (next_variable < variables.size()) {
			uint32_t variable = variables[next_variable++];
			if (ids[variable].set == binding.set && ids[variable].binding == binding.binding) {
				resource.name = resource_name(ids, variable);
				break;
			}
		}
		int resource_stage;
		if (binding.set != 0 || !VkShimRegisterOf(binding.binding, &resource_stage, &resource.cls, &resource.reg)
		    || resource_stage != stage) {
			std::string location = "set " + std::to_string(binding.set) + " binding " + std::to_string(binding.binding);
			return fail(error, "Invalid register mapping for " + (resource.name.empty() ? location : resource.name + " (" + location + ")"));
		}
		resource.kind = binding.kind;
		resource.bytes = binding.bytes;
		resource.stride = binding.stride;
		resource.read_only = binding.read_only;
		resource.dim = binding.dim;
		resource.arrayed = binding.arrayed;
		reflected.resources.push_back(std::move(resource));
	}
	for (uint32_t variable : variables) {
		const Id &id = ids[variable];
		if (id.built_in || id.location == UINT32_MAX)
			continue;
		uint32_t storage = id.definition[3];
		if (storage == StorageInput)
			reflected.input_locations.push_back({variable, reflected.inputs.size()});
		if ((storage == StorageInput || storage == StorageOutput)
		    && !describe_varying(ids, variable, storage == StorageInput ? &reflected.inputs : &reflected.outputs))
			return fail(error, "Invalid SPIR-V interface type at location " + std::to_string(id.location));
	}

	*code = std::move(finished);
	*info = std::move(reflected);
	return true;
}

bool VkShimLinkInputs(std::vector<uint32_t> &code, const VkShimShaderInfo &producer,
		const VkShimShaderInfo &consumer, std::vector<std::string> &missing)
{
	uint32_t unused = 0;
	for (const auto &out : producer.outputs)
		unused = (std::max)(unused, out.location + 1);
	bool changed = false;
	for (size_t i = 5; i < code.size(); i += code[i] >> 16) {
		if (opcode(&code[i]) != OpDecorate || code[i + 2] != DecorationLocation)
			continue;
		for (const auto &input : consumer.input_locations) {
			if (input.variable != code[i + 1])
				continue;
			// A geometry input's outer array indexes vertices, all at the same location.
			const auto &in = consumer.inputs[input.varying];
			auto out = std::find_if(producer.outputs.begin(), producer.outputs.end(), [&](const VkShimVarying &v) {
				return v.semantic == in.semantic && v.index == in.index;
			});
			uint32_t location;
			if (out == producer.outputs.end()) {
				missing.push_back(in.semantic + std::to_string(in.index));
				location = unused++;
			} else
				location = out->location;
			changed |= location != code[i + 3];
			code[i + 3] = location;
			break;
		}
	}
	return changed;
}
