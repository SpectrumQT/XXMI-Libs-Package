#include "ShaderPatch.h"
#include "ShaderStats.h"
#include "globals.h"
#include "DxbcAssembly.h"
#include "dx12/PipelineRegistry.h"

#include <algorithm>
#include <bit>
#include <format>
#include <ranges>
#include <unordered_set>
#include <utility>

namespace {
using namespace DxbcAssembly;
using Op = ShaderPatch::Op;
using Type = ShaderPatch::Type;
using Lanes = std::array<unsigned, 4>;
using View = std::string_view;
constexpr View channels = "xyzw";
constexpr View ini_load = "ld_indexable(texture1d)(float,float,float,float)";

bool valid_mask(View mask)
{
	return !mask.empty() && mask.size() <= 4 && mask.find_first_not_of(channels) == mask.npos &&
		std::ranges::adjacent_find(mask, std::greater_equal<>(), [](char c) { return channels.find(c); }) == mask.end();
}

std::optional<ConstantBufferRow> buffer_row(View name)
{
	if (!name.starts_with("cb") || !name.ends_with(']'))
		return {};
	auto bracket = name.find('[');
	if (bracket == name.npos)
		return {};
	auto slot = number<unsigned>(name.substr(2, bracket - 2));
	auto index = number<unsigned>(name.substr(bracket + 1, name.size() - bracket - 2));
	if (!slot || !index)
		return {};
	return ConstantBufferRow{*slot, *index};
}

std::string projection_input(Op op, unsigned a, unsigned b, unsigned c)
{
	return op == Op::Register ? std::format("dxbc_r{}_{}", a, channels[b]) :
		std::format("dxbc_cb{}_{}_{}", a, b, channels[c]);
}

struct Unary {
	View opcode;
	unsigned dxil;
	View spirv;
};

constexpr Unary unary_ops[] = {
	{ "abs", 6, "OpExtInst %zz_float %zz_glsl FAbs" },
	{ "sat", 7, "OpExtInst %zz_float %zz_glsl FClamp" },
	{ "cos", 12, "OpExtInst %zz_float %zz_glsl Cos" },
	{ "sin", 13, "OpExtInst %zz_float %zz_glsl Sin" },
	{ "exp", 21, "OpExtInst %zz_float %zz_glsl Exp2" },
	{ "frc", 22, "OpExtInst %zz_float %zz_glsl Fract" },
	{ "log", 23, "OpExtInst %zz_float %zz_glsl Log2" },
	{ "sqrt", 24, "OpExtInst %zz_float %zz_glsl Sqrt" },
	{ "rsq", 25, "OpExtInst %zz_float %zz_glsl InverseSqrt" },
	{ "round_ne", 26, "OpExtInst %zz_float %zz_glsl RoundEven" },
	{ "round_ni", 27, "OpExtInst %zz_float %zz_glsl Floor" },
	{ "round_pi", 28, "OpExtInst %zz_float %zz_glsl Ceil" },
	{ "round_z", 29, "OpExtInst %zz_float %zz_glsl Trunc" },
	{ "deriv_rtx", 83, "OpDPdx %zz_float" },
	{ "deriv_rty", 84, "OpDPdy %zz_float" },
};

std::optional<unsigned> bits(View operand, unsigned lane)
{
	if (!operand.starts_with("l(") || !operand.ends_with(')'))
		return {};
	operand = operand.substr(2, operand.size() - 3);
	if (operand.contains(','))
		for (unsigned i = 0; i < lane; ++i) {
			auto comma = operand.find(',');
			if (comma == operand.npos)
				return {};
			operand.remove_prefix(comma + 1);
		}
	auto token = trim(operand.substr(0, operand.find(',')));
	if (!token.starts_with("0x"))
		return {};
	token.remove_prefix(2);
	unsigned value;
	auto end = token.data() + token.size();
	auto result = std::from_chars(token.data(), end, value, 16);
	if (result.ec != std::errc() || result.ptr != end)
		return {};
	return value;
}

std::optional<unsigned> integer_literal(View operand, unsigned lane = 0)
{
	if (auto raw = bits(operand, lane))
		return raw;
	if (!operand.contains(','))
		lane = 0;
	if (auto n = literal<int>(operand, lane))
		return static_cast<unsigned>(*n);
	return literal<unsigned>(operand, lane);
}

struct Compiler {
	static constexpr size_t value_limit = 8192;
	ShaderPatch &program;
	const ShaderRegexGroup &group;
	const ShaderRegexGroup::Projection *projection;
	std::map<View, Lanes> registers;
	struct Branch {
		unsigned parent, test;
		std::map<View, Lanes> before;
		bool alternate = false;
	};
	std::vector<Branch> stack;
	unsigned predicate = 0;
	std::optional<unsigned> valid_paths;
	bool writes_color = false;
	bool writes_mapping = false;
	bool failed = false;
	std::unordered_map<unsigned, unsigned> defined;

	unsigned emit(Op op, unsigned a, unsigned b = 0, unsigned c = 0, Type type = Type::Float)
	{
		if (program.values.size() >= value_limit) {
			failed = true;
			return 0;
		}
		program.values.push_back({ op, type, a, b, c });
		return static_cast<unsigned>(program.values.size());
	}

	unsigned unary(View op, unsigned value)
	{
		auto info = std::ranges::find(unary_ops, op, &Unary::opcode);
		return info == std::end(unary_ops) ? 0 : emit(Op::Unary, value, unsigned(info - unary_ops));
	}

	unsigned constant(float x)
	{
		return emit(Op::Literal, std::bit_cast<unsigned>(x));
	}

	bool has(View operand, SpirvDeclarationKind kind, unsigned &slot)
	{
		const bool sampler = kind == SpirvDeclarationKind::SAMPLER;
		const bool raw = kind == SpirvDeclarationKind::RAW_UAV_READ || kind == SpirvDeclarationKind::RAW_UAV_WRITE;
		auto r = raw ? binding(operand, 'u', 64) :
			binding(operand, sampler ? 's' : 't', sampler ? 16 : 128);
		if (!r)
			return false;
		slot = *r;
		if (sampler && (projection || group.inference == ShaderRegexGroup::InsertAfterDeclarations))
			return true;
		return std::ranges::contains(program.resources, SpirvDeclaration{kind, slot});
	}

	View register_name(View operand)
	{
		auto name = operand;
		if (name.starts_with("$")) {
			name.remove_prefix(1);
			if (name.starts_with('{') && name.ends_with('}'))
				name = name.substr(1, name.size() - 2);
			auto found = group.temp_regs.find(std::string(name));
			if (found == group.temp_regs.end())
				return {};
			return View(*found);
		}
		return {};
	}

	bool bind_output(View name, unsigned target)
	{
		if (name.size() != 2 || group.temp_regs.contains(std::string(name)))
			return false;
		if (!program.colors.try_emplace(target).second)
			return true;
		for (unsigned i = 0; i < 4; ++i) {
			auto id = emit(Op::Output, target, i);
			registers[name][i] = id;
			for (auto &branch : stack)
				branch.before[name][i] = id;
		}
		return !failed;
	}

	Type type(unsigned id) const { return program.values[id - 1].type; }

	bool shared() const { return projection && projection->shared; }

	unsigned reinterpret_lane(unsigned id, Type target)
	{
		if (!id || type(id) == target)
			return id;
		if (!shared() && program.values[id - 1].op != Op::RawLoad)
			return 0;
		return bitcast(id, target);
	}

	unsigned bitcast(unsigned id, Type target)
	{
		if (type(id) == Type::Vector)
			return 0;
		if (type(id) == Type::Bool) {
			// DXBC comparisons produce a full 32-bit mask when consumed as data.
			auto ones = emit(Op::Integer, UINT32_MAX, 0, 0, Type::UInt);
			auto zero = emit(Op::Integer, 0, 0, 0, Type::UInt);
			id = emit(Op::Select, id, ones, zero, Type::UInt);
			if (!id || target == Type::UInt)
				return id;
		}
		return emit(Op::Bitcast, id, 0, 0, target);
	}

	unsigned select_lane(unsigned test, unsigned yes, unsigned no)
	{
		if (!test || !yes || !no)
			return 0;
		if (type(yes) != type(no)) {
			yes = reinterpret_lane(yes, Type::UInt);
			no = reinterpret_lane(no, Type::UInt);
			if (!yes || !no)
				return 0;
		}
		return emit(Op::Select, test, yes, no, type(yes));
	}

	unsigned read(View operand, unsigned lane, bool integer = false)
	{
		if (operand.starts_with("-l(") && !integer) {
			auto value = reinterpret_lane(read(operand.substr(1), lane), Type::Float);
			return value ? emit(Op::Negate, value) : 0;
		}
		if (operand.starts_with("l(")) {
			if (auto raw = integer_literal(operand, lane)) {
				if (integer || shared())
					return emit(Op::Integer, *raw, 0, 0, Type::UInt);
				auto value = std::bit_cast<float>(*raw);
				if (std::isfinite(value))
					return constant(value);
				auto id = emit(Op::Integer, *raw, 0, 0, Type::UInt);
				return id ? bitcast(id, Type::Float) : 0;
			}
			if (integer && !shared())
				return 0;
			auto n = literal<float>(operand, operand.contains(',') ? lane : 0);
			return n ? constant(*n) : 0;
		}
		const bool negative = operand.starts_with('-');
		if (negative)
			operand.remove_prefix(1);
		const bool absolute = operand.starts_with('|') && operand.ends_with('|');
		if (absolute)
			operand = operand.substr(1, operand.size() - 2);
		auto suffix = swizzle(operand);
		if (suffix.size() == 1)
			lane = 0;
		if (lane >= suffix.size() || !channels.contains(suffix[lane]))
			return 0;
		auto component = static_cast<unsigned>(channels.find(suffix[lane]));
		auto name = reg(operand);
		unsigned value = 0;
		if (!program.vertex.empty() && !name.starts_with("cb")) {
			auto key = binding(name, 'r', 4096) ? name : register_name(name);
			auto found = registers.find(key);
			if (found == registers.end())
				return 0;
			value = found->second[component];
		} else if (auto input = binding(name, 'v', 32))
			value = emit(Op::Input, *input, component);
		else if (auto target = binding(name, 'o', 8)) {
			if (!bind_output(name, *target))
				return 0;
			value = registers[name][component];
		} else if (auto index = binding(name, 'r', 4096); projection && index) {
			if (group.temp_regs.contains(std::string(name)))
				return 0;
			auto it = registers.find(name);
			if (it != registers.end())
				value = it->second[component];
			else if (index == projection->normal)
				value = emit(Op::Normal, component);
			else if (index == projection->sample)
				value = emit(Op::SampleValue, component);
			else if (index == projection->uv)
				value = emit(Op::SampleUV, component);
			else
				value = emit(Op::Register, *index, component);
		} else if ((projection || !program.vertex.empty()) && name.starts_with("cb") && name.ends_with(']')) {
			auto row = buffer_row(name);
			if (!row)
				return 0;
			value = emit(Op::Buffer, row->slot, row->index, component);
		} else if (auto key = register_name(name); !key.empty()) {
			auto &lanes = registers[key];
			value = lanes[component];
			if (auto it = defined.find(value); it != defined.end()) {
				auto missing = guarded(emit(Op::Not, it->second, 0, 0, Type::Bool));
				auto valid = emit(Op::Not, missing, 0, 0, Type::Bool);
				*valid_paths = *valid_paths ? emit(Op::And, *valid_paths, valid, 0, Type::Bool) : valid;
			}
			if (!value && predicate && valid_paths && std::ranges::any_of(lanes, [](auto id) { return id != 0; })) {
				// Keep the incoming color where a private temporary lacks a definition.
				// The placeholder is only consumed on paths excluded from the result.
				auto defined = emit(Op::Not, predicate, 0, 0, Type::Bool);
				*valid_paths = *valid_paths ? emit(Op::And, *valid_paths, defined, 0, Type::Bool) : defined;
				value = constant(0);
			}
		}
		if (!value)
			return 0;
		if (!negative && !absolute)
			return value;
		if (integer && absolute)
			return 0;
		const auto operand_type = integer ? Type::UInt : Type::Float;
		value = reinterpret_lane(value, operand_type);
		if (!value)
			return 0;
		auto result = absolute ? unary("abs", value) : value;
		return negative ? emit(Op::Negate, result, 0, 0, operand_type) : result;
	}

	unsigned condition(unsigned id, bool invert = false)
	{
		if (!id)
			return 0;
		if (type(id) != Type::Bool) {
			// DXBC tests all 32 bits, including the sign bit of negative zero.
			if (type(id) != Type::UInt)
				id = bitcast(id, Type::UInt);
			if (!id)
				return 0;
			id = emit(Op::UIntEqual, id, emit(Op::Integer, 0, 0, 0, Type::UInt), 0, Type::Bool);
			invert = !invert;
		}
		return invert ? emit(Op::Not, id, 0, 0, Type::Bool) : id;
	}

	unsigned guarded(unsigned test)
	{
		return predicate ? emit(Op::And, predicate, test, 0, Type::Bool) : test;
	}

	bool control(View op, const std::vector<View> &args)
	{
		if (op == "else" || op == "endif") {
			if (stack.empty() || !args.empty())
				return false;
			auto &branch = stack.back();
			predicate = branch.parent;
			if (op == "else") {
				if (branch.alternate)
					return false;
				branch.alternate = true;
				registers.swap(branch.before);
				predicate = guarded(condition(branch.test, true));
				return true;
			}
			if (branch.alternate)
				registers.swap(branch.before);
			// A later output guard can depend on a flag written beside a private
			// color. Preserve the path where that color actually has a value.
			const bool conditional = valid_paths && group.inference == ShaderRegexGroup::SelectSamples;
			if (conditional)
				for (const auto &[name, lanes] : branch.before)
					registers.try_emplace(name);
			for (auto &[name, lanes] : registers) {
				auto &other = branch.before[name];
				for (unsigned i = 0; i < 4; ++i) {
					auto &a = lanes[i];
					auto b = other[i];
					if (a == b)
						continue;
					if (conditional && (!a || !b || defined.contains(a) || defined.contains(b))) {
						auto valid = [&](unsigned value) {
							if (auto it = defined.find(value); it != defined.end())
								return it->second;
							return condition(constant(value ? 1.0f : 0.0f));
						};
						auto test = select_lane(branch.test, valid(a), valid(b));
						a = select_lane(branch.test, a ? a : constant(0), b ? b : constant(0));
						if (!a || !test)
							return false;
						defined.emplace(a, test);
					} else
						a = select_lane(branch.test, a, b);
				}
			}
			stack.pop_back();
			return true;
		}
		if (args.size() != 1 || stack.size() >= 32)
			return false;
		auto test = condition(read(args[0], 0), op.ends_with("_z"));
		if (!test)
			return false;
		if (op == "discard_nz" || op == "discard_z")
			emit(Op::Discard, guarded(test));
		else {
			stack.push_back({ predicate, test, registers });
			predicate = guarded(test);
		}
		return true;
	}

	unsigned operation(View op, const std::vector<View> &args, unsigned channel)
	{
		if (op == "dp2" || op == "dp3" || op == "dp4") {
			unsigned result = 0;
			if (args.size() != 3)
				return 0;
			for (unsigned i = 0; i < unsigned(op.back() - '0'); ++i) {
				auto a = reinterpret_lane(read(args[1], i), Type::Float);
				auto b = reinterpret_lane(read(args[2], i), Type::Float);
				if (!a || !b)
					return 0;
				auto product = emit(Op::Multiply, a, b);
				result = result ? emit(Op::Add, result, product) : product;
			}
			return result;
		}
		if (args.size() == 3 && (op == "iadd" || op == "imul" || op == "and" || op == "xor" || op == "or" ||
		    op == "ieq" || op == "ine" || op == "ult" || op == "uge" || op == "ilt" || op == "ige")) {
			auto a = read(args[1], channel, true), b = read(args[2], channel, true);
			if (!a || !b)
				return 0;
			if (op == "and" && type(a) == Type::Bool && type(b) == Type::Bool)
				return emit(Op::And, a, b, 0, Type::Bool);
			a = reinterpret_lane(a, Type::UInt);
			b = reinterpret_lane(b, Type::UInt);
			if (!a || !b)
				return 0;
			if (op == "iadd") return emit(Op::IntAdd, a, b, 0, Type::UInt);
			if (op == "imul") return emit(Op::IntMul, a, b, 0, Type::UInt);
			if (op == "and") return emit(Op::BitAnd, a, b, 0, Type::UInt);
			if (op == "xor") return emit(Op::BitXor, a, b, 0, Type::UInt);
			if (op == "or") return emit(Op::BitOr, a, b, 0, Type::UInt);
			const auto cmp = op == "ieq" || op == "ine" ? Op::UIntEqual :
				op == "ult" || op == "uge" ? Op::UIntLess : Op::IntLess;
			auto test = emit(cmp, a, b, 0, Type::Bool);
			return op == "ine" || op == "uge" || op == "ige" ? emit(Op::Not, test, 0, 0, Type::Bool) : test;
		}
		if (args.size() == 2 && (op == "utof" || op == "itof")) {
			auto a = reinterpret_lane(read(args[1], channel, true), Type::UInt);
			return a ? emit(op == "utof" ? Op::UIntFloat : Op::IntFloat, a) : 0;
		}
		// The DXBC assembler repeats the final field of a short vector literal.
		if (args.size() == 2 && op == "mov" && args[1].starts_with("l("))
			channel = (std::min)(channel, static_cast<unsigned>(std::ranges::count(args[1], ',')));
		auto a = args.size() > 1 ? read(args[1], channel) : 0;
		if (!a)
			return 0;
		if (args.size() == 2 && op == "mov")
			return a;
		if (args.size() == 4 && op == "movc") {
			auto b = read(args[2], channel), c = read(args[3], channel);
			return select_lane(condition(a), b, c);
		}
		a = reinterpret_lane(a, Type::Float);
		if (!a)
			return 0;
		if (args.size() == 2) {
			if (op == "ftou" || op == "ftoi") {
				const bool sign = op == "ftoi";
				auto low = constant(sign ? -0x1p31f : 0.0f);
				auto high = constant(sign ? 0x1p31f : 0x1p32f);
				// Ordered comparisons map NaN to zero and keep the conversion in range.
				// Neither integer maximum is exactly representable as a float.
				auto clamped = select_lane(emit(Op::Less, a, low, 0, Type::Bool), low, a);
				auto safe = select_lane(emit(Op::Less, a, high, 0, Type::Bool), clamped, constant(0));
				auto converted = emit(sign ? Op::ToInt : Op::ToUInt, safe, 0, 0, Type::UInt);
				auto maximum = emit(Op::Integer, sign ? INT32_MAX : UINT32_MAX, 0, 0, Type::UInt);
				return select_lane(emit(Op::GreaterEqual, a, high, 0, Type::Bool), maximum, converted);
			}
			return unary(op, a);
		}
		auto b = reinterpret_lane(read(args[2], channel), Type::Float);
		if (!b)
			return 0;
		if (args.size() == 4 && op == "mad") {
			auto c = reinterpret_lane(read(args[3], channel), Type::Float);
			return c ? emit(Op::Add, emit(Op::Multiply, a, b), c) : 0;
		}
		if (args.size() != 3)
			return 0;
		if (op == "add") return emit(Op::Add, a, b);
		if (op == "mul") return emit(Op::Multiply, a, b);
		if (op == "div") return emit(Op::Divide, a, b);
		if (op == "min") return emit(Op::Min, a, b);
		if (op == "max") return emit(Op::Max, a, b);
		if (op == "eq") return emit(Op::Equal, a, b, 0, Type::Bool);
		if (op == "ne") return emit(Op::NotEqual, a, b, 0, Type::Bool);
		if (op == "lt") return emit(Op::Less, a, b, 0, Type::Bool);
		if (op == "ge") return emit(Op::GreaterEqual, a, b, 0, Type::Bool);
		return 0;
	}

	unsigned texture(View op, const std::vector<View> &args)
	{
		if (args.size() < 3)
			return 0;
		unsigned slot;
		if (op == ini_load && args.size() == 3 &&
		    has(args[2], SpirvDeclarationKind::INI_PARAMS, slot)) {
			auto index = integer_literal(args[1]);
			if (!index || *index >= 4096 || (group.inferred_ini_row && group.inferred_ini_row != index) ||
			    !args[1].contains(',') || integer_literal(args[1], 1) != 0)
				return 0;
			return emit(Op::Ini, slot, *index, 0, Type::Vector);
		}
		if (op == "ld_indexable(buffer)(float,float,float,float)" && args.size() == 3 &&
		    has(args[2], SpirvDeclarationKind::FLOAT_BUFFER, slot)) {
			const auto index = reinterpret_lane(read(args[1], 0, true), Type::UInt);
			return index ? emit(Op::BufferLoad, slot, index, 0, Type::Vector) : 0;
		}
		const bool level = op.starts_with("sample_l_indexable(");
		const bool sampling = level || op.starts_with("sample_indexable(");
		auto kind = SpirvDeclarationKind::TEXTURE2D;
		if (sampling) {
			const auto suffix = op.substr(op.find('('));
			if (suffix == "(texturecube)(float,float,float,float)")
				kind = SpirvDeclarationKind::TEXTURECUBE;
			else if (suffix == "(texture2darray)(float,float,float,float)")
				kind = SpirvDeclarationKind::TEXTURE2DARRAY;
			else if (suffix != "(texture2d)(float,float,float,float)")
				return 0;
			if (args.size() != (level ? 5 : 4))
				return 0;
		}
		const bool cube_size = op == "resinfo_indexable(texturecube)(float,float,float,float)";
		if (cube_size)
			kind = SpirvDeclarationKind::TEXTURECUBE;
		if (!has(args[2], kind, slot))
			return 0;
		if (cube_size || op == "resinfo_indexable(texture2d)(float,float,float,float)") {
			if (args.size() != 3 || integer_literal(args[1]) != 0)
				return 0;
			auto id = emit(Op::Size, slot, 0, 0, Type::Vector);
			if (id)
				program.values[id - 1].image = kind;
			return id;
		}
		auto coord = args.size() == 3 ? Type::UInt : Type::Float;
		auto x = reinterpret_lane(read(args[1], 0), coord);
		auto y = reinterpret_lane(read(args[1], 1), coord);
		if (!x || !y)
			return 0;
		constexpr View offset_load = "ld_aoffimmi_indexable(";
		constexpr View texture_type = "(texture2d)(float,float,float,float)";
		if (args.size() == 3) {
			if (op.starts_with(offset_load) && op.ends_with(texture_type)) {
				auto offsets = op.substr(offset_load.size(), op.size() - texture_type.size() - offset_load.size());
				if (!offsets.ends_with(')'))
					return 0;
				offsets.remove_suffix(1);
				std::array<int, 3> values{};
				unsigned i = 0;
				for (auto field : offsets | std::views::split(',')) {
					auto n = number<int>(View(field));
					if (i == values.size() || !n || *n < -8 || *n > 7)
						return 0;
					values[i++] = *n;
				}
				if (i != values.size())
					return 0;
				// A 2D load uses only the x and y texel offsets.
				auto add = [&](unsigned value, int offset) {
					return offset ? emit(Op::IntAdd, value, emit(Op::Integer, unsigned(offset), 0, 0, Type::UInt), 0, Type::UInt) : value;
				};
				x = add(x, values[0]);
				y = add(y, values[1]);
			} else if (op != "ld_indexable(texture2d)(float,float,float,float)")
				return 0;
			if (swizzle(args[1]) != "xy") {
				auto mip = read(args[1], 3);
				if (!mip)
					return 0;
				const auto &level = program.values[mip - 1];
				if ((level.op != Op::Literal && level.op != Op::Integer) || level.a)
					return 0;
			}
			return emit(Op::Load, slot, x, y, Type::Vector);
		}
		unsigned sampler;
		if (sampling) {
			if (!has(args[3], SpirvDeclarationKind::SAMPLER, sampler))
				return 0;
			const bool layered = kind != SpirvDeclarationKind::TEXTURE2D;
			auto z = layered ? reinterpret_lane(read(args[1], 2), Type::Float) : 0;
			auto lod = level ? reinterpret_lane(read(args[4], 0), Type::Float) : 0;
			if ((level && !lod) || (layered && !z))
				return 0;
			auto id = emit(Op::Sample, slot, x, y, Type::Vector);
			if (id) {
				program.values[id - 1].sampler = sampler;
				program.values[id - 1].lod = lod;
				program.values[id - 1].z = z;
				program.values[id - 1].image = kind;
			}
			return id;
		}
		return 0;
	}

	enum class Mapping { None, Initial, Update };

	unsigned raw_address(View operand)
	{
		auto address = reinterpret_lane(read(operand, 0, true), Type::UInt);
		if (!address)
			return 0;
		const auto &offset = program.values[address - 1];
		return offset.op == Op::Integer && offset.a % 4 ? 0 : address;
	}

	bool instruction(AssemblyInstruction inst, bool tail, Mapping mapping = Mapping::None)
	{
		auto op = inst.opcode;
		auto &args = inst.operands;
		if (mapping == Mapping::Update && (op.starts_with("discard_") || op.starts_with("deriv_")))
			return false;
		if (op == "imul" || op == "sincos") {
			if (args.size() != (op == "imul" ? 4 : 3))
				return false;
			if (args.front() == "null") {
				args.erase(args.begin());
				if (op == "sincos")
					op = "cos";
			} else if (op == "sincos" && args[1] == "null") {
				args.erase(args.begin() + 1);
				op = "sin";
			} else
				return false;
		}
		if (op == "if_nz" || op == "if_z" || op == "else" || op == "endif" || op == "discard_nz" || op == "discard_z")
			return control(op, args);
		if (args.empty())
			return false;
		auto dest = reg(args[0]), mask = swizzle(args[0]);
		// DXBC writes a bit mask. Repeated trailing components select the same lane.
		while (op != "store_raw" && mask.size() >= 2 && mask.size() <= 4 && mask.back() == mask[mask.size() - 2])
			mask.remove_suffix(1);
		if (!valid_mask(mask))
			return false;
		if (op == "store_raw") {
			unsigned slot;
			if (!tail || (projection && !shared()) || args.size() != 3 || !channels.starts_with(mask) ||
			    !has(dest, SpirvDeclarationKind::RAW_UAV_WRITE, slot))
				return false;
			ShaderPatch::Store store{slot, raw_address(args[1]), predicate};
			if (!store.address)
				return false;
			for (unsigned i = 0; i < mask.size(); ++i) {
				auto literal = integer_literal(args[2], i);
				auto value = literal ? emit(Op::Integer, *literal, 0, 0, Type::UInt) : read(args[2], i);
				if (!value)
					return false;
				store.words[i] = type(value) == Type::UInt ? value : bitcast(value, Type::UInt);
				if (!store.words[i])
					return false;
			}
			emit(Op::RawStore, static_cast<unsigned>(program.stores.size()));
			program.stores.push_back(store);
			return true;
		}
		const bool update = (mapping == Mapping::Update && !dest.starts_with('$')) ||
			(tail && shared() && dest.starts_with('r'));
		const auto output = binding(dest, 'o', 8);
		if (mapping == Mapping::Initial || update) {
			if (!binding(dest, 'r', 4096) || group.temp_regs.contains(std::string(dest)))
				return false;
			writes_mapping |= update;
		} else if (output) {
			if (!tail || !bind_output(dest, *output))
				return false;
			writes_color = true;
		} else if ((dest = register_name(dest)).empty())
			return false;
		bool saturate = op.ends_with("_sat");
		if (saturate)
			op.remove_suffix(4);
		const bool uint_size = op == "resinfo_indexable(texture2d)(float,float,float,float)_uint" ||
			op == "resinfo_indexable(texturecube)(float,float,float,float)_uint";
		if (uint_size)
			op.remove_suffix(5);
		unsigned vec = 0, raw_slot = 0, address = 0;
		if (op == "ld_raw") {
			if (saturate || args.size() != 3 || !has(args[2], SpirvDeclarationKind::RAW_UAV_READ, raw_slot))
				return false;
			address = raw_address(args[1]);
			if (!address)
				return false;
			const auto &offset = program.values[address - 1];
			if (offset.op == Op::Integer) {
				address = emit(Op::Integer, offset.a / 4, 0, 0, Type::UInt);
			} else
				address = emit(Op::WordIndex, address, 0, 0, Type::UInt);
			if (!address)
				return false;
		} else if (op.contains("_indexable")) {
			vec = texture(op, args);
			if (!vec || (output && program.values[vec - 1].op == Op::Size))
				return false;
		}
		auto lanes = registers[dest];
		for (char ch : mask) {
			auto i = unsigned(channels.find(ch));
			if (update && !lanes[i])
				return false;
			unsigned v;
			if (vec || address) {
				const auto order = swizzle(args[2]);
				if (order.size() != 1 && order.size() != 4)
					return false;
				const auto component = channels.find(order[order.size() == 1 ? 0 : i]);
				if (component == View::npos)
					return false;
				const auto j = unsigned(component);
				if (vec && program.values[vec - 1].op == Op::Size && j == 2) {
					if (update)
						return false;
					lanes[i] = 0;
					continue;
				}
				if (address) {
					auto word = j ? emit(Op::IntAdd, address, emit(Op::Integer, j, 0, 0, Type::UInt), 0, Type::UInt) : address;
					v = emit(Op::RawLoad, raw_slot, word);
				} else
					v = emit(Op::Component, vec, j, 0, uint_size ? Type::UInt : Type::Float);
			} else
				v = operation(op, args, i);
			if (output && (op == "mov" || op == "movc"))
				v = reinterpret_lane(v, Type::Float);
			if (!v || ((saturate || output) && type(v) != Type::Float))
				return false;
			// Keep a distinct SSA definition for a forwarded lane until dependency analysis.
			if (update && program.vertex.empty() && op == "mov")
				v = emit(Op::Copy, v, 0, 0, type(v));
			lanes[i] = saturate ? unary("sat", v) : v;
		}
		registers[dest] = lanes;
		return !failed;
	}

	bool map_registers(View code, Mapping mapping)
	{
		for (auto line : code | std::views::split('\n')) {
			auto inst = assembly_instruction(View(line));
			if (inst.opcode.empty())
				continue;
			if (mapping == Mapping::Initial && inst.opcode != "mov" && inst.opcode != "mul" && inst.opcode != "mad" && inst.opcode != "add" &&
			    inst.opcode != "dp2" && inst.opcode != "dp3" && inst.opcode != "dp4" && inst.opcode != "rsq")
				return false;
			if (!instruction(std::move(inst), false, mapping))
				return false;
		}
		return stack.empty() && !failed;
	}
};

struct ProjectionFlow {
	struct Update {
		size_t provider, begin, end;
	};
	std::vector<Update> updates;
	std::string instructions;
	std::vector<ShaderPatch::Value> values;
	// Keys refer to the original mapping. Updates can only overwrite defined lanes.
	std::map<View, Lanes> registers;

	bool initialize(Compiler &compiler, View mapping) const
	{
		if (updates.empty())
			return compiler.map_registers(mapping, Compiler::Mapping::Initial);
		for (const auto &temp : compiler.group.temp_regs)
			if (registers.contains(temp))
				return false;
		compiler.program.values = values;
		for (const auto &value : values)
			if (value.op == Op::Output)
				compiler.program.colors.try_emplace(value.a);
		compiler.registers = registers;
		return true;
	}

	bool extend(size_t index, const ShaderRegexGroup &provider, const ShaderRegexGroup::Projection &projection, View mapping, View body)
	{
		ShaderPatch program;
		program.resources = provider.spirv_declarations;
		Compiler compiler{program, provider, &projection};
		if (!initialize(compiler, mapping))
			return false;
		auto begin = program.values.size();
		if (!compiler.map_registers(body, Compiler::Mapping::Update) || !compiler.writes_mapping)
			return false;
		// Both arms are evaluated before selection. Only the original mapping can introduce game inputs.
		for (const auto &value : std::span(program.values).subspan(begin)) {
			switch (value.op) {
			case Op::Input: case Op::Normal: case Op::SampleValue: case Op::SampleUV:
			case Op::Register: case Op::Buffer: case Op::Output: case Op::VertexInput:
				return false;
			default:
				break;
			}
		}
		for (const auto &temp : provider.temp_regs)
			compiler.registers.erase(temp);
		updates.push_back({index, begin, program.values.size()});
		instructions += body;
		values = std::move(program.values);
		registers = std::move(compiler.registers);
		return true;
	}
};
}

bool ShaderPatch::matches(const std::string &declarations, ShaderRegexScratch &scratch) const
{
	if (!selector.regex)
		return true;
	auto copy = declarations;
	return selector.patch_with(&copy, "${header}", scratch) && copy == declarations;
}

// Resource slots, component numbers and literal bits are not SSA references.
static void visit_operands(ShaderPatch::Value &value, auto visit)
{
	switch (value.op) {
	case Op::Unused: case Op::Literal: case Op::Integer: case Op::Input: case Op::Normal: case Op::Register:
	case Op::VertexInput: case Op::Buffer: case Op::Output: case Op::Ini: case Op::Size: case Op::Resample: case Op::SampleValue: case Op::SampleUV: case Op::SampleArgument: case Op::BlendInput:
		break;
	case Op::Copy: case Op::Bitcast: case Op::Component: case Op::Unary: case Op::WordIndex:
		visit(value.a);
		break;
	case Op::BufferLoad: case Op::RawLoad:
		visit(value.b);
		break;
	case Op::Load: case Op::Sample:
		visit(value.b);
		visit(value.c);
		visit(value.lod);
		visit(value.z);
		break;
	default:
		visit(value.a);
		visit(value.b);
		visit(value.c);
		break;
	}
}

struct PatchBindings {
	TextureSlots textures;
	uint64_t raw_reads = 0;
	uint64_t raw_writes;
	unsigned samplers = 0;

	explicit PatchBindings(std::span<const ShaderPatch::Value> values, uint64_t stores = 0) : raw_writes(stores)
	{
		for (const auto &value : values) {
			if (value.op == Op::RawLoad)
				raw_reads |= 1ull << value.a;
			if (value.op == Op::Sample)
				samplers |= 1u << value.sampler;
			if (value.op == Op::Sample || value.op == Op::Resample || value.op == Op::Load || value.op == Op::BufferLoad || value.op == Op::Ini || value.op == Op::Size)
				textures.include(value.a);
		}
	}

	bool uses(SpirvDeclaration resource) const
	{
		if (resource.kind == SpirvDeclarationKind::RAW_UAV_WRITE)
			return raw_writes & (1ull << resource.reg);
		if (resource.kind == SpirvDeclarationKind::RAW_UAV_READ)
			return (raw_reads & ~raw_writes) & (1ull << resource.reg);
		return resource.kind == SpirvDeclarationKind::SAMPLER ?
			(samplers & (1u << resource.reg)) != 0 : textures.contains(resource.reg);
	}
};

// Inputs in the projected assembly need only exist when the inserted effect
// actually reads them. SSA operands always precede their uses.
static void eliminate_unused(ShaderPatch &program)
{
	std::vector<bool> live(program.values.size() + 1);
	for (const auto &[name, lane] : program.vertex)
		live[lane.result] = true;
	if (program.sample_update)
		for (auto lane : program.sample_update->result)
			live[lane] = true;
	for (auto &[target, color] : program.colors) {
		for (unsigned lane = 0; lane < color.lanes.size(); ++lane) {
			const auto id = color.lanes[lane];
			const auto &value = program.values[id - 1];
			if (value.op != Op::Output || value.a != target || value.b != lane) {
				color.writes |= 1u << lane;
				live[id] = true;
			}
		}
	}
	for (size_t i = program.values.size(); i; --i) {
		auto &v = program.values[i - 1];
		if (v.op == Op::RawStore) {
			const auto &store = program.stores[v.a];
			live[store.address] = live[store.predicate] = true;
			for (auto word : store.words)
				live[word] = true;
			continue;
		}
		// Both backends reconstruct a full color. A forwarded component
		// needs code generation even when no effect consumes its value.
		if (v.op == Op::Output) {
			auto &color = program.colors.at(v.a);
			if (live[i])
				color.reads |= 1u << v.b;
			if (color.lanes[v.b] == i)
				continue;
		}
		if (!live[i] && v.op != Op::Discard) {
			v.op = Op::Unused;
			continue;
		}
		if (v.op == Op::SampleValue || v.op == Op::SampleUV)
			program.reads_sample = true;
		visit_operands(v, [&](unsigned id) { live[id] = true; });
	}
}

static void append_values(ShaderPatch &chain, const ShaderPatch &patch, std::vector<unsigned> &ids)
{
	ids.clear();
	ids.reserve(patch.values.size() + 1);
	ids.push_back(0);
	for (auto value : patch.values) {
		if (value.op == Op::Output) {
			auto prior = chain.colors.find(value.a);
			if (prior != chain.colors.end()) {
				ids.push_back(prior->second.lanes[value.b]);
				continue;
			}
		} else if (value.op == Op::SampleValue && chain.sample_update) {
			ids.push_back(chain.sample_update->result[value.a]);
			continue;
		}
		visit_operands(value, [&](unsigned &id) { id = ids[id]; });
		chain.values.push_back(value);
		ids.push_back(static_cast<unsigned>(chain.values.size()));
	}
}

bool ColorPatchChain::queue(const ShaderRegexGroup &group)
{
	const auto &next = group.translated;
	if (!next || !next->has_color() || !next->stores.empty()) {
		flush();
		return false;
	}
	pending.push_back(&group);
	return true;
}

void ColorPatchChain::flush()
{
	if (pending.empty())
		return;
	bool merged = false;
	if (pending.size() > 1) {
		ShaderPatch chain;
		std::vector<unsigned> ids;
		for (const auto *group : pending) {
			const auto &patch = *group->translated;
			append_values(chain, patch, ids);
			for (const auto &[target, color] : patch.colors)
				std::ranges::transform(color.lanes, chain.colors[target].lanes.begin(), [&](unsigned id) { return ids[id]; });
		}
		merged = emit(chain, pending);
	}
	if (merged)
		applied.append_range(pending);
	else {
		// A missing backend input must not suppress the other providers.
		for (const auto *group : pending)
			if (emit(*group->translated, std::span(&group, 1)))
				applied.push_back(group);
	}
	pending.clear();
}

static bool apply_insertions(const ShaderRegexGroup &group, std::string &text, ShaderRegexScratch &scratch)
{
	for (const auto &[name, pattern] : group.patterns) {
		if (!pattern.do_replace) {
			if (!pattern.matches(text, scratch))
				return false;
			continue;
		}
		auto replacement = pattern.replace;
		for (const auto &temp : group.temp_regs)
			substitute_shader_regex_temp(replacement, temp, "\\$" + temp);
		if (!pattern.patch_with(&text, replacement, scratch))
			return false;
	}
	return true;
}

static bool return_selector(View selector)
{
	if (selector.starts_with("(?<") || selector.starts_with("(?'")) {
		auto close = selector.find(selector[2] == '<' ? '>' : '\'', 3);
		if (close == View::npos || !selector.ends_with(')') || selector.substr(3, close - 3).find_first_of("()") != View::npos)
			return false;
		selector = selector.substr(close + 1, selector.size() - close - 2);
	}
	if (selector.starts_with('^'))
		selector.remove_prefix(1);
	if (selector.starts_with(R"(\h*)"))
		selector.remove_prefix(3);
	if (selector.ends_with('$'))
		selector.remove_suffix(1);
	return selector == "ret" || selector == R"(ret\n)" || selector == R"(ret\n?)";
}

DxilDeclaration PatchDxilDeclaration(SpirvDeclaration resource)
{
	const auto [kind, reg] = resource;
	const bool sampler = kind == SpirvDeclarationKind::SAMPLER;
	if (kind == SpirvDeclarationKind::RAW_UAV_READ)
		return {reg, D3D_SRV_DIMENSION_BUFFER, false, false, true, true};
	if (kind == SpirvDeclarationKind::RAW_UAV_WRITE)
		return {reg, D3D_SRV_DIMENSION_BUFFER, true, false, false};
	if (kind == SpirvDeclarationKind::FLOAT_BUFFER)
		return {reg, D3D_SRV_DIMENSION_BUFFER, false, false, false};
	const unsigned dimension = kind == SpirvDeclarationKind::INI_PARAMS ? D3D_SRV_DIMENSION_TEXTURE1D :
		kind == SpirvDeclarationKind::TEXTURECUBE ? D3D_SRV_DIMENSION_TEXTURECUBE :
		kind == SpirvDeclarationKind::TEXTURE2DARRAY ? D3D_SRV_DIMENSION_TEXTURE2DARRAY : D3D_SRV_DIMENSION_TEXTURE2D;
	return {reg, dimension, false, sampler, false};
}

const char *ParsePatchResources(const ShaderRegexGroup &group, int ini, std::vector<SpirvDeclaration> &resources)
{
	TextureSlots textures;
	for (const auto &line : group.declarations) {
		SpirvDeclaration resource;
		if (parse_spirv_declaration(line, ini, &resource)) {
			if (resource.kind != SpirvDeclarationKind::SAMPLER) {
				if (textures.contains(resource.reg))
					return line.c_str();
				textures.include(resource.reg);
			}
			resources.push_back(resource);
			continue;
		}
		DxilDeclaration declaration{};
		if (!parse_dxil_declaration(line, &declaration) || !declaration.uav)
			return line.c_str();
		// PCRE can select a different access mode for each matched shader.
		// Reserve possible descriptors here and retain only live accesses after substitution.
		resources.push_back({SpirvDeclarationKind::RAW_UAV_READ, declaration.reg});
		if (std::ranges::any_of(group.patterns, [](const auto &p) { return p.second.replace.contains("store_raw"); }))
			resources.push_back({SpirvDeclarationKind::RAW_UAV_WRITE, declaration.reg});
	}
	// DX11 pins IniParams at the configured slot. A different provider may
	// supply its declaration. Only a live load can retain this binding.
	if (ini >= 0 && ini < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT && !textures.contains(ini)) {
		for (const auto &[name, pattern] : group.patterns) {
			View body = pattern.replace;
			for (auto pos = body.find(ini_load); pos != View::npos; pos = body.find(ini_load, pos + ini_load.size())) {
				auto inst = assembly_instruction(body.substr(pos, body.find("\\n", pos) - pos));
				if (inst.operands.size() == 3 && binding(inst.operands[2], 't', 128) == unsigned(ini)) {
					resources.push_back({SpirvDeclarationKind::INI_PARAMS, unsigned(ini)});
					return nullptr;
				}
			}
		}
	}
	return nullptr;
}

static std::optional<ShaderRegexGroup::IniComponent> guard_component(
	const AssemblyInstruction &load, const AssemblyInstruction &branch)
{
	if (load.opcode != ini_load || load.operands.size() != 3 || branch.operands.size() != 1 ||
	    (branch.opcode != "if_z" && branch.opcode != "if_nz"))
		return {};
	auto row = integer_literal(load.operands[1]);
	auto order = swizzle(load.operands[2]), test = swizzle(branch.operands[0]);
	if (!row || test.size() != 1 || !channels.contains(test[0]) || (order.size() != 1 && order.size() != 4))
		return {};
	auto lane = order[order.size() == 1 ? 0 : channels.find(test[0])];
	if (!channels.contains(lane))
		return {};
	return ShaderRegexGroup::IniComponent{*row, lane};
}

void ShaderRegexGroup::prepare_inference()
{
	inference = infer_patch();
	if (inference == InitializeNormal && has_callbacks())
		inference = NoInference;
	if (inference != GuardInstruction)
		return;
	const auto &pattern = patterns.begin()->second;
	if (pattern.mentions_discard_offset && !pattern.mentions_dither) {
		AssemblyInstruction load;
		for (auto line : View(pattern.replace) | std::views::split(View("\\n"))) {
			if (line.empty())
				continue;
			if (load.opcode.empty())
				load = assembly_instruction(View(line));
			else {
				guard_input = guard_component(load, assembly_instruction(View(line)));
				break;
			}
		}
		return;
	}
	if (!pattern.mentions_dither)
		return;
	// Reserve implicit DX11 samplers before the SPIR-V prelude is built. Reflection
	// and the projected program retain only slots missing from the game's shader.
	bool fixed_row = true;
	View body = pattern.replace;
	for (auto line : body | std::views::split(View("\\n"))) {
		auto inst = assembly_instruction(View(line));
		if (inst.opcode.ends_with(ini_load) && inst.operands.size() == 3) {
			auto index = integer_literal(inst.operands[1]);
			fixed_row &= index && (!inferred_ini_row || inferred_ini_row == index);
			inferred_ini_row = index;
		}
		if (!inst.opcode.contains("sample_indexable(") || inst.operands.size() != 4)
			continue;
		if (auto slot = binding(inst.operands[3], 's', 16)) {
			SpirvDeclaration resource{SpirvDeclarationKind::SAMPLER, *slot};
			if (!std::ranges::contains(spirv_declarations, resource))
				spirv_declarations.push_back(resource);
		}
	}
	if (!fixed_row)
		inferred_ini_row.reset();
}

static std::shared_ptr<ShaderPatch> compile_program(const ShaderRegexGroup &group,
	const std::vector<std::string> &pattern, int ini, View projected, View mapping = {},
	const ShaderRegexGroup::Projection *projection = nullptr, const ProjectionFlow &flow = {})
{
	auto reject = [&](const char *reason) -> std::shared_ptr<ShaderPatch> {
		if (projected.empty() && (G->vk_dump_hashes || G->dx12_dump_hashes))
			LogInfo("ShaderPatchReject [%S] %s\n", group.ini_section.c_str(), reason);
		return {};
	};
	if (group.patterns.empty() || (projected.empty() && (group.patterns.size() != 1 || !group.patterns.begin()->second.do_replace)) ||
	    !group.shader_models.contains("ps_5_0") || group.dx12_match ||
	    !std::ranges::all_of(group.shader_models, [](auto &m) { return m.starts_with("ps_"); }))
		return reject("group_constraints");
	auto program = std::make_shared<ShaderPatch>();
	Compiler compiler{ *program, group, projection };
	if (group.projection_provider || group.inference)
		program->resources = group.spirv_declarations;
	else if (ParsePatchResources(group, ini, program->resources))
		return reject("declaration");
	std::string selector;
	for (auto &part : pattern)
		selector += part;
	std::string insertion;
	View body = group.patterns.begin()->second.replace;
	bool tail = false;
	if (!projected.empty()) {
		tail = projection != nullptr;
		body = projected;
		if (projection && !flow.initialize(compiler, mapping))
			return reject("mapping_operand");
		if (compiler.shared())
			compiler.valid_paths = 0;
	} else if (return_selector(selector)) {
		ShaderRegexScratch scratch;
		insertion = "ret\n";
		if (!apply_insertions(group, insertion, scratch) || !insertion.ends_with("ret\n"))
			return reject("return_insertion");
		body = View(insertion).substr(0, insertion.size() - 4);
		tail = true;
	} else if ((selector.ends_with(R"(dcl_temps\h\d+\n))") || selector.ends_with(R"(dcl_temps\h+\d+\n))")) && body.starts_with("${header}") &&
	           selector.contains("(?<header>") && !selector.contains("(?!") && !selector.contains("(?<!")) {
		body.remove_prefix(9);
	} else
		return reject("selector");
	const bool expanded = tail || !projected.empty();
	if (!expanded && !program->selector.compile(&selector))
		return reject("invalid_selector");
	while (!body.empty()) {
		auto end = body.find(expanded ? "\n" : "\\n");
		if (end == body.npos)
			return reject("line_end");
		auto line = trim(body.substr(0, end));
		body.remove_prefix(end + (expanded ? 1 : 2));
		if (line.empty())
			continue;
		if (!compiler.instruction(assembly_instruction(line), tail))
			return reject("instruction_or_operand");
	}
	if (!compiler.stack.empty() || compiler.failed || (program->has_color() && !tail))
		return reject("control_flow_or_output");
	for (auto &[target, color] : program->colors) {
		color.lanes = compiler.registers.at(std::format("o{}", target));
		if (std::ranges::contains(color.lanes, 0u))
			return reject("partial_color");
	}
	if (auto valid = compiler.valid_paths.value_or(0)) {
		if (!compiler.writes_color || compiler.writes_mapping || !program->stores.empty() ||
		    std::ranges::any_of(program->values, [&](const auto &value) {
			    return value.op == Op::Discard || (value.op == Op::RawLoad && group.inference != ShaderRegexGroup::SelectSamples) ||
			           (value.op == Op::Unary && unary_ops[value.b].opcode.starts_with("deriv_"));
		    }))
			return reject("undefined_effect");
		for (auto &[target, color] : program->colors) {
			for (unsigned lane = 0; lane < color.lanes.size(); ++lane) {
				auto &id = color.lanes[lane];
				const auto &source = program->values[id - 1];
				if (source.op == Op::Output && source.a == target && source.b == lane)
					continue;
				auto incoming = compiler.emit(Op::Output, target, lane);
				id = compiler.select_lane(valid, id, incoming);
				if (!id)
					return reject("partial_color");
			}
		}
	}
	if (!compiler.writes_color && program->stores.empty() && !std::ranges::contains(program->values, Op::Discard, &ShaderPatch::Value::op))
		return reject("no_effect");
	eliminate_unused(*program);
	if (program->reads_sample && program->colors.size() != 1)
		return reject("missing_color_target");
	const PatchBindings used(std::span(program->values).subspan(flow.values.size()), program->store_mask());
	std::erase_if(program->resources, [&](auto resource) { return !used.uses(resource); });
	if (!projected.empty())
		program->inherited_samplers = used.samplers;
	return program;
}

std::shared_ptr<const ShaderPatch> CompileShaderPatch(const ShaderRegexGroup &group,
	const std::vector<std::string> &pattern, int ini)
{
	return compile_program(group, pattern, ini, {});
}

static View take(View &text)
{
	auto end = text.find('\n');
	auto line = trim(text.substr(0, end));
	text.remove_prefix(end == View::npos ? text.size() : end + 1);
	return line;
}

// A projection supplies the pass context. Only the texture operand may
// change inside a sample, so the backend can clone the game's instruction.
static std::vector<SampleReplacement> compile_sample_overrides(View original, View patched, const ShaderRegexGroup &provider,
	const SampleReplacement *prior = nullptr, std::optional<unsigned> first_temp = {})
{
	std::vector<SampleReplacement> replacements;
	while (!original.empty()) {
		auto fallback = original;
		if (prior)
			take(original);
		auto line = take(original);
		auto replacement = take(patched);
		if (!prior && line == replacement)
			continue;
		auto sample = assembly_instruction(line);
		SampleMethod method;
		if (sample.opcode == "sample_indexable(texture2d)(float,float,float,float)")
			method = SampleMethod::Implicit;
		else if (sample.opcode == "sample_b_indexable(texture2d)(float,float,float,float)")
			method = SampleMethod::Bias;
		else if (sample.opcode == "sample_l_indexable(texture2d)(float,float,float,float)")
			method = SampleMethod::Level;
		else if (sample.opcode == "sample_d_indexable(texture2d)(float,float,float,float)")
			method = SampleMethod::Grad;
		else
			return {};
		const auto &args = sample.operands;
		if (args.size() != (method == SampleMethod::Implicit ? 4 : method == SampleMethod::Grad ? 6 : 5))
			return {};
		auto texture = binding(args[2], 't', 128);
		auto sampler = binding(args[3], 's', 16);
		auto size = assembly_instruction(replacement);
		if (!texture || !sampler || size.opcode != "resinfo_indexable(texture2d)(float,float,float,float)" ||
		    size.operands.size() != 3 || integer_literal(size.operands[1]) != 0)
			return {};
		auto slot = binding(size.operands[2], 't', 128);
		auto temp = reg(size.operands[0]);
		auto declared = [&](View name) {
			if (first_temp) {
				auto index = binding(name, 'r', 4096);
				return index && *index >= *first_temp && *index - *first_temp < provider.temp_regs.size();
			}
			return name.starts_with('$') && provider.temp_regs.contains(std::string(name.substr(1)));
		};
		if (!slot || *slot == *texture || !declared(temp) || !swizzle(size.operands[0]).starts_with('x') ||
		    !swizzle(size.operands[2]).starts_with('x'))
			return {};
		auto test = assembly_instruction(take(patched));
		View flag = temp, lane = "x";
		if (test.opcode == "add") {
			const auto &sum = test.operands;
			if (sum.size() != 3 || !swizzle(size.operands[0]).starts_with("xy") ||
			    !swizzle(size.operands[2]).starts_with("xy") || reg(sum[1]) != temp || reg(sum[2]) != temp ||
			    swizzle(sum[1]) != "x" || swizzle(sum[2]) != "y")
				return {};
			flag = reg(sum[0]);
			lane = swizzle(sum[0]);
			if (!declared(flag) || lane.size() != 1 || !channels.contains(lane))
				return {};
			test = assembly_instruction(take(patched));
		}
		if (test.opcode != "if_nz" || test.operands.size() != 1 || reg(test.operands[0]) != flag ||
		    swizzle(test.operands[0]) != lane)
			return {};
		auto alternate_line = take(patched);
		auto alternate = assembly_instruction(alternate_line);
		if (alternate.opcode != sample.opcode || alternate.operands.size() != args.size() ||
		    binding(alternate.operands[2], 't', 128) != slot || swizzle(alternate.operands[2]) != swizzle(args[2]) ||
		    take(patched) != "else")
			return {};
		if (prior) {
			if (!patched.starts_with(fallback))
				return {};
			patched.remove_prefix(fallback.size());
			original = {};
		} else {
			if (take(patched) != line)
				return {};
			fallback = fallback.substr(0, fallback.size() - original.size());
		}
		if (take(patched) != "endif")
			return {};
		alternate.operands[2] = args[2];
		if (alternate.operands != args || std::ranges::none_of(provider.spirv_declarations, [&](const auto &d) {
				return d.kind == SpirvDeclarationKind::TEXTURE2D && d.reg == *slot;
			}))
			return {};
		auto &request = replacements.emplace_back();
		request.source = prior ? prior->source : SampleKey{method, *texture, *sampler};
		request.replacement = *slot;
		request.layers = prior ? prior->layers + 1 : 1;
		for (unsigned i = 0; i < request.branches.size(); ++i)
			request.branches[i] = std::format("if_nz r{}.{}\n{}\nelse\n{}endif\n",
				128 * (i + 1) + *slot, lane, alternate_line, fallback);
	}
	if (!patched.empty())
		return {};
	return replacements;
}

std::string SampleReplacement::prefix(std::string_view id, unsigned layer)
{
	return layer > 1 ? std::format("%zz_override{}_{}_", id, layer - 1) : std::format("%zz_override{}_", id);
}

void ShaderPatchInference::commit_texture(const std::string &original, unsigned slot)
{
	if (occupied.contains(slot))
		return;
	if (declarations.empty())
		declarations = original;
	occupied.include(slot);
	const auto temps = declarations.rfind("dcl_temps ");
	declarations.insert(temps == std::string::npos ? declarations.size() : temps,
		std::format("dcl_resource_texture2d (float,float,float,float) t{}\n", slot));
}

void ShaderPatchInference::commit(const std::string &original, std::span<const SampleReplacement> replacements)
{
	for (const auto &request : replacements) {
		commit_texture(original, request.replacement);
		active.insert_or_assign(request.source, request);
	}
}

namespace {
// FXC may sample a blend in the opposite order. Key the relationship from
// the edited input to its sibling, including the weights on all four lanes.
static uint64_t blend_signature(unsigned texture, unsigned sibling, unsigned sampler, unsigned target, float weight, float other)
{
	const uint32_t fields[]{texture, sibling, sampler, target, std::bit_cast<uint32_t>(weight), std::bit_cast<uint32_t>(other)};
	return fnv_64_buf(fields, sizeof(fields));
}
}

uint64_t ShaderPatchInference::observe_sample(View assembly, View patched, const ShaderRegexGroup &group, unsigned first_temp)
{
	constexpr View lookup = "sample_indexable(texture2d)(float,float,float,float)";
	View source = assembly;
	auto start = source.find(lookup);
	if (start == View::npos)
		return 0;
	source.remove_prefix(start);
	auto first = take(source);
	auto multiply = assembly_instruction(take(source));
	auto second = take(source);
	auto add = assembly_instruction(take(source));
	if (multiply.opcode != "mul" || multiply.operands.size() != 3 || add.opcode != "mad" || add.operands.size() != 4 ||
	    take(source) != "ret" || source.contains(lookup))
		return 0;
	auto a = assembly_instruction(first), b = assembly_instruction(second);
	auto direct = [&](const AssemblyInstruction &inst) {
		auto &args = inst.operands;
		return inst.opcode == lookup && args.size() == 4 && binding(args[0], 'r', 4096) && swizzle(args[0]) == "xyzw" &&
			binding(args[1], 'v', 32) && swizzle(args[1]) == "xyxx" && swizzle(args[2]) == "xyzw";
	};
	auto target = binding(add.operands[0], 'o', 8);
	if (!direct(a) || !direct(b) || a.operands[1] != b.operands[1] || a.operands[3] != b.operands[3] ||
	    multiply.operands[1] != a.operands[0] || add.operands[1] != b.operands[0] || add.operands[3] != multiply.operands[0] ||
	    multiply.operands[0] == b.operands[0] || swizzle(multiply.operands[0]) != "xyzw" ||
	    !target || swizzle(add.operands[0]) != "xyzw")
		return 0;
	auto left = binding(a.operands[2], 't', 128), right = binding(b.operands[2], 't', 128), sampler = binding(a.operands[3], 's', 16);
	auto uniform = [](View value) {
		auto weight = literal<float>(value);
		for (unsigned i = 1; i < 4; ++i)
			if (literal<float>(value, i) != weight)
				return std::optional<float>{};
		return weight;
	};
	auto x = uniform(multiply.operands[2]), y = uniform(add.operands[2]);
	if (!left || !right || left == right || !sampler || !x || !y || x == y)
		return 0;
	auto changed = [&](View line) {
		const auto offset = size_t(line.data() - assembly.data());
		const auto end = offset + line.size() + 1;
		if (end > assembly.size() || patched.size() <= assembly.size())
			return false;
		if (group.inference == ShaderRegexGroup::UpdateSample)
			return patched.starts_with(assembly.substr(0, end)) && patched.ends_with(assembly.substr(end));
		if (!patched.starts_with(assembly.substr(0, offset)) || !patched.ends_with(assembly.substr(end)))
			return false;
		return compile_sample_overrides(assembly.substr(offset, end - offset),
			patched.substr(offset, end - offset + patched.size() - assembly.size()), group, nullptr, first_temp).size() == 1;
	};
	const bool edit_a = changed(first);
	if (edit_a == changed(second))
		return 0;
	return edit_a ? blend_signature(*left, *right, *sampler, *target, *x, *y) : blend_signature(*right, *left, *sampler, *target, *y, *x);
}

namespace {
enum class Evidence { Pattern, DataFlow, Observed };

struct CandidateScore {
	Evidence level;
	unsigned points;

	constexpr CandidateScore(Evidence level = Evidence::Pattern, bool bounded = false) :
		level(level), points(60 + (level >= Evidence::DataFlow ? 25 : 0) +
			(level == Evidence::Observed ? 15 : 0) + (bounded ? 10 : 0)) {}
};

CandidateScore sample_score(const ShaderRegexGroup &provider, std::span<const SampleContext> samples, SampleKey key)
{
	constexpr CandidateScore pattern{Evidence::Pattern};
	const auto observed = provider.sample_source;
	if (!observed || observed == UINT64_MAX || samples.size() != 2 ||
	    !samples[1].blend_with_previous || !samples[1].blend_target)
		return pattern;
	const auto &a = samples[0], &b = samples[1];
	if (a.key.method != SampleMethod::Implicit || b.key.method != SampleMethod::Implicit ||
	    a.key.texture == b.key.texture || !b.forms_pair_with(a) || (key != a.key && key != b.key) ||
	    a.transform != UVTransform{InputUV{0, 1}} || b.transform != a.transform ||
	    a.key.site != SIZE_MAX || b.key.site != SIZE_MAX)
		return pattern;
	const auto [x, y] = *b.blend_with_previous;
	auto signature = key == a.key ? blend_signature(a.key.texture, b.key.texture, key.sampler, *b.blend_target, x, y) :
		blend_signature(b.key.texture, a.key.texture, key.sampler, *b.blend_target, y, x);
	return signature == observed ? CandidateScore{Evidence::Observed} : pattern;
}

struct CandidateRanking {
	size_t count = 0;
	CandidateScore best{};
	unsigned second = 0;

	bool consider(CandidateScore score) {
		if (!count++ || score.points > best.points) {
			second = best.points;
			best = score;
			return true;
		}
		second = (std::max)(second, score.points);
		return false;
	}

	bool accepted(const ShaderRegexGroup &provider) const {
		const auto [min_score, min_margin] = provider.candidate_policy;
		const unsigned margin = best.points - second;
		const bool tied = count > 1 && !margin;
		const bool low_score = best.points < min_score;
		const bool weak = count > 1 && (tied || low_score || margin < min_margin);
		if (ShaderStats::enabled.load(std::memory_order_relaxed)) {
			using namespace ShaderStats;
			auto &metric = !count ? no_matches : count == 1 ? unique_matches : tied ? ambiguous_matches :
				weak ? weak_matches : ranked_matches;
			metric.add();
			if (count > 1) {
				auto operation = provider.inference == ShaderRegexGroup::NormalizeVector ? "NormalizeVector" :
					provider.inference == ShaderRegexGroup::TransformNormal ? "TransformNormal" :
					provider.inference == ShaderRegexGroup::SelectSamples ? "SelectSamples" :
					provider.inference == ShaderRegexGroup::UpdateSample ? "UpdateSample" : "SelectTexture";
				auto evidence = best.level == Evidence::Observed ? "DX11 blend" :
					best.level == Evidence::DataFlow ? "data flow" : "pattern";
				LogInfo("Shader candidates [%S] %s, eligible %zu, best %u (%s), second %u, margin %u, minimum score %u, minimum margin %u, %s\n",
					provider.ini_section.c_str(), operation, count, best.points, evidence, second, margin,
					unsigned(min_score), unsigned(min_margin),
					tied ? "tied" : low_score ? "insufficient score" : weak ? "insufficient margin" : "ranked");
			}
		}
		return count && !weak;
	}
};
}

struct SampleProjection {
	const SampleContext &first;
	unsigned base;

	unsigned argument = base + 5;
	unsigned coordinate = base + 3;
	unsigned condition = base + 6;

	unsigned uv(const SampleContext &sample) const {
		return coordinate + (sample.transform != first.transform);
	}

	std::string sum_input(const BufferSum &sum) const {
		return std::format("add r{}.x, cb{}[{}].x, cb{}[{}].x\n",
			argument, sum.first.slot, sum.first.index, sum.second.slot, sum.second.index);
	}

	std::string coordinates(const SampleContext &sample) const {
		if (std::holds_alternative<SelectedUV>(sample.transform))
			return std::format("movc r{0}.xy, r{1}.xxxx, v{2}.zwzz, v{2}.xyxx\n",
				uv(sample), condition + (sample.transform != first.transform), sample.input);
		if (auto scale = std::get_if<ConstantBufferComponent>(&sample.transform))
			return std::format("mul r{0}.xy, v{1}.xyxx, cb{2}[{3}].{4}{4}{4}{4}\n",
				uv(sample), sample.input, scale->row.slot, scale->row.index, channels[scale->lane]);
		if (auto offset = std::get_if<UVOffset>(&sample.transform))
			// The native scalar has no DXBC register lane. Both allocations must agree.
			return std::format("mad r{0}.zw, {1}r{0}.zzzw, r{2}.{3}, v{4}.xxxy\n",
				base + 2, *offset == UVOffset::Subtract ? "-" : "", base + 3, base ? "wwww" : "zzzz", sample.input);
		return {};
	}

	std::string inputs(const SampleContext &last) const {
		std::string text;
		if (auto sum = std::get_if<BufferSum>(&first.argument))
			text = sum_input(*sum);
		text += coordinates(first);
		if (first.transform != last.transform)
			text += coordinates(last);
		return text;
	}

	std::string lookup(const SampleContext &sample, unsigned offset, unsigned texture, bool packed) const {
		const auto &key = sample.key;
		const auto *direct = std::get_if<InputUV>(&sample.transform);
		auto suffix = key.method == SampleMethod::Bias ? "_b" : key.method == SampleMethod::Level ? "_l" : "";
		const auto [u, v] = direct ? *direct : sample.computed_uv() ? InputUV{0, 1} : InputUV{2, 3};
		std::string instruction = std::format("sample{}_indexable(texture2d)(float,float,float,float) r{}.{}, {}{}.{}{}{}{}, t{}.{}, s{}",
			suffix, base + offset, packed ? "xyz" : "xyzw", direct ? 'v' : 'r', direct ? sample.input : sample.computed_uv() ? uv(sample) : base + 2,
			channels[u], channels[v], channels[u], channels[u], texture, packed ? "xywz" : "xyzw", key.sampler);
		if (auto literal = std::get_if<float>(&sample.argument))
			instruction += std::format(", l({:.6f})", *literal);
		else if (auto buffer = std::get_if<ConstantBufferRow>(&sample.argument))
			instruction += std::format(", cb{}[{}].x", buffer->slot, buffer->index);
		else if (std::holds_alternative<BufferSum>(sample.argument))
			instruction += std::format(", r{}.x", argument);
		instruction += '\n';
		return instruction;
	}
};

void ShaderPatchInference::project(const std::string &original, std::span<const SampleContext> samples, std::span<const MaterialAlias> aliases)
{
	for (const auto &alias : aliases) {
		auto uses_texture = [&](const SampleContext &sample) { return sample.key.texture == alias.texture; };
		auto match = std::ranges::find_if(samples, uses_texture);
		if (match == samples.end() || active.contains(match->key) || occupied.contains(alias.slot) ||
		    std::any_of(match + 1, samples.end(), uses_texture))
			continue;
		// The native binding already supplies the first choice. Only the regex sees this branch.
		SampleReplacement projected{match->key, alias.slot};
		const bool packed = !match->multiplier && match->normal.red_alpha_green && !match->normal.rg;
		for (unsigned i = 0; i < projected.branches.size(); ++i) {
			const SampleProjection projection{*match, i * match->temporary_count()};
			projected.branches[i] = std::format("if_nz r{}.{}\n{}else\n{}endif\n",
				128 * (i + 1) + alias.slot, alias.lane,
				projection.lookup(*match, 0, alias.slot, packed), projection.lookup(*match, 0, alias.texture, packed));
		}
		commit(original, std::span(&projected, 1));
	}
}

// An empty match may depend on a branch that another provider has not
// produced yet. An ambiguous or invalid match must never be retried.
std::optional<std::vector<SampleReplacement>> ShaderPatchInference::infer(const std::string &header, const ShaderRegexGroup &provider,
	std::span<const SampleContext> samples, ShaderRegexScratch &scratch) const
{
	ShaderStats::Timer evaluation(ShaderStats::inference);
	if (std::ranges::any_of(provider.spirv_declarations, [&](const auto &d) { return occupied.contains(d.reg); }))
		return {};
	std::vector<SampleReplacement> found, best;
	CandidateRanking ranking;
	const auto count = provider.spirv_declarations.size();
	auto probe = [&](const std::string &instructions, bool second, const SampleReplacement *prior,
	                 std::span<const SampleContext> window) {
		auto patched = header + instructions;
		if (!apply_insertions(provider, patched, scratch))
			return !second;
		if (!patched.starts_with(header))
			return false;
		auto replacements = compile_sample_overrides(instructions, View(patched).substr(header.size()), provider, prior);
		if (replacements.size() != count || (count == 2 && replacements[0].replacement == replacements[1].replacement))
			return false;
		for (size_t i = 0; i < window.size(); ++i) {
			const auto key = window[i].key;
			// Filtering an occupied sibling before matching could make a broad selector look unique.
			if (key.site != SIZE_MAX && active.contains(key))
				return false;
			replacements[i].source = key;
		}
		if (second) {
			for (size_t i = 0; i < count; ++i) {
				if (replacements[i].source != found[i].source || replacements[i].replacement != found[i].replacement)
					return false;
				found[i].branches[1] = std::move(replacements[i].branches[1]);
			}
		} else
			found = std::move(replacements);
		return true;
	};
	for (size_t start = 0; start + count <= samples.size(); ++start) {
		auto window = samples.subspan(start, count);
		if (std::ranges::any_of(window, [&](const SampleContext &item) {
				auto it = active.find(item.key);
				return item.key.site == SIZE_MAX && it != active.end() && it->second.layers;
			}))
			continue;
		if (count == 2) {
			const auto &a = window[0], &b = window[1];
			if (!b.forms_pair_with(a) || a.key.method != b.key.method || a.argument != b.argument)
				continue;
		}
		// Native SSA has no DXBC temporary numbers. Both assignments must
		// produce the same source-to-replacement bindings.
		const auto &first = window.front();
		found.clear();
		for (unsigned base : {0u, (std::max)(first.temporary_count(), window.back().temporary_count())}) {
			SampleProjection projection{first, base};
			auto instructions = projection.inputs(window.back());
			const auto &normal = window.front().normal;
			const bool decode = count == 1 && !window.front().multiplier && normal.red_alpha_green != normal.rg;
			const bool packed = decode && normal.red_alpha_green;
			for (size_t i = 0; i < count; ++i) {
				const auto &sample = window[i];
				instructions += projection.lookup(sample, static_cast<unsigned>(i), sample.key.texture, packed);
			}
			for (size_t i = 0; i < count; ++i) {
				const auto &sample = window[i];
				if (sample.multiplier)
					instructions += std::format("mul r{0}.{1}, r{0}.{1}, cb{2}[{3}].{1}\n", base + i, sample.mask, sample.multiplier->slot, sample.multiplier->index);
			}
			if (decode) {
				if (packed)
					instructions += std::format("mul r{0}.x, r{0}.x, r{0}.z\n", base);
				if (!packed && normal.ba)
					instructions += std::format("mad r{0}.xyzw, r{0}.xyzw, l(2.000000, 2.000000, 2.000000, 2.000000), l(-1.000000, -1.000000, -1.000000, -1.000000)\n", base);
				else
					instructions += std::format("mad r{0}.xy, r{0}.xyxx, l(2.000000, 2.000000, 0.000000, 0.000000), l(-1.000000, -1.000000, 0.000000, 0.000000)\n", base);
				instructions += std::format(
					"dp2 r{1}.x, r{0}.xyxx, r{0}.xyxx\n"
					"min r{1}.x, r{1}.x, l(1.000000)\n"
					"add r{1}.x, -r{1}.x, l(1.000000)\n"
					"sqrt r{1}.x, r{1}.x\n", base, base + 1);
			}
			if (!probe(instructions, base != 0, nullptr, window))
				return {};
			if (found.empty())
				break;
		}
		if (!found.empty() && ranking.consider(count == 1 && active.empty() ?
		    sample_score(provider, samples, found.front().source) : CandidateScore{Evidence::Pattern}))
			best = std::move(found);
	}
	if (count == 1) {
		// A projected branch also contains the original lookup. Do not match a direct replacement twice.
		const bool direct_match = !best.empty();
		for (const auto &[key, prior] : active) {
			if (direct_match && !prior.layers)
				continue;
			found.clear();
			if (!probe(prior.branches[0], false, &prior, {}) ||
			    (!found.empty() && !probe(prior.branches[1], true, &prior, {})))
				return {};
			if (!found.empty() && ranking.consider({Evidence::Pattern}))
				best = std::move(found);
		}
	}
	if (!ranking.accepted(provider) && ranking.count)
		return {};
	return best;
}

// Only substitute an external sample on a path where that texture has nonzero dimensions.
static bool guarded_texture(const Compiler &compiler, unsigned slot)
{
	const auto &values = compiler.program.values;
	auto dimension = [&](unsigned id) {
		const auto &component = values[id - 1];
		if (component.op != Op::Component || component.b > 1)
			return false;
		const auto &vector = values[component.a - 1];
		return vector.op == Op::Size && vector.a == slot;
	};
	for (const auto &branch : compiler.stack) {
		auto test = values[branch.test - 1];
		bool nonzero = branch.alternate;
		if (test.op == Op::Not) {
			test = values[test.a - 1];
			nonzero = !nonzero;
		}
		if (!nonzero || test.op != Op::UIntEqual || values[test.b - 1].op != Op::Integer || values[test.b - 1].a)
			continue;
		auto id = test.a;
		if (values[id - 1].op == Op::Bitcast)
			id = values[id - 1].a;
		const auto &size = values[id - 1];
		if (dimension(id) || (size.op == Op::Add && dimension(size.a) && dimension(size.b)))
			return true;
	}
	return false;
}

static bool compile_sample_choice(Compiler &compiler, const SampleKey &key, const AssemblyInstruction &source, View block)
{
	auto &program = compiler.program;
	auto destination = reg(source.operands[0]);
	Lanes original;
	for (unsigned lane = 0; lane < 4; ++lane)
		original[lane] = compiler.emit(Op::SampleValue, lane);
	compiler.registers[destination] = original;
	bool alternate = false, fallback = false;
	while (!block.empty()) {
		auto line = assembly_instruction(take(block));
		if (line.opcode == "if_nz" || line.opcode == "if_z" || line.opcode == "else" || line.opcode == "endif") {
			if (!compiler.control(line.opcode, line.operands) || compiler.failed)
				return false;
			continue;
		}
		auto &args = line.operands;
		if (line.opcode != source.opcode || args.size() != source.operands.size() ||
		    swizzle(args[2]) != swizzle(source.operands[2]))
			return false;
		auto slot = binding(args[2], 't', 128);
		args[2] = source.operands[2];
		if (!slot || args != source.operands)
			return false;
		auto &lanes = compiler.registers[destination];
		if (*slot == key.texture) {
			lanes = original;
			fallback = true;
		} else {
			if (!std::ranges::contains(program.resources, SpirvDeclaration{SpirvDeclarationKind::TEXTURE2D, *slot}) ||
			    !guarded_texture(compiler, *slot))
				return false;
			auto vector = compiler.emit(Op::Resample, *slot, 0, 0, Type::Vector);
			for (unsigned lane = 0; lane < 4; ++lane)
				lanes[lane] = compiler.emit(Op::Component, vector, lane);
			alternate = true;
		}
	}
	if (!fallback || !alternate || compiler.failed || !compiler.stack.empty() || program.has_color())
		return false;
	program.sample_update.emplace(key, compiler.registers.at(destination));
	eliminate_unused(program);
	return true;
}

struct SampleBranch {
	bool selection = false;
	View discard, update;
	std::vector<View> writes;

	bool parse(View begin, View &body, Compiler &compiler)
	{
		unsigned depth = 1;
		while (depth) {
			if (body.empty())
				return false;
			auto line = assembly_instruction(take(body));
			if (line.opcode == "if_nz" || line.opcode == "if_z")
				++depth;
			else if (line.opcode == "endif")
				--depth;
			else if (line.opcode == "discard_z" || line.opcode == "discard_nz") {
				if (!discard.empty())
					return false;
				discard = begin.substr(0, begin.size() - body.size());
			} else if (!line.operands.empty()) {
				if (!line.operands[0].starts_with('$') && !line.operands[0].starts_with('r') && !line.operands[0].starts_with('o'))
					return false;
				if (line.opcode.starts_with("sample") && line.operands[0].starts_with('r'))
					selection = true;
				if (line.operands[0].starts_with('$'))
					writes.push_back(compiler.register_name(reg(line.operands[0])));
				if (line.operands[0].starts_with('r')) {
					auto dest = reg(line.operands[0]);
					if (!update.empty() && update != dest)
						return false;
					update = dest;
				}
			}
		}
		return true;
	}
};

static std::vector<ShaderPatch> compile_sample_sequence(const std::string &header, const ShaderRegexGroup &provider,
	std::span<const SampleContext> samples, ShaderRegexScratch &scratch, unsigned base)
{
	const auto &first = samples.front();
	auto text = header;
	std::map<BufferSum, unsigned> sums;
	std::map<uint32_t, unsigned> selections;
	std::vector<std::string> lookups;
	unsigned next = base + 8 + unsigned(samples.size());
	for (const auto &sample : samples) {
		const auto index = unsigned(lookups.size());
		if ((index && !samples[index - 1].following) ||
		    sample.input != first.input || sample.transform.index() != first.transform.index() ||
		    sample.key.method == SampleMethod::Grad || std::holds_alternative<UVOffset>(sample.transform) ||
		    (!std::holds_alternative<SelectedUV>(sample.transform) && sample.transform != first.transform))
			break;

		SampleProjection projection{sample, base};
		if (auto sum = std::get_if<BufferSum>(&sample.argument)) {
			auto [it, inserted] = sums.try_emplace(*sum, next);
			projection.argument = it->second;
			if (inserted) {
				++next;
				text += projection.sum_input(*sum);
			}
		}
		if (auto uv = std::get_if<SelectedUV>(&sample.transform)) {
			auto [it, inserted] = selections.try_emplace(uv->condition, next);
			projection.coordinate = it->second;
			projection.condition = it->second + 1;
			if (inserted) {
				next += 2;
				text += projection.coordinates(sample);
			}
		} else if (!index) {
			text += projection.coordinates(sample);
		}
		auto line = projection.lookup(sample, 8 + index, sample.key.texture, false);
		if (sample.key.method != SampleMethod::Implicit && std::holds_alternative<std::monostate>(sample.argument)) {
			line.pop_back();
			line += std::format(", r{}.x\n", next++);
		}
		lookups.push_back(std::move(line));
	}
	if (lookups.empty())
		return {};
	for (size_t i = 0; i < lookups.size(); ++i) {
		if (i)
			text += *samples[i - 1].following;
		text += lookups[i];
	}
	const auto end_of_samples = text.size();
	std::map<View, std::string> outputs;
	for (View declarations = header; !declarations.empty();) {
		auto line = take(declarations);
		if (line.starts_with("dcl_output o") && line.ends_with(".xyzw")) {
			auto dest = line.substr(11);
			auto &source = outputs[reg(dest)];
			source = std::format("r{}.xyzw", next + outputs.size());
			text += std::format("mov {}, {}\n", dest, source);
		}
	}
	text += "ret\n";
	const auto original = text;
	if (!apply_insertions(provider, text, scratch) || !text.starts_with(header))
		return {};

	const ShaderRegexGroup::Projection inputs{.shared = true};
	ShaderPatch setup;
	setup.resources = provider.spirv_declarations;
	Compiler prelude{setup, provider, &inputs};
	std::string effect, mapping;
	std::set<View> mapped;
	std::vector<ShaderPatch> programs;
	auto body = View(text).substr(header.size());
	auto expected = View(original).substr(header.size(), end_of_samples - header.size());
	const auto outputs_text = View(original).substr(end_of_samples);
	size_t index = 0;
	while (!body.empty()) {
		const auto begin = body;
		auto inst = assembly_instruction(take(body));
		if (inst.opcode != "if_nz" && inst.opcode != "if_z") {
			if (inst.opcode.empty())
				continue;
			const auto line = begin.substr(0, begin.size() - body.size());
			if (!inst.operands.empty() && inst.operands[0].starts_with('$')) {
				if (!prelude.instruction(std::move(inst), false) || setup.has_color() || prelude.failed)
					return {};
				effect += line;
			} else if (expected.starts_with(line)) {
				if (line == lookups[index])
					++index;
				expected.remove_prefix(line.size());
			} else if (!expected.empty() || !outputs_text.contains(line)) {
				return {};
			}
			continue;
		}
		SampleBranch branch;
		if (!branch.parse(begin, body, prelude))
			return {};
		auto &[selection, discard, update, writes] = branch;
		if (!selection) {
			if (!discard.empty()) {
				auto &mask = programs.emplace_back();
				mask.resources = setup.resources;
				mask.values = setup.values;
				Compiler compiler{mask, provider, &inputs, prelude.registers};
				while (!discard.empty())
					if (!compiler.instruction(assembly_instruction(take(discard)), false) || mask.has_color())
						return {};
				if (compiler.failed)
					return {};
				eliminate_unused(mask);
				const PatchBindings used(mask.values);
				if (used.raw_reads || !std::ranges::contains(mask.values, Op::Size, &ShaderPatch::Value::op))
					return {};
				mask.inherited_samplers = used.samplers;
				for (auto resource : mask.resources)
					if (resource.kind == SpirvDeclarationKind::SAMPLER)
						mask.inherited_samplers &= ~(1u << resource.reg);
			}
			auto block = begin.substr(0, begin.size() - body.size());
			if (!update.empty()) {
				if (!index || !discard.empty() || programs.empty() || !programs.back().sample_update ||
				    programs.back().sample_update->source != samples[index - 1].key ||
				    binding(update, 'r', 4096) != base + 7 + index)
					return {};
				auto &program = programs.back();
				ShaderPatch edit;
				edit.resources = setup.resources;
				edit.values = setup.values;
				Compiler compiler{edit, provider, &inputs, prelude.registers};
				auto &lanes = compiler.registers[update];
				for (unsigned lane = 0; lane < 4; ++lane)
					lanes[lane] = compiler.emit(Op::SampleValue, lane);
				if (!compiler.map_registers(block, Compiler::Mapping::Update) || edit.has_color())
					return {};
				auto result = compiler.registers.at(update);
				if (std::ranges::any_of(result, [&](auto id) { return !id || compiler.type(id) != Type::Float; }))
					return {};
				std::vector<unsigned> ids;
				append_values(program, edit, ids);
				std::ranges::transform(result, program.sample_update->result.begin(), [&](auto id) { return ids[id]; });
				eliminate_unused(program);
				block = {};
			}
			while (!block.empty()) {
				auto line = take(block);
				auto op = assembly_instruction(line);
				if (op.opcode.starts_with("discard_"))
					continue;
				if (!op.operands.empty()) {
					auto dest = reg(op.operands.front());
					if (auto found = outputs.find(dest); found != outputs.end() && mapped.insert(found->first).second)
						mapping += std::format("mov {}, {}.xyzw\n", found->second, dest);
				}
				effect += line;
				effect += '\n';
			}
			for (auto name : writes)
				prelude.registers.erase(name);
			continue;
		}

		if (index >= lookups.size() || !expected.starts_with(lookups[index]))
			return {};
		expected.remove_prefix(lookups[index].size());
		auto source = assembly_instruction(trim(View(lookups[index]).substr(0, lookups[index].size() - 1)));
		auto block = begin.substr(0, begin.size() - body.size());
		auto &program = programs.emplace_back();
		program.resources = setup.resources;
		program.values = setup.values;
		Compiler compiler{program, provider, &inputs, prelude.registers};
		if (!compile_sample_choice(compiler, samples[index].key, source, block))
			return {};
		++index;
	}
	if (!expected.empty() || std::ranges::none_of(programs, [](auto &p) { return p.sample_update.has_value(); }))
		return {};
	if (!mapping.empty()) {
		auto color = compile_program(provider, {}, -1, effect, mapping, &inputs);
		if (color && color->has_color() && color->stores.empty() && std::ranges::none_of(color->values, [](auto value) {
				return value.op == Op::Buffer || value.op == Op::Register;
			})) {
			for (auto resource : color->resources)
				if (resource.kind == SpirvDeclarationKind::SAMPLER)
					color->inherited_samplers &= ~(1u << resource.reg);
			programs.push_back(std::move(*color));
		}
	}
	return programs;
}

static std::vector<ShaderPatch> infer_sample_sequence(const std::string &header, const ShaderRegexGroup &provider,
	std::span<const SampleContext> samples, ShaderRegexScratch &scratch)
{
	ShaderStats::Timer evaluation(ShaderStats::inference);
	if (samples.empty() || samples.size() > 128)
		return {};
	CandidateRanking ranking;
	std::vector<ShaderPatch> programs;
	std::string narrowed;
	const auto *declarations = &header;
	auto same_edit = [](const ShaderPatch &a, const ShaderPatch &b) {
		return a.sample_update == b.sample_update && a.values == b.values && a.colors == b.colors &&
			a.resources == b.resources && a.inherited_samplers == b.inherited_samplers && a.reads_sample == b.reads_sample;
	};
	auto consider = [&](const std::string &projection, Evidence evidence) {
		auto candidate = compile_sample_sequence(projection, provider, samples, scratch, 0);
		if (!candidate.empty() && !std::ranges::equal(candidate, programs, same_edit) && ranking.consider({evidence})) {
			declarations = &projection;
			programs = std::move(candidate);
		}
	};
	consider(header, Evidence::DataFlow);
	const auto &first = samples.front();
	if (auto uv = std::get_if<InputUV>(&first.transform); uv && *uv == InputUV{0, 1}) {
		auto row = std::format("dcl_input_ps linear v{}.xy", first.input);
		auto start = header.find(row + "zw\n");
		if (start != View::npos) {
			narrowed = header;
			narrowed.erase(start + row.size(), 2);
			consider(narrowed, Evidence::Pattern);
		}
	}
	if (!ranking.accepted(provider))
		return {};
	auto check = compile_sample_sequence(*declarations, provider, samples, scratch, 256);
	if (!std::ranges::equal(programs, check, same_edit))
		return {};
	for (auto &program : programs) {
		if (std::ranges::any_of(program.values, [](auto value) { return value.op == Op::Register || value.op == Op::Buffer; }))
			return {};
		const PatchBindings used(program.values);
		if (program.sample_update)
			for (auto &value : program.values)
				if (value.op == Op::Sample && value.sampler != program.sample_update->source.sampler &&
				    !std::ranges::contains(program.resources, SpirvDeclaration{SpirvDeclarationKind::SAMPLER, value.sampler}))
					return {};
		std::erase_if(program.resources, [&](auto resource) { return !used.uses(resource); });
	}
	auto &bindings = programs.front().resources;
	for (const auto &program : programs | std::views::drop(1))
		for (auto resource : program.resources)
			if (!std::ranges::contains(bindings, resource))
				bindings.push_back(resource);
	return programs;
}

static std::string projected_literal(float value)
{
	auto text = std::format("{:.6f}", value);
	return number<float>(text) == value ? text : std::format("{}", value);
}

struct SampleEdit {
	size_t provider;
	ShaderPatch program;
	std::array<std::string, 2> inserted;
};

struct SampleEditChain {
	std::vector<std::unique_ptr<SampleEdit>> edits;
	std::vector<SpirvDeclaration> resources;
	size_t values = 0;

	SampleKey source() const { return edits.front()->program.sample_update->source; }

	void append(size_t provider, std::unique_ptr<SampleEdit> edit)
	{
		if (values + edit->program.values.size() > Compiler::value_limit)
			return;
		const auto start = resources.size();
		for (auto resource : edit->program.resources) {
			auto existing = std::ranges::find(resources, resource.reg, &SpirvDeclaration::reg);
			if (existing == resources.end())
				resources.push_back(resource);
			else if (*existing != resource) {
				resources.resize(start);
				return;
			}
		}
		values += edit->program.values.size();
		edit->provider = provider;
		edits.push_back(std::move(edit));
	}

	void merge(ShaderPatch &chain) const
	{
		chain.resources = resources;
		chain.values.reserve(values);
		std::vector<unsigned> ids;
		// The last insertion runs closest to the retained lookup.
		for (const auto &edit : edits | std::views::reverse) {
			append_values(chain, edit->program, ids);
			chain.sample_update = edit->program.sample_update;
			for (auto &lane : chain.sample_update->result)
				lane = ids[lane];
		}
		eliminate_unused(chain);
	}
};

static std::unique_ptr<SampleEdit> infer_sample_update(const std::string &header, const ShaderRegexGroup &provider,
	std::span<const SampleContext> samples, ShaderRegexScratch &scratch, const SampleEditChain &pending)
{
	auto plain = header;
	if (apply_insertions(provider, plain, scratch))
		return {};
	ShaderStats::Timer evaluation(ShaderStats::inference);
	std::unique_ptr<SampleEdit> best;
	CandidateRanking ranking;
	auto probe = [&](const SampleContext &sample, const SampleContext *previous) {
		std::unique_ptr<SampleEdit> found;
		// Neither backend retains DXBC temporary numbers. Compare the expanded
		// programs so a capture-dependent branch cannot change the operation.
		const auto count = previous ? (std::max)({3u, sample.temporary_count(), previous->temporary_count()}) : sample.temporary_count();
		for (unsigned base : {0u, count}) {
			SampleProjection projected{previous ? *previous : sample, base};
			auto source = header + projected.inputs(sample);
			if (previous) {
				auto [a, b] = *sample.blend_with_previous;
				source += projected.lookup(*previous, 0, previous->key.texture, false);
				source += projected.lookup(sample, 1, sample.key.texture, false);
				source += std::format("mul r{0}.xyzw, r{1}.xyzw, l({3})\n"
					"mad r{0}.xyzw, r{2}.xyzw, l({4}), r{0}.xyzw\n", base + 2, base, base + 1, projected_literal(a), projected_literal(b));
			} else
				source += projected.lookup(sample, 0, sample.key.texture, false);
			auto patched = source;
			if (!apply_insertions(provider, patched, scratch)) {
				if (found)
					return false;
				continue;
			}
			if (!patched.starts_with(source) || (base && !found))
				return false;
			auto edit = std::make_unique<SampleEdit>();
			auto *program = &edit->program;
			program->resources = provider.spirv_declarations;
			const ShaderRegexGroup::Projection projection{.shared = true};
			Compiler compiler{*program, provider, &projection};
			auto dest = std::format("r{}", base + (previous ? 2 : 0));
			auto &lanes = compiler.registers[dest];
			for (unsigned lane = 0; lane < 4; ++lane)
				lanes[lane] = compiler.emit(Op::SampleValue, lane);
			std::array<std::string, 2> inputs;
			std::array<Lanes, 2> originals;
			if (previous) {
				for (unsigned j = 0; j < 2; ++j) {
					inputs[j] = std::format("r{}", base + j);
					auto &source_lanes = compiler.registers[inputs[j]];
					for (unsigned lane = 0; lane < 4; ++lane)
						source_lanes[lane] = compiler.emit(Op::BlendInput, lane, j);
					originals[j] = source_lanes;
				}
			}
			if (!compiler.map_registers(View(patched).substr(source.size()), Compiler::Mapping::Update) ||
			    !compiler.writes_mapping || program->has_color() ||
			    std::ranges::contains(program->values, Op::Discard, &ShaderPatch::Value::op))
				return false;
			auto &update = program->sample_update.emplace(sample.key, compiler.registers.at(dest));
			if (previous) {
				for (unsigned j = 0; j < 2; ++j)
					if (compiler.registers.at(inputs[j]) != originals[j])
						return false;
				update.previous = previous->key;
			}
			for (auto &id : update.result) {
				id = compiler.reinterpret_lane(id, Type::Float);
				if (!id)
					return false;
			}
			eliminate_unused(*program);
			const PatchBindings bindings(program->values);
			std::erase_if(program->resources, [&](auto resource) { return !bindings.uses(resource); });
			for (auto &value : program->values) {
				if (auto direct = std::get_if<InputUV>(&sample.transform); direct && value.op == Op::Input && value.a == sample.input) {
					auto lane = std::ranges::find(*direct, value.b);
					if (lane == direct->end())
						return false;
					value = {Op::SampleUV, Type::Float, static_cast<unsigned>(lane - direct->begin())};
				}
				if (value.op == Op::Register && sample.computed_uv() && value.a == projected.uv(sample) && value.b < 2)
					value = {Op::SampleUV, Type::Float, value.b};
				if (value.op == Op::Register && std::holds_alternative<BufferSum>(sample.argument) && value.a == projected.argument && !value.b)
					value = {Op::SampleArgument, Type::Float};
				if (value.op == Op::Register || value.op == Op::Buffer || value.op == Op::Input ||
				    (value.op == Op::Sample && value.sampler != sample.key.sampler))
					return false;
			}
			const auto variant = base != 0;
			if (base) {
				if (program->values != found->program.values || update.result != found->program.sample_update->result)
					return false;
			} else
				found = std::move(edit);

			// A second rule must insert directly after the lookup without
			// consuming or rewriting any instructions from earlier rules.
			if (!previous && !pending.edits.empty() && pending.source() == sample.key) {
				std::string suffix;
				for (const auto &prior : pending.edits | std::views::reverse)
					suffix += prior->inserted[variant];
				auto combined = source + suffix;
				if (!apply_insertions(provider, combined, scratch) || combined != patched + suffix)
					return false;
			}
			found->inserted[variant] = patched.substr(source.size());
		}
		if (found && ranking.consider(previous ? CandidateScore{Evidence::Pattern} : sample_score(provider, samples, sample.key)))
			best = std::move(found);
		return true;
	};
	for (const auto &sample : samples)
		if (!std::holds_alternative<UVOffset>(sample.transform) && !probe(sample, nullptr))
			return {};
	if (!best)
		for (size_t i = 1; i < samples.size(); ++i)
			if (samples[i].blend_with_previous && samples[i].forms_pair_with(samples[i - 1]) && !probe(samples[i], &samples[i - 1]))
				return {};
	if (!ranking.accepted(provider))
		return {};
	return best;
}

static std::shared_ptr<ShaderPatch> infer_header_insertion(const std::string &header, const ShaderRegexGroup &provider,
	ShaderRegexScratch &scratch)
{
	auto patched = header;
	if (!apply_insertions(provider, patched, scratch) || !patched.starts_with(header) || patched.size() == header.size())
		return {};
	// A declaration match must leave the first instruction intact and cannot depend on end of input.
	auto probe = header + "ret\n";
	if (!apply_insertions(provider, probe, scratch) || probe != patched + "ret\n")
		return {};
	return compile_program(provider, {}, -1, View(patched).substr(header.size()));
}

static uint64_t guard_signature(View header, GuardSite::Kind kind, const GuardSite::Bound &bound,
	const GuardSite::Threshold &threshold, bool retain_bounded)
{
	const uint32_t fields[] = {uint32_t(kind), uint32_t(bound.kind), std::bit_cast<uint32_t>(bound.value),
		std::bit_cast<uint32_t>(threshold.offset), std::bit_cast<uint32_t>(threshold.reference),
		threshold.mask.has_value(), threshold.mask.value_or(0), retain_bounded};
	auto key = fnv_64_buf(fields, sizeof(fields));
	while (!header.empty()) {
		auto line = take(header);
		if (line.starts_with("dcl_constantbuffer "))
			key = fnv_64_buf(line.data(), line.find(']') + 1, key);
	}
	return key;
}

uint64_t ShaderPatchInference::observe_guard(const std::string &assembly, const ShaderRegexGroup &group)
{
	auto patched = assembly;
	ShaderRegexScratch scratch;
	if (!apply_insertions(group, patched, scratch))
		return 0;
	View source(assembly), replacement(patched), previous;
	while (!source.empty() && !replacement.empty()) {
		auto line = take(source);
		auto changed = take(replacement);
		if (line == changed) {
			previous = line;
			continue;
		}
		if (assembly_instruction(changed).opcode != ini_load)
			return 0;
		auto bound = assembly_instruction(previous), limit = assembly_instruction(line);
		auto add = assembly_instruction(take(source));
		auto compare = assembly_instruction(take(source));
		auto mask = assembly_instruction(take(source));
		auto scalar = [](View operand) {
			return binding(operand, 'r', 4096) && swizzle(operand).size() == 1 && valid_mask(swizzle(operand));
		};
		const auto &args = limit.operands;
		if ((limit.opcode != "min" && limit.opcode != "max") || args.size() != 3 || !std::ranges::all_of(args, scalar) ||
		    (bound.opcode != "min" && bound.opcode != "max") || bound.operands.size() != 3 || !scalar(bound.operands[1]) ||
		    add.opcode != "add" || add.operands.size() != 3 || !scalar(add.operands[0]) || add.operands[1] != args[0] ||
		    compare.opcode != "ge" || compare.operands.size() != 3 || !scalar(compare.operands[0]) || compare.operands[1] != add.operands[0] ||
		    mask.opcode != "and" || mask.operands.size() != 3 || mask.operands[1] != compare.operands[0])
			return 0;
		auto value = literal<float>(bound.operands[2]), offset = literal<float>(add.operands[2]), reference = literal<float>(compare.operands[2]);
		if (!value || !offset || !reference)
			return 0;
		std::optional<uint32_t> bits;
		auto operand = mask.operands[2];
		if (operand.starts_with("l(0x") && operand.ends_with(')')) {
			const auto end = operand.data() + operand.size() - 1;
			auto parsed = std::from_chars(operand.data() + 4, end, bits.emplace(), 16);
			if (parsed.ec != std::errc() || parsed.ptr != end)
				return 0;
		} else if (!scalar(operand))
			return 0;
		if (args[1] == args[2] || (args[0] != args[1] && args[0] != args[2]) ||
		    (bound.operands[0] != args[1] && bound.operands[0] != args[2]))
			return UINT64_MAX;
		return guard_signature(assembly, limit.opcode == "min" ? GuardSite::Minimum : GuardSite::Maximum,
			{bound.opcode == "min" ? GuardSite::Minimum : GuardSite::Maximum, *value, bound.operands[0] == args[2]},
			{*offset, *reference, 0, bits}, args[0] == bound.operands[0]);
	}
	return 0;
}

static std::string buffer_operand(ConstantBufferComponent input)
{
	return std::format("cb{}[{}].{}", input.row.slot, input.row.index, channels[input.lane]);
}

static std::vector<ShaderPatch> infer_buffer_limits(const std::string &header, const ShaderRegexGroup &provider,
	std::span<const GuardSite> sites, ShaderRegexScratch &scratch)
{
	std::vector<const GuardSite *> limits;
	for (const auto &site : sites)
		if (site.inputs)
			limits.push_back(&site);
	if (limits.empty() || limits.size() > 2048)
		return {};

	std::vector<ShaderPatch> programs;
	// Vary the destination register and lane to reject accidental references to a projected temporary.
	for (unsigned pass : {0u, 1u}) {
		auto patched = header;
		std::vector<std::string> lines;
		lines.reserve(limits.size());
		for (const auto *site : limits) {
			auto left = site->inputs->front().component;
			auto right = site->inputs->back().component;
			// FXC orders rows within one constant buffer even when the target compiler preserves source order.
			if (left.row.slot == right.row.slot && left.row.index > right.row.index)
				std::swap(left, right);
			auto line = std::format("{} r{}.{}, {}, {}", site->kind == GuardSite::Minimum ? "min" : "max",
				lines.size() + pass * limits.size(), pass ? 'w' : 'x', buffer_operand(left), buffer_operand(right));
			patched += line + "\n";
			lines.push_back(std::move(line));
		}
		patched += "ret\n";
		if (!apply_insertions(provider, patched, scratch) || !patched.starts_with(header))
			return {};
		auto body = View(patched).substr(header.size());
		size_t count = 0;
		for (size_t i = 0; i < limits.size(); ++i) {
			if (take(body) != lines[i])
				return {};
			auto dest = assembly_instruction(lines[i]).operands.front();
			auto next = i + 1 == lines.size() ? View("ret") : View(lines[i + 1]);
			if (body.starts_with(next))
				continue;
			ShaderPatch program;
			program.resources = provider.spirv_declarations;
			const ShaderRegexGroup::Projection projection{.shared = true};
			Compiler compiler{program, provider, &projection};
			while (!body.empty() && !body.starts_with(next)) {
				auto inst = assembly_instruction(take(body));
				if (inst.opcode == "mov" && inst.operands.size() == 2 && inst.operands[0] == dest) {
					if (!compiler.predicate || !program.guards.empty())
						return {};
					auto value = compiler.reinterpret_lane(compiler.read(inst.operands[1], unsigned(channels.find(dest.back()))), Type::Float);
					if (!value)
						return {};
					program.guards.emplace_back(*limits[i], compiler.predicate, ShaderPatch::Guard::Assignment{value, *limits[i]->inputs});
				} else if ((!program.guards.empty() && inst.opcode != "endif") ||
				           !compiler.instruction(std::move(inst), false, Compiler::Mapping::Update) || compiler.writes_mapping)
					return {};
			}
			if (compiler.failed || !compiler.stack.empty() || program.guards.empty())
				return {};
			for (const auto &value : program.values) {
				if (value.op == Op::Input || value.op == Op::Register || value.op == Op::Output)
					return {};
				if (value.op == Op::Buffer && !std::ranges::any_of(*limits[i]->inputs, [&](const auto &input) {
						return input.component.row == ConstantBufferRow{value.a, value.b};
					}))
					return {};
			}
			if (!pass)
				programs.push_back(std::move(program));
			else if (count >= programs.size() || programs[count].values != program.values || programs[count].guards != program.guards)
				return {};
			++count;
		}
		if (body != "ret\n" || count != programs.size())
			return {};
	}
	return programs;
}

static bool guard_condition(View &body, Compiler &compiler)
{
	auto load = assembly_instruction(take(body));
	auto branch = assembly_instruction(take(body));
	if (compiler.group.guard_input && guard_component(load, branch) != compiler.group.guard_input)
		return false;
	return load.opcode == ini_load && load.operands.size() == 3 && load.operands[0].starts_with('$') &&
		(branch.opcode == "if_z" || branch.opcode == "if_nz") && branch.operands.size() == 1 &&
		branch.operands[0].starts_with('$') && compiler.instruction(std::move(load), false) &&
		compiler.instruction(std::move(branch), false);
}

static std::vector<ShaderPatch> infer_dither(const std::string &header, const ShaderRegexGroup &provider,
	std::span<const GuardSite> sites, ShaderRegexScratch &scratch)
{
	const GuardSite *selected = nullptr;
	for (const auto &site : sites) {
		if (!site.dither)
			continue;
		if (selected)
			return {};
		selected = &site;
	}
	auto start = header.find("dcl_constantbuffer ");
	if (!selected || start == View::npos)
		return {};
	const auto &dither = *selected->dither;
	std::string prefix = header.substr(0, start) + "dcl_immediateConstantBuffer { ";
	for (size_t i = 0; i < dither.table.size(); ++i) {
		if (i)
			prefix += ",\n  ";
		prefix += "{ " + projected_literal(dither.table[i]) + ", 0, 0, 0}";
	}
	prefix += " }\n" + header.substr(start);

	std::vector<ShaderPatch> programs;
	for (unsigned base : {0u, 8u}) {
		auto dest = std::format("r{}.{}", base, base ? 'w' : 'x');
		auto index = std::format("r{}.x", base + 1);
		auto ops = std::format("mul {0}, {1}, {2}\nlt {0}, {0}, l({3})\nif_nz {0}\n"
			"  ftou r{4}.xy, v{5}.xy\n  bfi {6}, l({7}), l({7}), r{4}.x, l(0)\n"
			"  bfi {6}, l({7}), l(0), r{4}.y, {6}\n  mad {0}, {1}, {2}, -icb[{6} + 0].x\n"
			"  lt {0}, {0}, l(0.000000)\n", dest, buffer_operand(dither.left),
			dither.right ? buffer_operand(*dither.right) : std::format("r{}.x", base + 4),
			projected_literal(dither.threshold), base + 2, base + 3, index, dither.bits);
		auto discard = "discard_nz " + dest;
		auto suffix = std::format("endif\nlt {0}, r{1}.x, r{2}.x\nif_nz {0}\n"
			"  sample_indexable(texture2d)(float,float,float,float) r{1}.x, r{2}.xy, t{1}.xyzw, s{1}\n"
			"  sample_indexable(texture2d)(float,float,float,float) r{2}.x, r{1}.xy, t{2}.xyzw, s{2}\n",
			dest, base + 1, base + 2);
		if (base)
			suffix += "ret\n";
		auto patched = prefix + ops + "  " + discard + "\n" + suffix;
		if (!apply_insertions(provider, patched, scratch) || !patched.starts_with(prefix))
			return {};
		auto split = patched.find(ops, prefix.size());
		if (split == View::npos || split == prefix.size())
			return {};
		auto mask = compile_program(provider, {}, -1, View(patched).substr(prefix.size(), split - prefix.size()));
		if (!mask || !std::ranges::contains(mask->resources, SpirvDeclarationKind::INI_PARAMS, &SpirvDeclaration::kind))
			return {};
		std::erase_if(mask->resources, [&](auto resource) {
			if (resource.kind != SpirvDeclarationKind::SAMPLER)
				return false;
			if (header.contains(std::format("dcl_sampler s{}, ", resource.reg)))
				return true;
			mask->inherited_samplers &= ~(1u << resource.reg);
			return false;
		});
		auto body = View(patched).substr(split + ops.size());
		ShaderPatch guard;
		guard.resources = provider.spirv_declarations;
		const ShaderRegexGroup::Projection projection{.shared = true};
		Compiler compiler{guard, provider, &projection};
		if (!guard_condition(body, compiler) || take(body) != discard || take(body) != "endif" || body != suffix)
			return {};
		guard.guards.emplace_back(*selected, compiler.predicate);
		if (!base) {
			programs.reserve(2);
			programs.push_back(std::move(*mask));
			programs.push_back(std::move(guard));
		} else if (programs.front().values != mask->values || programs.back().values != guard.values ||
		           programs.back().guards != guard.guards)
			return {};
	}
	return programs;
}

static std::unique_ptr<ShaderPatch> infer_discard_offset(const std::string &header, const ShaderRegexGroup &provider,
	std::span<const GuardSite> sites, ShaderRegexScratch &scratch)
{
	const GuardSite::DiscardOffset *offset = nullptr;
	for (const auto &site : sites) {
		if (!site.discard_offset)
			continue;
		if (offset)
			return {};
		offset = &*site.discard_offset;
	}
	if (!offset)
		return {};

	std::unique_ptr<ShaderPatch> found;
	for (unsigned base : {0u, 8u}) {
		auto lane = base ? 'w' : 'x';
		auto before = std::format("and r{0}.{1}, r{2}.{1}, r{3}.{1}\ndiscard_nz r{0}.{1}\n"
			"mad r{0}.{1}, r{4}.{1}, r{5}.{1}, l(", base, lane, base + 1, base + 2, base + 3, base + 4);
		auto after = std::format(")\nlt r{0}.{1}, r{0}.{1}, l({2})\ndiscard_nz r{0}.{1}\n"
			"and r{0}.{1}, r{3}.{1}, r{4}.{1}\n", base, lane, projected_literal(offset->reference), base + 5, base + 6);
		auto original = before + projected_literal(offset->offset) + after;
		auto patched = header + original + "ret\n";
		if (!apply_insertions(provider, patched, scratch) || !patched.starts_with(header))
			return {};
		auto body = View(patched).substr(header.size());
		while (body.starts_with('\n'))
			body.remove_prefix(1);
		auto program = std::make_unique<ShaderPatch>();
		program->resources = provider.spirv_declarations;
		const ShaderRegexGroup::Projection projection{.shared = true};
		Compiler compiler{*program, provider, &projection};
		if (!guard_condition(body, compiler) || !body.starts_with(original))
			return {};
		body.remove_prefix(original.size());
		if (take(body) != "else" || !body.starts_with(before))
			return {};
		body.remove_prefix(before.size());
		auto end = body.find(')');
		if (end == View::npos || !body.substr(end).starts_with(after))
			return {};
		auto alternate = number<float>(body.substr(0, end));
		body.remove_prefix(end + after.size());
		if (!alternate || !std::isfinite(*alternate) || take(body) != "endif")
			return {};
		while (body.starts_with('\n'))
			body.remove_prefix(1);
		if (body != "ret\n")
			return {};
		program->guards.emplace_back(*offset, compiler.predicate, ShaderPatch::Guard::Literal{compiler.constant(*alternate)});
		if (!base)
			found = std::move(program);
		else if (found->values != program->values || found->guards != program->guards)
			return {};
	}
	return found;
}

static bool additional_discard(View body, Compiler &compiler, ShaderPatch &program)
{
	if (!compiler.control("endif", {}))
		return false;
	while (!body.empty()) {
		auto instruction = assembly_instruction(take(body));
		auto op = instruction.opcode;
		if (op != "endif" && op != "if_nz" && op != "if_z" && op != "discard_nz" && op != "discard_z" &&
		    op != ini_load && op != "resinfo_indexable(texture2d)(float,float,float,float)" && op != "add")
			return false;
		if (!compiler.instruction(std::move(instruction), false) || compiler.failed || program.has_color())
			return false;
		if (op.starts_with("discard_")) {
			auto &extra = program.guards.back().additional_discard;
			if (extra || program.values.empty() || program.values.back().op != Op::Discard)
				return false;
			extra = program.values.back().a;
			program.values.pop_back();
		}
	}
	return compiler.stack.empty() && program.guards.back().additional_discard;
}

static std::unique_ptr<ShaderPatch> infer_guard(const std::string &header, const ShaderRegexGroup &provider,
	std::span<const GuardSite> sites, ShaderRegexScratch &scratch)
{
	std::unique_ptr<ShaderPatch> found;
	const auto &pattern = provider.patterns.begin()->second;
	if (pattern.mentions_discard_offset)
		return infer_discard_offset(header, provider, sites, scratch);
	const bool prior = provider.needs_guard_source();
	const bool discard = !prior && !pattern.replace.contains(R"(else\n)");
	const bool combined = !discard && pattern.mentions_discard;
	const bool standalone = discard && pattern.matches(header + "discard_nz r0.x\n", scratch);
	for (const auto &site : sites) {
		const auto *test = discard && !standalone && site.discard_test ? &*site.discard_test : nullptr;
		if (discard != (site.kind == GuardSite::Discard) ||
		    (discard && (standalone || test ? !site.single_discard : !site.predicate)))
			continue;
		if (combined && !site.clip)
			continue;
		bool prior_right = false;
		if (prior) {
			if (!site.bound || !site.threshold)
				continue;
			const bool bounded = provider.guard_source == guard_signature(header, site.kind, *site.bound, *site.threshold, true);
			if (!bounded && provider.guard_source != guard_signature(header, site.kind, *site.bound, *site.threshold, false))
				continue;
			prior_right = bounded == site.bound->right;
		}
		bool matched = false;
		// Keep both register assignments within one digit for legacy selectors.
		for (unsigned base : {0u, test ? 4u : 8u}) {
			auto lane = base ? 'w' : 'x';
			auto dest = std::format("r{}.{}", base, lane);
			auto left = std::format("r{}.{}", base + 1, lane);
			auto right = std::format("r{}.{}", base + 2, lane);
			if (prior)
				dest = prior_right ? right : left;
			auto original = site.kind == GuardSite::Discard ? "discard_nz " + dest :
				std::format("{} {}, {}, {}", site.kind == GuardSite::Minimum ? "min" : "max", dest, left, right);
			std::string prefix, middle, tail, suffix;
			if (test) {
				using Test = GuardSite::DiscardTest;
				if (auto diff = std::get_if<Test::Difference>(&test->source)) {
					const auto &cb = diff->indexed;
					prefix = std::format("add {}, -{}, cb{}[{} + {}].{}\n", left, right, cb.row.slot,
						dest, cb.row.index, channels[cb.lane]);
				} else if (auto limit = std::get_if<Test::Maximum>(&test->source)) {
					prefix = std::format("ge {}, {}, l({})\nmax {}, {}, {}\n", right, buffer_operand(limit->input),
						projected_literal(limit->reference), left, buffer_operand(limit->left), buffer_operand(limit->right));
				} else
					prefix = std::format("dp2 {}, r{}.xyxx, r{}.xyxx\n", left, base + 2, base + 3);
				prefix += std::format("lt {}, {}, l({})\n", dest, left, projected_literal(test->threshold));
				if (std::holds_alternative<Test::Maximum>(test->source))
					prefix += std::format("and {}, {}, {}\n", dest, dest, right);
			} else if (discard && !standalone) {
				const auto &predicate = *site.predicate;
				prefix = std::format("ge {}, {}, l({})\n", dest, buffer_operand(predicate.input), projected_literal(predicate.reference));
				if (std::holds_alternative<GuardSite::Predicate::NextDiscard>(predicate.next))
					suffix = "discard_nz " + left + "\n";
				else if (auto amount = std::get_if<float>(&predicate.next))
					suffix = std::format("add {}, {}, l({})\n", left, right, projected_literal(*amount));
				else if (auto mask = std::get_if<GuardSite::Predicate::Mask>(&predicate.next))
					suffix = std::format("and {}, {}, l({})\n", left, buffer_operand(mask->input), mask->bits);
			} else if (site.threshold) {
				(combined ? middle : suffix) = std::format("add r{0}.{1}, {2}, l({3})\nge r{4}.{1}, r{0}.{1}, l({5})\n"
					"and r{6}.{1}, r{4}.{1}, {7}\n", base + 3, lane, dest, projected_literal(site.threshold->offset),
					base + 4, projected_literal(site.threshold->reference), base + 5,
					site.threshold->mask ? std::format("l(0x{:08x})", *site.threshold->mask) : std::format("r{}.{}", base + 6, lane));
			}
			if (combined) {
				const auto &range = *site.clip;
				tail = std::format("{0} r{1}.{2}, r{3}.{2}, l({4})\n{5} r{6}.{2}, r{1}.{2}, r{7}.{2}\n"
					"add r{8}.{2}, r{6}.{2}, l({9})\nlt r{10}.{2}, r{8}.{2}, l({11})\ndiscard_nz r{10}.{2}\n",
					range.inner == GuardSite::Minimum ? "min" : "max", base + 7, lane, base + 8, projected_literal(range.bound),
					range.outer == GuardSite::Minimum ? "min" : "max", base + 9, base + 10, base + 11,
					projected_literal(range.offset), base + 12, projected_literal(range.reference));
			}
			if (test ? test->terminal : base != 0)
				suffix += "ret\n";
			auto patched = header + prefix + original + "\n" + middle + tail + suffix;
			if (!apply_insertions(provider, patched, scratch)) {
				if (matched)
					return {};
				continue;
			}
			if (!patched.starts_with(header) || (base ? !matched : bool(found)))
				return {};
			matched = true;
			auto body = View(patched).substr(header.size());
			auto program = std::make_unique<ShaderPatch>();
			program->resources = provider.spirv_declarations;
			const ShaderRegexGroup::Projection projection{.shared = true};
			Compiler compiler{*program, provider, &projection};
			if (test) {
				if (!body.starts_with(prefix))
					return {};
				body.remove_prefix(prefix.size());
				prefix.clear();
			}
			if (!guard_condition(body, compiler))
				return {};
			bool use_right = prior_right;
			if (!discard && !prior) {
				auto move = assembly_instruction(take(body));
				if (move.opcode != "mov" || move.operands.size() != 2 || move.operands[0] != dest ||
				    (move.operands[1] != left && move.operands[1] != right))
					return {};
				use_right = move.operands[1] == right;
			}
			if (!discard && (!prior || combined)) {
				if (!body.starts_with(middle))
					return {};
				body.remove_prefix(middle.size());
				if (take(body) != "else")
					return {};
			}
			if (!body.starts_with(prefix))
				return {};
			body.remove_prefix(prefix.size());
			if (take(body) != original || !body.starts_with(middle + tail))
				return {};
			body.remove_prefix(middle.size() + tail.size());
			if (take(body) != "endif" || !body.ends_with(suffix))
				return {};
			body.remove_suffix(suffix.size());
			auto condition = prior && !combined ? compiler.emit(Op::Not, compiler.predicate, 0, 0, Type::Bool) : compiler.predicate;
			program->guards.emplace_back(site, condition, use_right);
			if (!body.empty() && (!test || !additional_discard(body, compiler, *program)))
				return {};
			if (combined) {
				auto alternate = compiler.emit(Op::Not, compiler.predicate, 0, 0, Type::Bool);
				program->guards.emplace_back(sites[site.clip->discard], alternate);
			}
			if (!base)
				found = std::move(program);
			else if (found->values != program->values || found->guards != program->guards)
				return {};
		}
	}
	return found;
}

size_t ShaderPatch::Guard::locate(const std::string &text, size_t entry, size_t end) const
{
	auto anchor = "\n" + instruction + "\n";
	auto pos = text.find(anchor, entry);
	if (pos >= end || text.find(anchor, pos + 1) < end)
		return std::string::npos;
	return pos + 1;
}

static bool bind_transform_uv(ShaderPatch &program, std::span<const SampleContext> samples, View header)
{
	// A DX11 interpolant can occupy the register reserved for position in the native signature.
	// Remap it only when a texture lookup proves the role of both components.
	constexpr View declaration = "dcl_input_ps_siv linear noperspective ";
	auto offset = header.find(declaration);
	if (offset == View::npos)
		return true;
	auto operand = header.substr(offset + declaration.size());
	auto position = binding(operand, 'v', 32);
	auto dot = operand.find('.');
	if (!position || dot == View::npos || !operand.substr(dot).starts_with(".xyzw, position"))
		return true;
	bool used = false;
	unsigned samplers = 0;
	for (const auto &value : program.values) {
		if (value.op == Op::Input && value.a == *position) {
			if (value.b >= 2)
				return false;
			used = true;
		}
		if (value.op != Op::Sample || value.image != SpirvDeclarationKind::TEXTURE2D)
			continue;
		const auto &x = program.values[value.b - 1], &y = program.values[value.c - 1];
		if (x.op == Op::Input && y.op == Op::Input && x.a == *position && y.a == *position && x.b == 0 && y.b == 1)
			samplers |= 1u << value.sampler;
	}
	if (!used)
		return true;
	std::optional<unsigned> input;
	unsigned matched = 0;
	for (const auto &sample : samples) {
		if (sample.key.sampler >= 16 || !(samplers & (1u << sample.key.sampler)))
			continue;
		auto lanes = std::get_if<InputUV>(&sample.transform);
		if (!lanes || *lanes != InputUV{0, 1} || (input && *input != sample.input))
			return false;
		input = sample.input;
		matched |= 1u << sample.key.sampler;
	}
	if (!input || matched != samplers)
		return false;
	for (auto &value : program.values)
		if (value.op == Op::Input && value.a == *position)
			value.a = *input;
	return true;
}

static std::string normal_transform_mapping(View dest, View normal, View buffer, unsigned first)
{
	return std::format("mul {0}.xy, {1}.yyyy, {2}{3}].xyxx\n"
		"mad {0}.xy, {2}{4}].xyxx, {1}.xxxx, {0}.xyxx\n"
		"mad {0}.xy, {2}{5}].xyxx, {1}.zzzz, {0}.xyxx\n",
		dest, normal, buffer, first + 1, first, first + 2);
}

std::optional<ConstantBufferRow> InferViewBasis(const std::string &header, const CameraPosition &camera, unsigned target,
	std::span<const ShaderRegexGroup *const> providers, ShaderRegexScratch &scratch)
{
	const auto [slot, row] = camera.row;
	if (row >= camera.rows || camera.rows - row < 3)
		return {};
	auto dynamic_header = header;
	auto decl = dynamic_header.find(std::format("dcl_constantbuffer CB{}[", slot));
	if (decl == View::npos)
		return {};
	auto mode = dynamic_header.find("], ", decl);
	if (mode == View::npos)
		return {};
	mode += 3;
	dynamic_header.replace(mode, dynamic_header.find('\n', mode) - mode, "dynamicIndexed");

	std::optional<ConstantBufferRow> found;
	for (auto *provider : providers) {
		if (provider->inference != ShaderRegexGroup::InitializeNormal)
			continue;
		for (unsigned base : {0u, 8u}) {
			// A packed native XYZ input has no corresponding DXBC W registers.
			// Vary their numbers so the provider cannot depend on the invented slots.
			auto inputs = std::get_if<CameraPosition::Split>(&camera.inputs);
			auto [x, y, z] = inputs ? *inputs : std::array{base + 1, base + 2, base + 3};
			if (x == y || x == z || y == z)
				return {};
			auto position = std::format("mov r{0}.x, v{1}.w\nmov r{0}.y, v{2}.w\nmov r{0}.z, v{3}.w\n"
				"add r{4}.xyz, -r{0}.xyzx, cb{5}[{6}].xyzx\n", base, x, y, z, base + 1, slot, row);
			auto normal = std::format("r{}", base + 2);
			auto end = std::format("mad o{0}.xyz, {1}.xyzx, l(0.500000, 0.500000, 0.500000, 0.000000), "
				"l(0.500000, 0.500000, 0.500000, 0.000000)\nret\n", target, normal);
			auto patched = header + position + end;
			if (!apply_insertions(*provider, patched, scratch)) {
				if (base)
					return {};
				break;
			}
			auto body = View(patched);
			if (body.starts_with(header))
				body.remove_prefix(header.size());
			else if (body.starts_with(dynamic_header))
				body.remove_prefix(dynamic_header.size());
			else
				return {};
			if (!body.starts_with(position))
				return {};
			body.remove_prefix(position.size());
			auto init = assembly_instruction(take(body));
			if (init.opcode != "mov" || init.operands.size() != 2 || integer_literal(init.operands[1]) != 0)
				return {};
			auto index = init.operands[0];
			if (!index.starts_with('$') || !provider->temp_regs.contains(std::string(reg(index).substr(1))) || swizzle(index) != "x" ||
			    take(body) != std::format("iadd {0}, {0}, l({1})", index, row))
				return {};
			auto transform = body;
			auto mul = assembly_instruction(take(body));
			if (mul.operands.size() != 3)
				return {};
			auto dest = reg(mul.operands[0]);
			auto prefix = std::format("cb{}[{} + ", slot, index);
			auto buffer = mul.operands[2];
			constexpr View suffix = "].xyxx";
			if (!dest.starts_with('$') || dest == reg(index) || !provider->temp_regs.contains(std::string(dest.substr(1))) ||
			    !buffer.starts_with(prefix) || !buffer.ends_with(suffix))
				return {};
			auto middle = number<unsigned>(buffer.substr(prefix.size(), buffer.size() - prefix.size() - suffix.size()));
			if (!middle || !*middle || *middle >= camera.rows - row - 1 ||
			    transform != normal_transform_mapping(dest, normal, prefix, *middle - 1) + end)
				return {};
			ConstantBufferRow first{slot, row + *middle - 1};
			if ((!base && found) || (base && found != first))
				return {};
			found = first;
		}
	}
	return found;
}

static std::vector<unsigned> append_output_moves(const std::string &header, unsigned normal, std::string &patched)
{
	std::vector<unsigned> targets;
	for (auto line : header | std::views::split('\n')) {
		View declaration(line);
		constexpr View prefix = "dcl_output ";
		if (!declaration.starts_with(prefix))
			continue;
		auto output = declaration.substr(prefix.size());
		auto slot = binding(output, 'o', 8);
		if (!slot || swizzle(output) != "xyzw")
			return {};
		targets.push_back(*slot);
		patched += std::format("mov o{}.xyz, r{}.xyzx\n", *slot, normal + 3 + *slot);
	}
	return targets;
}

static std::shared_ptr<ShaderPatch> infer_output_captures(const std::string &header, const std::string &source,
	const ShaderRegexGroup &provider, const ShaderRegexGroup::Projection &projection, ShaderRegexScratch &scratch)
{
	auto patched = source;
	auto targets = append_output_moves(header, *projection.normal, patched);
	patched += "ret\n";
	if (targets.empty() || !apply_insertions(provider, patched, scratch) ||
	    !patched.starts_with(source) || !patched.ends_with("ret\n"))
		return {};
	auto body = View(patched).substr(source.size(), patched.size() - source.size() - 4);
	std::string captures;
	unsigned redirected = 0;
	for (auto target : targets) {
		auto move = assembly_instruction(take(body));
		if (move.opcode != "mov" || move.operands.size() != 2 ||
		    move.operands[1] != std::format("r{}.xyzx", *projection.normal + 3 + target))
			return {};
		const auto dest = move.operands[0];
		if (dest == std::format("o{}.xyz", target))
			continue;
		if (!dest.starts_with('$') || swizzle(dest) != "xyz")
			return {};
		captures += std::format("mov {}, o{}.xyzx\n", dest, target);
		redirected |= 1u << target;
	}
	if (!redirected)
		return {};
	captures += body;
	auto program = compile_program(provider, {}, -1, captures, {}, &projection);
	if (!program)
		return {};
	for (const auto &[slot, color] : program->colors) {
		if (!color.writes || !(redirected & (1u << slot)))
			return {};
		redirected &= ~(1u << slot);
	}
	return redirected ? nullptr : program;
}

static std::string normalization_mapping(const VectorNormalization &unit, unsigned normal)
{
	auto input = normal + 1, length = normal + 2;
	auto mapping = std::format("dp3 r{0}.x, r{1}.xyzx, r{1}.xyzx\n", length, input);
	if (unit.minimum)
		mapping += std::format("max r{0}.y, r{0}.x, l({1})\n", length, *unit.minimum);
	mapping += std::format("rsq r{0}.y, r{0}.{1}\n", length, unit.minimum ? 'y' : 'x');
	if (unit.has_length)
		mapping += std::format("mul r{0}.x, r{0}.x, r{0}.y\n", length);
	return mapping + std::format("mul r{}.xyz, r{}.xyzx, r{}.yyyy\n", normal, input, length);
}

using NormalOperand = std::variant<ConstantBufferRow, VectorNormalization>;

static std::string normal_mapping(const NormalOperand &operand, unsigned normal)
{
	if (auto unit = std::get_if<VectorNormalization>(&operand))
		return normalization_mapping(*unit, normal);
	auto first = std::get<ConstantBufferRow>(operand);
	return normal_transform_mapping(std::format("r{}", normal + 1), std::format("r{}", normal),
		std::format("cb{}[", first.slot), first.index);
}

static std::shared_ptr<ShaderPatch> compile_normal_transform(const std::string &header, const ShaderRegexGroup &provider,
	const NormalOperand &operand, std::span<const SampleContext> samples, ShaderRegexScratch &scratch)
{
	const auto *first = std::get_if<ConstantBufferRow>(&operand);
	const auto *normalization = std::get_if<VectorNormalization>(&operand);
	std::shared_ptr<ShaderPatch> found;
	for (unsigned normal : {0u, 8u}) {
		auto mapping = normal_mapping(operand, normal);
		auto source = header + mapping;
		const ShaderRegexGroup::Projection projection{.shared = true, .normal = normal};
		std::shared_ptr<ShaderPatch> program;
		if (normalization && !normalization->has_length) {
			program = infer_output_captures(header, source, provider, projection, scratch);
		} else {
			auto patched = source + "ret\n";
			if (!apply_insertions(provider, patched, scratch) || !patched.starts_with(source) || !patched.ends_with("ret\n"))
				return {};
			auto body = View(patched).substr(source.size(), patched.size() - source.size() - 4);
			program = compile_program(provider, {}, -1, body, normalization ? View{} : View(mapping), &projection);
		}
		if (!program || !program->has_color() || !program->stores.empty() ||
		    !std::ranges::contains(program->values, Op::Normal, &ShaderPatch::Value::op))
			return {};
		std::optional<ConstantBufferRow> basis;
		unsigned last = 0;
		for (const auto &value : program->values) {
			if (value.op == Op::Register || (value.op == Op::Normal && value.a >= 3))
				return {};
			if (value.op != Op::Buffer)
				continue;
			if (basis && basis->slot != value.a)
				return {};
			if (!basis || value.b < basis->index)
				basis = ConstantBufferRow{value.a, value.b};
			last = (std::max)(last, value.b);
		}
		if (normalization) {
			if (!basis || last - basis->index >= 3)
				return {};
			program->normalized_basis = basis;
		} else if (basis && (basis->slot != first->slot || basis->index < first->index || last - first->index >= 3))
			return {};
		if (!bind_transform_uv(*program, samples, header))
			return {};
		if (found && (found->values != program->values || found->colors != program->colors))
			return {};
		found = std::move(program);
	}
	return found;
}

template<class Shape>
static std::shared_ptr<ShaderPatch> infer_normal_transform(const std::string &header, const ShaderRegexGroup &provider,
	std::span<const Shape> shapes, std::span<const SampleContext> samples, ShaderRegexScratch &scratch)
{
	ShaderStats::Timer evaluation(ShaderStats::inference);
	CandidateRanking ranking;
	size_t best = 0;
	std::optional<unsigned> plain_matches[2];
	for (size_t i = 0; i < shapes.size(); ++i) {
		NormalOperand operand = shapes[i];
		auto unit = std::get_if<VectorNormalization>(&operand);
		if (shapes.size() > 1) {
			std::optional<unsigned> distinct;
			auto &matches = unit && !unit->minimum ? plain_matches[unit->has_length] : distinct;
			if (!matches) {
				matches = 0;
				for (unsigned normal : {0u, 8u}) {
					auto text = header + normal_mapping(operand, normal);
					if (unit && !unit->has_length && append_output_moves(header, normal, text).empty())
						break;
					text += "ret\n";
					*matches += provider.patterns.begin()->second.matches(text, scratch);
				}
			}
			if (!*matches)
				continue;
			if (*matches != 2) {
				ShaderStats::invalid_matches.add();
				return {};
			}
		}
		const bool linked = !unit || unit->has_length || unit->packed;
		if (ranking.consider({linked ? Evidence::DataFlow : Evidence::Pattern, unit && unit->minimum}))
			best = i;
	}
	if (ranking.count != 1 && !ranking.accepted(provider))
		return {};
	auto program = compile_normal_transform(header, provider, shapes[best], samples, scratch);
	if (!program) {
		ShaderStats::invalid_matches.add();
		return {};
	}
	if (ranking.count == 1)
		ShaderStats::unique_matches.add();
	program->normal_source = best;
	return program;
}

void ShaderPatchInference::compose(const std::string &original, std::span<const SampleContext> samples, std::span<const SampleContext> sequence,
	std::span<const MaterialAlias> aliases, std::span<const GuardSite> guards,
	std::span<const ConstantBufferRow> transforms, std::span<const VectorNormalization> normalizations,
	std::span<const ShaderRegexGroup *const> providers,
	std::vector<const ShaderRegexGroup *> &applied, ShaderRegexScratch &scratch,
	const std::function<bool(std::span<const ShaderPatch>)> &emit)
{
	project(original, samples, aliases);
	auto submit = [&](std::span<const ShaderPatch> programs) {
		if (!emit(programs)) {
			ShaderStats::emission_failures.add();
			return false;
		}
		for (const auto &program : programs) {
			if (!program.sample_overrides.empty()) {
				commit(original, program.sample_overrides);
				continue;
			}
			for (const auto &resource : program.resources)
				if (resource.kind == SpirvDeclarationKind::TEXTURE2D)
					commit_texture(original, resource.reg);
		}
		return true;
	};
	auto apply = [&](const ShaderPatch &program) { return submit({&program, 1}); };
	enum class State { Pending, Rejected, Applied };
	std::vector<State> states(providers.size(), State::Pending);
	std::set<SampleKey> updated;
	SampleEditChain pending;
	auto flush = [&] {
		if (pending.edits.empty())
			return;
		auto batch = std::exchange(pending, {});
		if (batch.edits.size() > 1) {
			ShaderPatch chain;
			batch.merge(chain);
			if (apply(chain)) {
				for (const auto &edit : batch.edits)
					states[edit->provider] = State::Applied;
				updated.insert(batch.source());
				return;
			}
		}
		for (const auto &edit : batch.edits) {
			if (apply(edit->program)) {
				states[edit->provider] = State::Applied;
				updated.insert(batch.source());
				return;
			}
		}
	};
	bool retry;
	do {
		bool waiting = false;
		retry = false;
		for (size_t i = 0; i < providers.size(); ++i) {
			if (states[i] != State::Pending)
				continue;
			const auto *provider = providers[i];
			if (provider->inference != ShaderRegexGroup::UpdateSample)
				flush();
			states[i] = State::Rejected;
			if (provider->inference == ShaderRegexGroup::InitializeNormal || std::ranges::contains(applied, provider))
				continue;
			const auto &header = declarations.empty() ? original : declarations;
			if (provider->inference == ShaderRegexGroup::TransformNormal || provider->inference == ShaderRegexGroup::NormalizeVector) {
				auto program = provider->inference == ShaderRegexGroup::NormalizeVector ?
					infer_normal_transform(header, *provider, normalizations, samples, scratch) :
					infer_normal_transform(header, *provider, transforms, samples, scratch);
				if (program && apply(*program))
					states[i] = State::Applied;
				continue;
			}
			if (provider->inference == ShaderRegexGroup::GuardInstruction) {
				const auto &pattern = provider->patterns.begin()->second;
				if (pattern.mentions_dither || pattern.guards_buffer_limits()) {
					auto infer = pattern.mentions_dither ? infer_dither : infer_buffer_limits;
					auto programs = infer(header, *provider, guards, scratch);
					if (!programs.empty() && submit(programs))
						states[i] = State::Applied;
					continue;
				}
				auto program = infer_guard(header, *provider, guards, scratch);
				if (program && apply(*program))
					states[i] = State::Applied;
				continue;
			}
			if (provider->inference == ShaderRegexGroup::SelectSamples) {
				auto programs = infer_sample_sequence(header, *provider, sequence, scratch);
				if (programs.empty() || std::ranges::any_of(programs, [&](const ShaderPatch &program) {
						if (!program.sample_update)
							return false;
						auto key = program.sample_update->source;
						return active.contains(key) || updated.contains(key);
					}) || !submit(programs))
					continue;
				for (const auto &program : programs)
					if (program.sample_update)
						updated.insert(program.sample_update->source);
				states[i] = State::Applied;
				continue;
			}
			if (provider->inference == ShaderRegexGroup::InsertAfterDeclarations) {
				auto program = infer_header_insertion(header, *provider, scratch);
				if (program && apply(*program))
					states[i] = State::Applied;
				continue;
			}
			if (provider->inference == ShaderRegexGroup::UpdateSample) {
				auto edit = infer_sample_update(header, *provider, samples, scratch, pending);
				if (!edit)
					continue;
				const auto &update = *edit->program.sample_update;
				if (!pending.edits.empty() && (update.previous || pending.source() != update.source))
					flush();
				auto occupied = [&](SampleKey input) {
					auto it = active.find(input);
					return updated.contains(input) || (it != active.end() && it->second.layers);
				};
				if (occupied(update.source))
					continue;
				if (!update.previous) {
					pending.append(i, std::move(edit));
				} else if (!occupied(*update.previous) && apply(edit->program)) {
					updated.insert(update.source);
					updated.insert(*update.previous);
					states[i] = State::Applied;
				}
				continue;
			}
			auto replacements = infer(header, *provider, samples, scratch);
			if (!replacements)
				continue;
			if (replacements->empty()) {
				if (provider->spirv_declarations.size() == 1) {
					states[i] = State::Pending;
					waiting = true;
				}
				continue;
			}
			if (std::ranges::any_of(*replacements, [&](const auto &item) { return updated.contains(item.source); }))
				continue;
			ShaderPatch program;
			program.resources = provider->spirv_declarations;
			program.sample_overrides = std::move(*replacements);
			if (!apply(program))
				continue;
			states[i] = State::Applied;
			retry = waiting;
		}
		flush();
		// Only committed branches can unlock an earlier consumer. Never
		// reinterpret an unrelated original sample on a later pass.
		samples = {};
	} while (retry);

	// DXIL cache indices and callback links follow configuration order,
	// even when shader instructions depend on a later provider.
	for (size_t i = 0; i < providers.size(); ++i)
		if (states[i] == State::Applied)
			applied.push_back(providers[i]);
}

static std::shared_ptr<const ShaderPatch> compile_vertex_insertion(const ShaderRegexGroup &provider,
	std::span<const View> operands, View before, View after, View patched,
	VertexSource::Lanes layout = VertexSource::Lanes::XYZ)
{
	auto program = std::make_shared<ShaderPatch>();
	program->resources = provider.spirv_declarations;
	Compiler compiler{*program, provider, nullptr};
	for (auto operand : operands) {
		auto key = reg(operand);
		auto slot = binding(operand, 'r', 4096);
		if (!slot || key != std::format("r{}", *slot) || !valid_mask(swizzle(operand)) ||
		    provider.temp_regs.contains(std::string(key)))
			return {};
		auto &lanes = compiler.registers[key];
		for (char component : swizzle(operand)) {
			auto &lane = lanes[channels.find(component)];
			if (lane)
				return {};
			const auto index = unsigned(program->vertex.size());
			const bool address = layout == VertexSource::Lanes::IndexedZ && component == 'z';
			lane = compiler.emit(Op::VertexInput, index, 0, 0, address ? Type::UInt : Type::Float);
			if (address && lane)
				lane = compiler.bitcast(lane, Type::Float);
			if (!lane)
				return {};
			program->vertex.emplace(std::format("{}.{}", key, component), ShaderPatch::VertexLane{index, lane});
		}
	}

	// A provider may hoist a private resource load ahead of the captured
	// instructions. All writes to game registers must be at the mapped use.
	const auto suffix_size = after.size();
	for (auto line : patched | std::views::split('\n')) {
		auto text = trim(View(line));
		if (text.empty())
			continue;
		auto &context = before.empty() ? after : before;
		if (!context.empty() && text == context.substr(0, context.find('\n'))) {
			context.remove_prefix(text.size() + 1);
			continue;
		}
		if (after.size() != suffix_size)
			return {};
		auto inst = assembly_instruction(text);
		if (!before.empty() && (!inst.opcode.starts_with("ld_indexable(") || inst.operands.empty() ||
		    !inst.operands.front().starts_with('$')))
			return {};
		if (!compiler.instruction(std::move(inst), false, Compiler::Mapping::Update))
			return {};
	}
	if (!before.empty() || !after.empty() || !compiler.stack.empty() || compiler.failed)
		return {};
	if (layout == VertexSource::Lanes::XY)
		program->vertex.erase(std::format("{}.z", reg(operands.front())));
	bool changed = false;
	for (auto &[name, lane] : program->vertex) {
		auto result = compiler.registers.at(reg(name))[channels.find(name.back())];
		if (!result || compiler.type(result) != Type::Float)
			return {};
		changed |= lane.result != result;
		if (layout == VertexSource::Lanes::IndexedZ && lane.input == 2) {
			result = lane.result == result ? program->values[result - 1].a : compiler.bitcast(result, Type::UInt);
			if (!result)
				return {};
		}
		lane.result = result;
	}
	if (!changed)
		return {};
	eliminate_unused(*program);
	if (layout == VertexSource::Lanes::XY && std::ranges::any_of(program->values, [](const auto &v) {
		return v.op == Op::VertexInput && v.a == 2;
	}))
		return {};
	const PatchBindings used(program->values);
	std::erase_if(program->resources, [&](auto resource) { return !used.uses(resource); });
	return program;
}

struct ProjectedPatch {
	size_t provider;
	std::shared_ptr<const ShaderPatch> program;
	std::vector<size_t> dependencies;
};

static std::vector<ProjectedPatch> CompileShaderProjections(const std::string &declarations, const ShaderRegexGroup::Projection &projection,
	std::span<const ShaderRegexGroup *const> providers, std::span<const ShaderRegexGroup *const> applied,
	int ini, ShaderRegexScratch &scratch)
{
	std::vector<ProjectedPatch> programs;
	auto source = declarations;
	std::vector<View> operands;
	size_t boundary = 0;
	for (auto line : projection.assembly | std::views::split(View("\\n"))) {
		auto instruction = trim(View(line));
		if (instruction.starts_with("@value ")) {
			if (!operands.empty())
				return {};
			operands = assembly_instruction(instruction).operands;
			boundary = source.size() - declarations.size();
			continue;
		}
		if (!instruction.empty())
			source += std::string(instruction) + "\n";
	}
	auto mapping = View(source).substr(declarations.size());
	const bool vertex = !operands.empty();
	const ProjectionFlow original;
	ProjectionFlow flow;
	for (size_t index = 0; index < providers.size(); ++index) {
		const auto *provider = providers[index];
		if (std::ranges::contains(applied, provider) || provider->shader_models.contains("vs_5_0") != vertex)
			continue;
		// A shared mapping must supply an instruction the provider needs.
		auto plain = declarations + "ret\n";
		if (projection.shared && apply_insertions(*provider, plain, scratch))
			continue;
		auto patched = source + flow.instructions + "ret\n";
		bool independent = false;
		if (!apply_insertions(*provider, patched, scratch)) {
			if (flow.updates.empty())
				continue;
			// A provider may require the original mapping immediately before ret.
			patched = source + "ret\n";
			if (!apply_insertions(*provider, patched, scratch))
				continue;
			independent = true;
		}
		if (!patched.starts_with(declarations) || !patched.ends_with("ret\n"))
			continue;
		const auto &inputs = independent ? original : flow;
		const auto rewritten = View(patched).substr(declarations.size(), patched.size() - declarations.size() - 4);
		if (vertex) {
			auto program = compile_vertex_insertion(*provider, operands, mapping.substr(0, boundary), mapping.substr(boundary), rewritten);
			if (!program)
				continue;
			// A second rewrite would have to match against the first result.
			if (!programs.empty())
				return {};
			programs.push_back({index, std::move(program)});
		} else if (rewritten.starts_with(mapping)) {
			auto body = rewritten.substr(mapping.size());
			if (!body.starts_with(inputs.instructions))
				continue;
			body.remove_prefix(inputs.instructions.size());
			if (body.empty())
				continue;
			if (!independent && projection.shared && flow.extend(index, *provider, projection, mapping, body))
				continue;
			if (auto program = compile_program(*provider, {}, ini, body, mapping, &projection, inputs)) {
				std::vector<size_t> dependencies;
				const auto stores = program->store_mask();
				for (auto [owner, begin, end] : inputs.updates) {
					auto values = std::span(program->values).subspan(begin, end - begin);
					if (std::ranges::all_of(values, [](const auto &value) { return value.op == Op::Unused; }))
						continue;
					dependencies.push_back(owner);
					PatchBindings used(values);
					used.raw_reads &= ~stores;
					program->inherited_samplers |= used.samplers;
					for (auto resource : providers[owner]->spirv_declarations)
						if (used.uses(resource))
							program->resources.push_back(resource);
				}
				for (auto resource : program->resources)
					if (resource.kind == SpirvDeclarationKind::SAMPLER)
						program->inherited_samplers &= ~(1u << resource.reg);
				programs.emplace_back(index, std::move(program), std::move(dependencies));
			}
		} else if (projection.shared && inputs.updates.empty()) {
			auto replacements = compile_sample_overrides(mapping, rewritten, *provider);
			if (replacements.empty())
				continue;
			auto program = std::make_shared<ShaderPatch>();
			for (const auto &replacement : replacements)
				program->resources.push_back({SpirvDeclarationKind::TEXTURE2D, replacement.replacement});
			program->sample_overrides = std::move(replacements);
			programs.push_back({index, std::move(program)});
		}
	}
	return programs;
}

bool ApplyShaderProjections(const std::string &declarations, const ShaderRegexGroup &mapping,
	std::span<const ShaderRegexGroup *const> providers,
	std::vector<const ShaderRegexGroup *> &applied, int ini, ShaderRegexScratch &scratch,
	const std::function<bool(const ShaderPatch &)> &emit)
{
	const auto &projection = *mapping.projection;
	std::vector<bool> used(providers.size());
	bool matched = false;
	for (const auto &patch : CompileShaderProjections(declarations, projection, providers, applied, ini, scratch)) {
		if (!emit(*patch.program))
			continue;
		matched = true;
		used[patch.provider] = true;
		for (auto index : patch.dependencies)
			used[index] = true;
	}
	if (!matched)
		return false;
	applied.push_back(&mapping);
	if (projection.shared)
		for (size_t i = 0; i < used.size(); ++i)
			if (used[i])
				applied.push_back(providers[i]);
	return true;
}

std::optional<VertexSite::MatrixProduct> VertexSite::MatrixProduct::match(const std::array<ConstantBufferRow, 4> &rows)
{
	const auto first = rows[1];
	if (first.index > D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT - 4 || rows[0] != ConstantBufferRow{first.slot, first.index + 1} ||
	    rows[2] != ConstantBufferRow{first.slot, first.index + 2} || rows[3] != ConstantBufferRow{first.slot, first.index + 3})
		return {};
	return MatrixProduct{rows[0]};
}

std::string VertexTransfer::assembly(std::string_view declarations, unsigned base) const
{
	constexpr std::string_view delimiter = "dcl_temps 1\n";
	if (!declarations.ends_with(delimiter) || !VertexSite::MatrixProduct::match(object) ||
	    !VertexSite::MatrixProduct::match(scene) || object[0].slot == scene[0].slot)
		return {};
	declarations.remove_suffix(delimiter.size());
	std::string text(declarations);
	text += std::format("dcl_temps {}\n", base + 2);
	const auto world = std::format("r{}", base);
	const auto projected = std::format("r{}", base + 1);
	for (bool local : {true, false}) {
		const auto &rows = local ? object : scene;
		const auto source = local ? std::format("v{}", position) : world;
		const auto &temp = local ? world : projected;
		auto row = [&](unsigned i) { return std::format("cb{}[{}].xyzw", rows[i].slot, rows[i].index); };
		text += std::format("mul {}.xyzw, {}.yyyy, {}\n", temp, source, row(0));
		text += std::format("mad {}.xyzw, {}, {}.xxxx, {}.xyzw\n", temp, row(1), source, temp);
		text += std::format("mad {}.xyzw, {}, {}.zzzz, {}.xyzw\n", temp, row(2), source, temp);
		if (local)
			text += std::format("add {}.xyzw, {}.xyzw, {}\n", world, world, row(3));
		else
			text += std::format("mad o{}.xyzw, {}, {}.wwww, {}.xyzw\n", clip, row(3), world, projected);
	}
	text += std::format("mov o{}.xy, v{}.xyxx\nmov o{}.xyzw, l(0, 0, 0, 0)\nret\n", texcoord, uv, extra);
	return text;
}

static VertexSource::Lanes matrix_result_lanes(std::array<View, 4> dots, const std::vector<View> &multiply,
	ConstantBufferRow scale, View following, View selection, View position, unsigned &index_slot)
{
	using enum VertexSource::Lanes;
	const auto captured = reg(multiply[1]);
	if (!binding(multiply[0], 'r', 4096) || !binding(captured, 'r', 4096))
		return Conflict;
	std::array<std::string, 3> selected;
	bool indexed = false;
	if (!selection.empty()) {
		auto select = assembly_instruction(selection);
		const auto &args = select.operands;
		if (args.size() != 4 || reg(args[0]) != captured || !args[2].starts_with("l("))
			return Conflict;
		auto mask = swizzle(args[0]);
		indexed = mask == "xyw";
		if ((!indexed && mask != "xyz") || swizzle(args[3]).size() != 4)
			return Conflict;
		for (unsigned i = 0; i < 3; ++i) {
			if (reg(args[3]) != reg(dots[i]) || swizzle(args[3])[channels.find(mask[i])] != dots[i].back())
				return Conflict;
			selected[i] = std::format("{}.{}", captured, mask[i]);
			dots[i] = selected[i];
		}
	} else if (reg(dots[0]) != captured || swizzle(dots[0]) != "x")
		return Conflict;
	std::array<ConstantBufferRow, 4> rows{scale};
	std::array factors{dots[1], dots[0], dots[2], dots[3]};
	View dest = multiply[0], scalar = multiply[1];
	for (size_t i = 0; i < factors.size(); ++i) {
		if (i == 3 && !selection.empty()) {
			// A deferred fourth dot may use the captured Z bits as a row index.
			View vector;
			for (unsigned lane = 0; lane < 4; ++lane) {
				auto load = assembly_instruction(take(following));
				if (load.opcode != "mov" || load.operands.size() != 2)
					return Conflict;
				auto target = load.operands[0], source = load.operands[1];
				if (!lane)
					vector = reg(target);
				if (!binding(vector, 'r', 4096) || vector == reg(dest) || reg(position) == vector ||
				    target != std::format("{}.{}", vector, channels[lane]) || !source.ends_with("].w"))
					return Conflict;
				if (indexed) {
					if (reg(dest) == captured || vector == captured || !source.starts_with("cb"))
						return Conflict;
					auto slot = number<unsigned>(source.substr(2, source.find('[') - 2));
					if (!slot || *slot >= D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT ||
					    (lane && *slot != index_slot) || source != std::format("cb{}[{}.z + {}].w", *slot, captured, lane))
						return Conflict;
					index_slot = *slot;
				} else if (source.contains(std::format("[{}.", captured)))
					return Conflict;
			}
			auto fourth = assembly_instruction(take(following));
			if (fourth.opcode != "dp4" || fourth.operands.size() != 3 || fourth.operands[2] != position ||
			    fourth.operands[1] != std::format("{}.xyzw", vector) || swizzle(fourth.operands[0]).size() != 1 ||
			    !binding(fourth.operands[0], 'r', 4096) || reg(fourth.operands[0]) == reg(dest))
				return Conflict;
			factors[i] = fourth.operands[0];
		}
		if (i) {
			auto term = assembly_instruction(take(following));
			auto &a = term.operands;
			if (term.opcode != "mad" || a.size() != 4 || a[3] != dest || swizzle(a[0]) != "xyzw" ||
			    !binding(a[0], 'r', 4096) || swizzle(a[1]) != "xyzw")
				return Conflict;
			auto row = buffer_row(reg(a[1]));
			if (!row)
				return Conflict;
			rows[i] = *row;
			dest = a[0];
			scalar = a[2];
		}
		auto dot = factors[i];
		if (reg(scalar) != reg(dot) || swizzle(scalar).size() != 4 ||
		    !std::ranges::all_of(swizzle(scalar), [&](char c) { return c == dot.back(); }))
			return Conflict;
		for (auto future : std::span(factors).subspan(i + 1))
			if (reg(dest) == reg(future))
				return Conflict;
		// A split Z can be discarded only if the next full write kills the old lane.
		if (i == 1 && reg(dots[2]) != captured && reg(dest) != captured)
			return Conflict;
	}
	if (!VertexSite::MatrixProduct::match(rows))
		return Conflict;
	if (!selection.empty())
		return indexed ? IndexedZ : SelectedXYZ;
	if (reg(dots[2]) != captured)
		return XY;
	return swizzle(dots[2]) == "z" ? XYZ : Conflict;
}

std::optional<VertexSource> ShaderPatchInference::observe_vertex(const std::string &assembly,
	const ShaderRegexGroup &group, const void *data, size_t size)
{
	auto patched = assembly;
	ShaderRegexScratch scratch;
	if (!apply_insertions(group, patched, scratch))
		return {};
	View source(assembly), replacement(patched), position, selection;
	std::array<View, 4> dots{};
	unsigned count = 0;
	while (!source.empty()) {
		auto rest = source;
		auto line = take(source);
		auto inst = assembly_instruction(line);
		const auto &args = inst.operands;
		if (take(replacement) != line) {
			if (inst.opcode != "mul" || args.size() != 3 || !View(patched).ends_with(rest) ||
			    swizzle(args[0]) != "xyzw" || swizzle(args[1]) != "yyyy" || swizzle(args[2]) != "xyzw")
				return {};
			auto scale = buffer_row(reg(args[2]));
			std::vector<Dx12SignatureElement> signature;
			if (!scale || !Dx12ReadSignature(data, size, false, &signature) || signature.empty())
				return {};
			VertexSource result{{{}, *scale}, VertexSource::Lanes::Conflict};
			for (const auto &input : signature) {
				if (input.reg >= result.key.inputs.size() || !input.mask || result.key.inputs[input.reg])
					return {};
				result.key.inputs[input.reg] = uint8_t(input.mask);
			}
			if (count == 4 || !selection.empty())
				result.lanes = matrix_result_lanes(dots, args, *scale, source, selection, position, result.index_slot);
			return result;
		}
		if (!selection.empty()) {
			selection = {};
			count = 0;
		}
		if (count == 3 && inst.opcode == "movc") {
			selection = line;
			continue;
		}
		if (!count && inst.opcode != "dp4")
			continue;
		if (args.empty() || !binding(args[0], 'r', 4096) || !valid_mask(swizzle(args[0])) ||
		    (inst.opcode != "mov" && inst.opcode != "dp4" && !(count == 3 && (inst.opcode == "ne" || inst.opcode == "lt")))) {
			count = 0;
			continue;
		}
		if ((reg(args[0]) == reg(position) && !(inst.opcode == "dp4" && count == 3)) ||
		    std::ranges::any_of(std::span(dots).first(count), [&](View prior) {
			return reg(prior) == reg(args[0]) && swizzle(args[0]).contains(prior.back());
		}))
			count = 0;
		if (inst.opcode == "dp4") {
			if (args.size() != 3 || swizzle(args[0]).size() != 1 || !binding(args[2], 'r', 4096) ||
			    swizzle(args[1]) != "xyzw" || swizzle(args[2]) != "xyzw" || (count != 3 && reg(args[0]) == reg(args[2]))) {
				count = 0;
				continue;
			}
			if (position != args[2] || count == 4)
				count = 0;
			position = args[2];
			dots[count++] = args[0];
		}
	}
	return {};
}

std::optional<VertexSite::DotTransform> VertexSite::DotTransform::match(
	const std::array<std::optional<ConstantBufferComponent>, 3> &weights)
{
	if (!weights[0])
		return {};
	auto expected = *weights[0];
	for (const auto &weight : weights) {
		if (weight != expected)
			return {};
		++expected.row.index;
	}
	return DotTransform{*weights[0]};
}

static VertexSource::Lanes matrix_lanes(const ShaderRegexGroup &provider, View header, const VertexSite::MatrixProduct &matrix)
{
	using enum VertexSource::Lanes;
	VertexSource::Key key{{}, matrix.scale};
	while (!header.empty()) {
		auto line = take(header);
		if (!line.starts_with("dcl_input "))
			continue;
		auto input = line.substr(10);
		auto slot = binding(input, 'v', unsigned(key.inputs.size()));
		auto mask = swizzle(input);
		if (!slot || !valid_mask(mask) || key.inputs[*slot])
			return VertexSource::Lanes::Conflict;
		for (char lane : mask)
			key.inputs[*slot] |= uint8_t(1u << channels.find(lane));
	}
	auto it = std::ranges::lower_bound(provider.vertex_sources, key, {}, &VertexSource::key);
	if (it == provider.vertex_sources.end() || it->key != key || matrix.selected != (it->lanes == SelectedXYZ || it->lanes == IndexedZ))
		return Conflict;
	if (it->lanes == IndexedZ && (!matrix.indexed_dot || matrix.indexed_dot->slot != it->index_slot))
		return Conflict;
	return it->lanes;
}

static constexpr View ssa_identifier = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_.$-";

static View next_ssa_id(View &text)
{
	auto start = text.find('%');
	if (start == View::npos)
		return {};
	auto end = (std::min)(text.size(), text.find_first_not_of(ssa_identifier, start + 1));
	auto id = text.substr(start, end - start);
	text.remove_prefix(end);
	return id;
}

class TranslationChain {
	View remaining;
	std::unordered_set<View> derived;
public:
	TranslationChain(View native, const VertexSite &first)
	{
		auto begin = native.find(first.instruction);
		if (begin != View::npos)
			remaining = native.substr(begin + first.instruction.size());
		std::visit([&](const auto &inputs) {
			derived.insert(inputs.begin(), inputs.begin() + inputs.size() / 2);
		}, first.inputs);
	}

	bool reaches(const VertexSite &next)
	{
		// The later local position must consume the first world position in
		// the same block. Instruction order alone can change between compilers.
		auto end = remaining.find(next.instruction);
		if (end == View::npos)
			return false;
		auto body = remaining.substr(0, end);
		remaining.remove_prefix(end);
		while (!body.empty()) {
			auto line = take(body);
			line = trim(line.substr(0, line.find(';')));
			if (line.starts_with("br ") || line.starts_with("switch ") || line.ends_with(" = OpLabel"))
				return false;
			auto eq = line.find(" = ");
			if (!line.starts_with('%') || eq == View::npos)
				continue;
			auto operands = line.substr(eq + 3);
			for (auto id = next_ssa_id(operands); !id.empty(); id = next_ssa_id(operands)) {
				if (derived.contains(id)) {
					derived.insert(line.substr(0, eq));
					break;
				}
			}
		}
		return std::visit([&](const auto &inputs) {
			return std::ranges::any_of(std::span(inputs).last(inputs.size() / 2), [&](View id) { return derived.contains(id); });
		}, next.inputs);
	}
};

std::optional<VertexPatch> InferVertexPatch(const std::string &header, View native, std::span<const VertexSite> sites,
	std::span<const ShaderRegexGroup *const> providers, ShaderRegexScratch &scratch)
{
	std::optional<VertexPatch> match;
	std::optional<TranslationChain> chain;
	for (const auto &site : sites) {
		auto translation = std::get_if<VertexSite::Translation>(&site.operation);
		auto matrix = std::get_if<VertexSite::MatrixProduct>(&site.operation);
		auto kind = translation ? ShaderRegexGroup::TranslateVertex :
			matrix ? ShaderRegexGroup::MatrixProduct : ShaderRegexGroup::TransformVertex;
		for (auto provider : providers) {
			if (provider->inference != kind)
				continue;
			auto lanes = matrix ? matrix_lanes(*provider, header, *matrix) : VertexSource::Lanes::XYZ;
			if (lanes == VertexSource::Lanes::Conflict)
				continue;
			bool first_only = true;
			auto compile = [&](unsigned base) {
				std::string before, after;
				if (translation) {
					auto [offset, scale, component] = *translation;
					before = std::format("add r{}.xyzw, r{}.xyzw, cb{}[{}].xyzw\n", base, base + 1, offset.slot, offset.index);
					after = std::format("mul r{}.xyzw, r{}.{}, cb{}[{}].xyzw\n",
						base + 2, base, std::string(4, channels[component]), scale.slot, scale.index);
				} else if (matrix) {
					after = std::format("mul r{}.xyzw, r{}.yyyy, cb{}[{}].xyzw\n",
						base + 1, base, matrix->scale.slot, matrix->scale.index);
				} else {
					auto [row, lane] = std::get<VertexSite::DotTransform>(site.operation).next;
					before = std::format("dp4 r{}.w, r{}.xyzw, r{}.xyzw\n", base, base + 1, base + 2);
					after = std::format("mov r{}.x, cb{}[{}].{}\n", base + 3, row.slot, row.index, channels[lane]);
				}
				auto patched = header + before + after + "ret\n";
				if (!apply_insertions(*provider, patched, scratch) || !patched.starts_with(header) || !patched.ends_with("ret\n"))
					return std::shared_ptr<const ShaderPatch>{};
				if (match && translation) {
					auto repeated = header + before + after + before + after + "ret\n";
					first_only &= apply_insertions(*provider, repeated, scratch) &&
					              repeated == patched.substr(0, patched.size() - 4) + before + after + "ret\n";
				}
				const std::array names{std::format("r{}.xyz", base), std::format("r{}.xyz", base + 1)};
				const std::array<View, 2> operands{names[0], names[1]};
				return compile_vertex_insertion(*provider, std::span(operands).first(translation ? 2 : 1), before, after,
					View(patched).substr(header.size(), patched.size() - header.size() - 4), lanes);
			};
			auto program = compile(0);
			if (!program)
				continue;
			// Native SSA has no DXBC register numbers. Require the same computation after renaming.
			auto renamed = compile(10);
			auto result = [](const auto &entry) { return entry.second.result; };
			if (!renamed || renamed->values != program->values ||
			    !std::ranges::equal(program->vertex, renamed->vertex, {}, result, result))
				continue;
			if (match) {
				auto previous = std::get_if<VertexSite::Translation>(&match->site.operation);
				if (provider != match->provider || !translation || !previous || *translation != *previous || !first_only)
					return {};
				if (!chain)
					chain.emplace(native, match->site);
				if (!chain->reaches(site))
					return {};
				continue;
			}
			match.emplace(provider, std::move(program), site);
			if (lanes == VertexSource::Lanes::XY)
				std::get<VertexSite::Scalars>(match->site.inputs).resize(2);
			else if (lanes == VertexSource::Lanes::IndexedZ)
				std::get<VertexSite::Scalars>(match->site.inputs)[2] = matrix->indexed_dot->base;
			else if (matrix)
				std::get<VertexSite::MatrixProduct>(match->site.operation).indexed_dot.reset();
			for (const auto &value : match->program->values)
				if (value.op == Op::Buffer)
					match->site.rows.try_emplace({value.a, value.b});
		}
	}
	return match;
}

struct VertexUses {
	struct Use {
		size_t start, length;
		unsigned result;
	};
	std::vector<Use> uses;
	std::vector<std::string> sources;
	std::vector<unsigned> results;

	bool bind(const ShaderPatch &program, View text, size_t &insertion, size_t end, const VertexSite *site)
	{
		if (program.vertex.empty())
			return true;
		if (site) {
			results.resize(program.vertex.size());
			for (const auto &[name, lane] : program.vertex)
				results[lane.input] = lane.result;
			auto anchor = text.find(site->instruction, insertion);
			if (anchor >= end)
				return false;
			insertion = text.find('\n', anchor) + 1;
			if (auto scalars = std::get_if<VertexSite::Scalars>(&site->inputs))
				sources = *scalars;
			return insertion && insertion < end;
		}
		constexpr View token = "@zz_value(";
		sources.resize(program.vertex.size());
		uses.reserve(program.vertex.size());
		auto start = text.find(token, insertion);
		while (start < end) {
			auto first = start + token.size();
			auto close = text.find(')', first);
			if (close >= end)
				return false;
			auto args = text.substr(first, close - first);
			auto comma = args.find(',');
			auto lane = comma == View::npos && program.vertex.size() == 1 ?
				program.vertex.begin() : program.vertex.find(trim(args.substr(0, comma)));
			if (lane == program.vertex.end())
				return false;
			auto id = trim(comma == View::npos ? args : args.substr(comma + 1));
			auto &source = sources[lane->second.input];
			if (!source.empty() || id.size() < 2 || id.front() != '%' ||
			    id.find_first_not_of(ssa_identifier, 1) != View::npos)
				return false;
			source = id;
			uses.push_back({start, close - start + 1, lane->second.result});
			start = text.find(token, close + 1);
		}
		if (uses.size() != sources.size())
			return false;
		insertion = text.rfind('\n', uses.front().start) + 1;
		// The whole vector is computed before its first native use.
		return std::ranges::all_of(sources, [&](const auto &id) { return text.find(id + " = ") < insertion; });
	}

	bool rewrite(std::string &text, size_t start, size_t end, const VertexSite &site, const ShaderPatch &program,
		std::span<const std::string> ids, std::string &code, View prefix = {}) const
	{
		std::map<View, std::string> replacements;
		if (auto scalars = std::get_if<VertexSite::Scalars>(&site.inputs)) {
			for (size_t i = 0; i < scalars->size(); ++i) {
				if (program.values[results[i] - 1].type == Type::UInt)
					continue;
				if ((*scalars)[i] != ids[results[i]])
					replacements.emplace((*scalars)[i], ids[results[i]]);
			}
		} else {
			const auto &vectors = std::get<VertexSite::Vectors>(site.inputs);
			for (size_t i = 0; i < vectors.size(); ++i) {
				auto vector = vectors[i];
				for (unsigned lane = 0; lane < 3; ++lane) {
					auto index = i * 3 + lane;
					const auto &value = program.values[results[index] - 1];
					if (value.op == Op::VertexInput && value.a == index)
						continue;
					auto next = std::format("{}vertex{}", prefix, index);
					code += std::format("{} = OpCompositeInsert %zz_v4float {} {} {}\n", next, ids[results[index]], vector, lane);
					vector = std::move(next);
				}
				if (vector != vectors[i])
					replacements.emplace(vectors[i], std::move(vector));
			}
		}

		// DXIL proves both definitions are in the insertion block. A SPIR-V
		// source can originate in a predecessor, so restrict its uses to this block.
		auto tail = View(text).substr(start, end - start);
		auto block = prefix.empty() ? View::npos : tail.find(" = OpLabel\n");
		std::string updated;
		size_t copied = 0;
		auto remaining = tail;
		for (auto id = next_ssa_id(remaining); !id.empty(); id = next_ssa_id(remaining)) {
			auto found = replacements.find(id);
			if (found == replacements.end())
				continue;
			auto first = tail.size() - remaining.size() - id.size();
			if (first >= block)
				return false;
			updated.append(tail.substr(copied, first - copied));
			updated += found->second;
			copied = first + id.size();
		}
		if (!copied) {
			auto matrix = std::get_if<VertexSite::MatrixProduct>(&site.operation);
			return replacements.empty() && matrix && matrix->indexed_dot && ids[results[2]] != matrix->indexed_dot->base;
		}
		text.replace(start, copied, updated);
		return true;
	}

	void replace(std::string &text, std::span<const std::string> ids) const
	{
		for (auto use : uses | std::views::reverse)
			text.replace(use.start, use.length, ids[use.result]);
	}
};

struct OutputStores {
	struct Range { size_t start, end; };
	std::vector<Range> ranges;

	// Keep all definitions in place and emit the combined patch at the last store.
	bool remove(std::string &text, size_t &insertion, bool spirv)
	{
		std::ranges::sort(ranges, {}, &Range::start);
		auto first = ranges.front().start, last = ranges.back().end;
		auto span = View(text).substr(first, last - first);
		if (spirv) {
			if (span.contains(" = OpLabel\n") || span.contains("OpLoad %zz_v4float %zz_out_loc") ||
			    span.contains("OpAccessChain %zz_ptr_Output_"))
				return false;
		} else if (span.contains("\n  br ") || span.contains("\n  switch ") || span.contains("\n; <label>"))
			return false;

		size_t dest = first;
		for (auto [start, end] : ranges) {
			if (start < first)
				return false;
			if (start > first)
				std::memmove(text.data() + dest, text.data() + first, start - first);
			dest += start - first;
			first = end;
		}
		text.erase(dest, last - dest);
		insertion = dest;
		return true;
	}
};

bool PatchDxilProgram(std::string &text, size_t entry, const Dx12ShaderInfo &shader, const ShaderPatch &program, size_t ordinal,
	const DxilProjectionInputs &sources)
{
	auto start = DxilBodyStart(text, entry);
	if (start == text.npos)
		return false;
	auto end = text.find("\n}", start);
	if (end == text.npos)
		return false;

	VertexUses vertex;
	if (!vertex.bind(program, text, start, end, sources.vertex))
		return false;
	struct Output {
		std::array<std::string, 4> original, stores;
	};
	std::map<unsigned, Output> outputs;
	if (program.sample_update) {
		const auto call = text.find(std::format("\n  {} = call %dx.types.ResRet.f32 @dx.op.sample", sources.sample), entry);
		if (call >= end)
			return false;
		start = text.find('\n', call + 1) + 1;
	}
	if (program.has_color()) {
		const auto ret = text.find("ret void", start);
		if (ret >= end || text.find("ret void", ret + 1) < end)
			return false;
		OutputStores stores;
		for (const auto &[slot, color] : program.colors) {
			const auto target = shader.target_ids[slot];
			if (!target)
				return false;
			auto &output = outputs[slot];
			for (unsigned i = 0; i < color.lanes.size(); ++i) {
				auto &store = output.stores[i];
				store = std::format("  call void @dx.op.storeOutput.f32(i32 5, i32 {}, i32 0, i8 {}, float ", *target, i);
				auto at = text.find(store, start);
				if (at >= ret || text.find(store, at + 1) < end)
					return false;
				auto value = at + store.size();
				auto close = text.find(')', value), next = text.find('\n', value);
				if (close >= next || next > ret)
					return false;
				output.original[i] = text.substr(value, close - value);
				stores.ranges.emplace_back(at, next + 1);
			}
		}
		if (!stores.remove(text, start, false))
			return false;
	}
	if (sources.transform || !sources.half_normal.empty() || !program.stores.empty()) {
		// Normal outputs and discard instructions can follow the original color stores.
		auto ret = text.find("ret void", start);
		const auto close = text.find("\n}", start);
		if (ret == text.npos || close < ret || text.find("ret void", ret + 1) < close)
			return false;
		start = text.rfind('\n', ret) + 1;
	}
	std::vector<Dx12SignatureElement> inputs;
	std::string code;
	std::array<std::string, 4> blended;
	std::array<unsigned, 4> blend_order{0, 1, 2, 3};
	if (program.sample_update && program.sample_update->previous) {
		// Preserve the numbered SSA definitions and the exact native arithmetic.
		// Only a contiguous group of adds can move before the inserted program.
		std::array<size_t, 4> positions;
		for (unsigned lane = 0; lane < 4; ++lane) {
			auto pos = text.find(std::format("\n  {} = fadd ", sources.blend_results[lane]), start - 1);
			if (pos >= end)
				return false;
			positions[lane] = pos + 1;
		}
		std::ranges::sort(blend_order, {}, [&](unsigned lane) { return positions[lane]; });
		start = positions[blend_order.front()];
		auto cursor = start;
		for (unsigned lane : blend_order) {
			if (cursor != positions[lane])
				return false;
			auto rhs = cursor + 2 + sources.blend_results[lane].size();
			cursor = text.find('\n', rhs) + 1;
			blended[lane] = std::format("%zz_ir{}_blend{}", ordinal, lane);
			code += "  " + blended[lane] + text.substr(rhs, cursor - rhs);
		}
		text.erase(start, cursor - start);
	}
	std::array<std::string, 3> buffer_rows;
	std::vector<std::string> ids(1);
	ids.reserve(program.values.size() + 1);
	auto declare = [&](View signature) {
		if (!text.contains(signature.substr(0, signature.find('('))))
			text += std::format("\n{}\n", signature);
	};
	const auto store_mask = program.store_mask();
	for (auto [op, type, a, b, c, sampler, lod, z, image] : program.values) {
		auto id = std::format("%zz_ir{}_{}", ordinal, ids.size());
		std::string expr;
		switch (op) {
		case Op::Unused:
			ids.emplace_back();
			continue;
		case Op::Copy:
			ids.push_back(ids[a]);
			continue;
		case Op::Bitcast:
			expr = std::format("bitcast {} {} to {}", type == Type::Float ? "i32" : "float", ids[a],
				type == Type::Float ? "float" : "i32");
			break;
		case Op::Integer:
			ids.push_back(std::to_string(a));
			continue;
		case Op::Literal:
			ids.push_back(std::format("0x{:016X}", std::bit_cast<uint64_t>(double(std::bit_cast<float>(a)))));
			continue;
		case Op::VertexInput:
			ids.push_back(vertex.sources[a]);
			continue;
		case Op::BlendInput:
			expr = std::format("extractvalue %dx.types.ResRet.f32 {}, {}", sources.blend_samples[b], a);
			break;
		case Op::SampleValue:
			if (!blended[a].empty()) {
				ids.push_back(blended[a]);
				continue;
			}
			if (sources.sample.empty())
				return false;
			expr = std::format("extractvalue %dx.types.ResRet.f32 {}, {}", sources.sample, a);
			break;
		case Op::SampleArgument:
			if (sources.argument.empty())
				return false;
			ids.emplace_back(sources.argument);
			continue;
		case Op::SampleUV:
			if (a >= sources.uv.size() || sources.uv[a].empty())
				return false;
			ids.emplace_back(sources.uv[a]);
			continue;
		case Op::Normal:
			if (sources.transform && !sources.transform->half) {
				ids.emplace_back(sources.transform->normal[a]);
				continue;
			}
			if (!sources.transform && a >= sources.half_normal.size())
				return false;
			expr = std::format("fmul float {}, 2.000000e+00", sources.transform ? sources.transform->normal[a] : sources.half_normal[a]);
			break;
		case Op::Register: case Op::Buffer: {
			if (sources.vertex && op == Op::Buffer) {
				auto &row = sources.vertex->rows.at({a, b});
				if (row.empty())
					return false;
				expr = std::format("extractvalue %dx.types.CBufRet.f32 {}, {}", row, c);
				break;
			}
			if (auto inputs = program.guard_inputs(); inputs && op == Op::Buffer) {
				const auto slot = (*inputs)[0].component.row == ConstantBufferRow{a, b} ? 0 : 1;
				const auto &input = (*inputs)[slot];
				expr = std::format("extractvalue %dx.types.CBufRet.f32 {}, {}", std::get<std::string>(input.source), c);
				break;
			}
			if (sources.transform && op == Op::Buffer) {
				// The original load can be local to a branch that does not dominate the color store.
				auto index = b - sources.transform->first.index;
				auto &row = buffer_rows[index];
				if (row.empty()) {
					row = id + "row";
					code += std::format("  {} = {}\n", row, sources.transform->loads[index]);
				}
				expr = std::format("extractvalue %dx.types.CBufRet.f32 {}, {}", row, c);
				break;
			}
			auto source = "%zz_" + projection_input(op, a, b, c);
			if (text.find(source + " = ") >= start)
				return false;
			ids.push_back(std::move(source));
			continue;
		}
		case Op::Output:
			ids.push_back(outputs.at(a).original[b]);
			continue;
		case Op::Input: {
			if (inputs.empty() && !Dx12ReadSignature(shader.bytecode, shader.size, false, &inputs))
				return false;
			auto input = std::ranges::find(inputs, a, &Dx12SignatureElement::reg);
			if (input == inputs.end() || !(input->mask & (1u << b)) || input->component_type != D3D_REGISTER_COMPONENT_FLOAT32 ||
			    input->system_value != D3D_NAME_UNDEFINED || std::ranges::count(inputs, a, &Dx12SignatureElement::reg) != 1)
				return false;
			auto row = shader.input_rows[a];
			if (row.id == UINT8_MAX || !text.contains("declare float @dx.op.loadInput.f32("))
				return false;
			expr = std::format("call float @dx.op.loadInput.f32(i32 4, i32 {}, i32 {}, i8 {}, i32 undef)", row.id, row.row, b);
			break;
		}
		case Op::WordIndex:
			expr = "lshr i32 " + ids[a] + ", 2";
			break;
		case Op::RawLoad: {
			declare("declare %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32, %dx.types.Handle, i32, i32)");
			const bool writable = store_mask & (1ull << a);
			if (writable)
				code += std::format("  {}byte = shl i32 {}, 2\n", id, ids[b]);
			code += std::format("  {}raw = call %dx.types.ResRet.i32 @dx.op.bufferLoad.i32(i32 68, %dx.types.Handle %zz_{}u{}, i32 {}, i32 undef)\n",
				id, writable ? "d3dmigoto_" : "raw_", a, writable ? id + "byte" : ids[b]);
			code += std::format("  {}word = extractvalue %dx.types.ResRet.i32 {}raw, 0\n", id, id);
			expr = "bitcast i32 " + id + "word to float";
			break;
		}
		case Op::RawStore: {
			declare("declare void @dx.op.bufferStore.i32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i8)");
			const auto &store = program.stores[a];
			if (store.predicate)
				code += std::format("  br i1 {}, label {}write, label {}done\n{}write:\n",
					ids[store.predicate], id, id, id.substr(1));
			code += std::format("  call void @dx.op.bufferStore.i32(i32 69, %dx.types.Handle %zz_d3dmigoto_u{}, i32 {}, i32 undef",
				store.slot, ids[store.address]);
			unsigned mask = 0;
			for (auto word : store.words) {
				code += ", i32 " + (word ? ids[word] : std::string("undef"));
				if (word)
					mask = mask * 2 + 1;
			}
			code += std::format(", i8 {})\n", mask);
			if (store.predicate)
				code += std::format("  br label {}done\n{}done:\n", id, id.substr(1));
			ids.emplace_back();
			continue;
		}
		case Op::BufferLoad:
			declare("declare %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32, %dx.types.Handle, i32, i32)");
			expr = std::format("call %dx.types.ResRet.f32 @dx.op.bufferLoad.f32(i32 68, %dx.types.Handle %zz_d3dmigoto_t{}, i32 {}, i32 undef)", a, ids[b]);
			break;
		case Op::Ini:
		case Op::Load:
			declare("declare %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32, %dx.types.Handle, i32, i32, i32, i32, i32, i32, i32)");
			expr = std::format("call %dx.types.ResRet.f32 @dx.op.textureLoad.f32(i32 66, %dx.types.Handle %zz_d3dmigoto_t{}, i32 0, i32 {}, i32 {}, i32 undef, i32 undef, i32 undef, i32 undef)",
				a, op == Op::Ini ? std::to_string(b) : ids[b], op == Op::Ini ? "undef" : ids[c]);
			break;
		case Op::Resample: {
			auto pos = text.rfind("call %dx.types.ResRet.f32 @dx.op.sample", start);
			if (pos == text.npos)
				return false;
			auto call = View(text).substr(pos);
			constexpr View handle = "%dx.types.Handle ";
			auto begin = call.find(handle);
			auto end = call.find('\n');
			if (begin >= end)
				return false;
			begin += handle.size();
			auto comma = call.find(',', begin);
			if (comma >= end)
				return false;
			expr = std::format("{}%zz_d3dmigoto_t{}{}", call.substr(0, begin), a, call.substr(comma, end - comma));
			break;
		}
		case Op::Sample: {
			auto handle = std::format("%zz_d3dmigoto_s{}", sampler);
			if (program.sample_update && sampler == program.sample_update->source.sampler)
				handle = sources.sampler;
			else if (!text.contains(handle + " = ")) {
				handle = std::format("%zz_dxbc_s{}", sampler);
				if (!text.contains(handle + " = "))
					return false;
			}
			if (lod)
				declare("declare %dx.types.ResRet.f32 @dx.op.sampleLevel.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float)");
			else
				declare("declare %dx.types.ResRet.f32 @dx.op.sample.f32(i32, %dx.types.Handle, %dx.types.Handle, float, float, float, float, i32, i32, i32, float)");
			const char *offset = image == SpirvDeclarationKind::TEXTURECUBE ? "undef" : "0";
			expr = std::format("call %dx.types.ResRet.f32 @dx.op.{}.f32(i32 {}, %dx.types.Handle %zz_d3dmigoto_t{}, %dx.types.Handle {}, float {}, float {}, float {}, float undef, i32 {}, i32 {}, i32 undef, float {})",
				lod ? "sampleLevel" : "sample", lod ? 62 : 60, a, handle, ids[b], ids[c], z ? ids[z] : "undef", offset, offset, lod ? ids[lod] : "undef");
			break;
		}
		case Op::Size:
			declare("declare %dx.types.Dimensions @dx.op.getDimensions(i32, %dx.types.Handle, i32)");
			expr = std::format("call %dx.types.Dimensions @dx.op.getDimensions(i32 72, %dx.types.Handle %zz_d3dmigoto_t{}, i32 0)", a);
			break;
		case Op::Component:
			if (program.values[a - 1].op == Op::Size) {
				expr = std::format("extractvalue %dx.types.Dimensions {}, {}", ids[a], b);
				if (type == Type::Float) {
					code += "  " + id + "u = " + expr + "\n";
					expr = "uitofp i32 " + id + "u to float";
				}
			} else
				expr = std::format("extractvalue %dx.types.ResRet.f32 {}, {}", ids[a], b);
			break;
		case Op::Add: case Op::Multiply: case Op::Divide:
			expr = std::format("{} float {}, {}", op == Op::Add ? "fadd" : op == Op::Multiply ? "fmul" : "fdiv", ids[a], ids[b]);
			break;
		case Op::Negate:
			expr = (type == Type::UInt ? "sub i32 0, " : "fsub float -0.000000e+00, ") + ids[a];
			break;
		case Op::Unary:
			declare("declare float @dx.op.unary.f32(i32, float)");
			expr = std::format("call float @dx.op.unary.f32(i32 {}, float {})",
				unary_ops[b].dxil, ids[a]);
			break;
		case Op::Min: case Op::Max:
			declare("declare float @dx.op.binary.f32(i32, float, float)");
			expr = std::format("call float @dx.op.binary.f32(i32 {}, float {}, float {})", op == Op::Min ? 36 : 35, ids[a], ids[b]);
			break;
		case Op::Equal: case Op::NotEqual: case Op::Less: case Op::GreaterEqual:
			expr = std::format("fcmp {} float {}, {}", op == Op::Equal ? "oeq" : op == Op::NotEqual ? "une" : op == Op::Less ? "olt" : "oge", ids[a], ids[b]);
			break;
		case Op::And: expr = "and i1 " + ids[a] + ", " + ids[b]; break;
		case Op::Not: expr = "xor i1 " + ids[a] + ", true"; break;
		case Op::ToUInt: expr = "fptoui float " + ids[a] + " to i32"; break;
		case Op::ToInt: expr = "fptosi float " + ids[a] + " to i32"; break;
		case Op::UIntFloat: expr = "uitofp i32 " + ids[a] + " to float"; break;
		case Op::IntFloat: expr = "sitofp i32 " + ids[a] + " to float"; break;
		case Op::UIntEqual: case Op::UIntLess: case Op::IntLess:
			expr = std::format("icmp {} i32 {}, {}", op == Op::UIntEqual ? "eq" : op == Op::IntLess ? "slt" : "ult", ids[a], ids[b]);
			break;
		case Op::IntAdd: case Op::IntMul: case Op::BitAnd: case Op::BitOr: case Op::BitXor:
			expr = std::format("{} i32 {}, {}", op == Op::IntAdd ? "add" : op == Op::IntMul ? "mul" :
				op == Op::BitAnd ? "and" : op == Op::BitOr ? "or" : "xor", ids[a], ids[b]);
			break;
		case Op::Select:
			expr = std::format("select i1 {0}, {1} {2}, {1} {3}", ids[a], type == Type::Bool ? "i1" : type == Type::UInt ? "i32" : "float", ids[b], ids[c]);
			break;
		case Op::Discard:
			declare("declare void @dx.op.discard(i32, i1)");
			code += "  call void @dx.op.discard(i32 82, i1 " + ids[a] + ")\n";
			ids.emplace_back();
			continue;
		}
		code += "  " + id + " = " + expr + "\n";
		ids.push_back(std::move(id));
	}
	for (const auto &[slot, color] : program.colors)
		for (unsigned i = 0; i < color.lanes.size(); ++i)
			code += outputs.at(slot).stores[i] + ids[color.lanes[i]] + ")\n";
	if (program.sample_update && program.sample_update->previous) {
		for (unsigned lane : blend_order)
			code += std::format("  {0} = select i1 true, float {1}, float {1}\n",
				sources.blend_results[lane], ids[program.sample_update->result[lane]]);
	} else if (program.sample_update) {
		auto stop = end;
		bool used = false;
		for (unsigned lane = 0; lane < 4; ++lane) {
			auto result = program.sample_update->result[lane];
			const auto &value = program.values[result - 1];
			if (value.op == Op::SampleValue && value.a == lane)
				continue;
			const auto extract = std::format(" = extractvalue %dx.types.ResRet.f32 {}, {}", sources.sample, lane);
			// Keep the original numbered SSA definition without changing NaNs or signed zeros.
			const auto updated = std::format(" = select i1 true, float {0}, float {0}", ids[result]);
			auto cursor = text.find(extract, start);
			while (cursor < stop) {
				used = true;
				text.replace(cursor, extract.size(), updated);
				stop = stop - extract.size() + updated.size();
				cursor = text.find(extract, cursor + updated.size());
			}
		}
		if (!used)
			return false;
	}
	if (sources.vertex) {
		auto matrix = std::get_if<VertexSite::MatrixProduct>(&sources.vertex->operation);
		if (matrix && matrix->indexed_dot && ids[vertex.results[2]] != matrix->indexed_dot->base) {
			const auto &dot = *matrix->indexed_dot;
			const auto &base = ids[vertex.results[2]];
			auto pos = text.find(dot.instruction, start);
			if (pos >= end)
				return false;
			// Other loads can share the original index. Only this dot consumes
			// the updated rows. Out-of-range DXBC constant buffer reads yield zero.
			std::string weights;
			for (unsigned i = 0; i < 4; ++i) {
				auto name = std::format("%zz_ir{}_row{}_", ordinal, i);
				code += std::format(
					"  {0}index = add i32 {1}, {2}\n"
					"  {0}valid = icmp ult i32 {0}index, {3}\n"
					"  {0}safe = select i1 {0}valid, i32 {0}index, i32 0\n"
					"  {0}load = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle {4}, i32 {0}safe)\n"
					"  {0}w = extractvalue %dx.types.CBufRet.i32 {0}load, 3\n"
					"  {0}bits = select i1 {0}valid, i32 {0}w, i32 0\n"
					"  {0}value = bitcast i32 {0}bits to float\n", name, base, i, dot.rows, dot.handle);
				if (i)
					weights += ", float ";
				weights += name + "value";
			}
			text.replace(pos + dot.weights_start, dot.weights_size, weights);
			end = text.find("\n}", start);
		}
		if (!vertex.rewrite(text, start, end, *sources.vertex, program, ids, code))
			return false;
	}
	vertex.replace(text, ids);
	for (size_t i = program.guards.size(); i-- > 0;) {
		const auto &guard = program.guards[i];
		auto pos = guard.locate(text, entry, end);
		if (pos == std::string::npos || (i + 1 < program.guards.size() && pos >= start))
			return false;
		start = pos;
		const auto value = std::format("%zz_ir{}_guard{}", ordinal, i);
		if (auto literal = std::get_if<ShaderPatch::Guard::Literal>(&guard.operand)) {
			text.replace(start + guard.instruction.rfind(guard.result), guard.result.size(), value);
			code += std::format("  {} = select i1 {}, float {}, float {}\n",
				value, ids[guard.condition], guard.result, ids[literal->value]);
		} else if (auto replacement = guard.replacement(ids); !replacement) {
			auto original = guard.additional_discard ? value + "_original" : value;
			auto gate = std::format("  {} = and i1 {}, {}\n", original, ids[guard.condition], guard.result);
			if (guard.additional_discard)
				gate += std::format("  {} = or i1 {}, {}\n", value, original, ids[guard.additional_discard]);
			text.replace(start + guard.instruction.find(guard.result), guard.result.size(), value);
			text.insert(start, gate);
		} else {
			// Keep the native operation and give the select its original numbered SSA ID.
			text.replace(start + guard.instruction.find(guard.result), guard.result.size(), value);
			start = text.find('\n', start) + 1;
			code += std::format("  {} = select i1 {}, float {}, float {}\n",
				guard.result, ids[guard.condition], *replacement, value);
		}
	}
	text.insert(start, code);
	if (text.contains("declare %dx.types.Dimensions ") && !text.contains("%dx.types.Dimensions = type"))
		text.insert(entry, "%dx.types.Dimensions = type { i32, i32, i32, i32 }\n");
	if (text.contains("declare %dx.types.ResRet.f32 ") && !text.contains("%dx.types.ResRet.f32 = type"))
		text.insert(entry, "%dx.types.ResRet.f32 = type { float, float, float, float, i32 }\n");
	if (text.contains("declare %dx.types.ResRet.i32 ") && !text.contains("%dx.types.ResRet.i32 = type"))
		text.insert(entry, "%dx.types.ResRet.i32 = type { i32, i32, i32, i32, i32 }\n");
	return true;
}

bool PatchSpirvProgram(std::string &text, const ShaderPatch &program, unsigned ordinal, unsigned ini_params, std::string_view mapping_prefix,
	const SpirvProjectionInputs &sources)
{
	const auto entry = text.find("@zz_entry\n");
	const auto end = text.find("\nOpFunctionEnd", entry);
	const auto global = text.find("@zz_globals\n");
	if (entry == text.npos || end == text.npos || global >= entry)
		return false;
	auto at = entry;
	VertexUses vertex;
	if (!vertex.bind(program, text, at, end, sources.vertex))
		return false;
	std::map<unsigned, std::string> originals;
	if (program.has_color()) {
		OutputStores stores;
		for (const auto &[target, color] : program.colors) {
			const auto output = "%zz_out_loc" + std::to_string(target);
			const auto store = "OpStore " + output + " ";
			auto pos = text.find(store, entry);
			if (pos >= end || text.find(store, pos + 1) < end ||
			    !text.contains(output + " = OpVariable %zz_ptr_Output_v4float Output\n"))
				return false;
			auto next = text.find('\n', pos);
			auto &original = originals[target];
			original = text.substr(pos + store.size(), next - pos - store.size());
			if (!original.starts_with('%') || original.contains(' '))
				return false;
			stores.ranges.emplace_back(pos, next + 1);
		}
		if (!stores.remove(text, at, true))
			return false;
	}
	const auto store_mask = program.store_mask();
	if (store_mask) {
		// Branching through a store must not change any successor's OpPhi predecessors.
		const auto ret = text.find("\nOpReturn\n", entry);
		if (ret >= end || text.find("\nOpReturn\n", ret + 1) < end || (program.has_color() && at != ret + 1))
			return false;
		at = ret + 1;
	}
	auto mapped = [&](const std::string &name, View type) {
		const auto assignment = "\n" + name + " = Op";
		auto start = text.find(assignment);
		if (start >= at)
			return false;
		start += assignment.size();
		auto instruction = View(text).substr(start, text.find('\n', start) - start);
		auto result = instruction.find(' ');
		return result != View::npos && instruction.substr(result + 1).starts_with(type);
	};
	const auto prefix = std::format("%zz_ir{}_", ordinal);
	auto sample = sources.sample;
	if (program.sample_update) {
		const auto lookup = text.find("\n" + sample + (program.sample_update->previous ? " = OpFAdd " : " = OpImageSample"), entry);
		if (lookup >= end)
			return false;
		sample = prefix + "original";
		text.replace(lookup + 1, sources.sample.size(), sample);
		at = text.find('\n', lookup + 1) + 1;
	}
	std::string globals, code;
	uint64_t raw_images = 0;
	bool load_constants = false, alpha_mask = false;
	auto raw_image = [&](unsigned slot) {
		const auto id = prefix + "raw" + std::to_string(slot);
		const auto bit = 1ull << slot;
		if (!(raw_images & bit)) {
			const SpirvDeclaration binding{store_mask & bit ? SpirvDeclarationKind::RAW_UAV_WRITE : SpirvDeclarationKind::RAW_UAV_READ, slot};
			if (!raw_images)
				globals += prefix + "zero = OpConstant %zz_uint 0\n";
			code += std::format("{0} = OpLoad %zz_{1} %{2}\n{0}size = OpImageQuerySize %zz_uint {0}\n",
				id, binding.image_type(), binding.variable());
			raw_images |= bit;
		}
		return id;
	};
	std::array<std::string, 3> buffer_rows;
	std::vector<std::string> ids(1);
	auto index = [&](unsigned n) {
		auto name = prefix + "index" + std::to_string(n);
		if (!globals.contains(name + " = "))
			globals += name + " = OpConstant %zz_int " + std::to_string(n) + "\n";
		return name;
	};
	for (auto [op, type, a, b, c, sampler, lod, z, image] : program.values) {
		const auto id = prefix + std::to_string(ids.size());
		auto binary = [&](View instruction) { return std::format("{} {} {}", instruction, ids[a], ids[b]); };
		std::string expr;
		switch (op) {
		case Op::Unused:
			ids.emplace_back();
			continue;
		case Op::Copy:
			ids.push_back(ids[a]);
			continue;
		case Op::Bitcast:
			expr = std::format("OpBitcast %zz_{} {}", type == Type::Float ? "float" : "uint", ids[a]);
			break;
		case Op::Integer:
			globals += std::format("{} = OpConstant %zz_uint {}\n", id, a);
			ids.push_back(id);
			continue;
		case Op::Literal:
			globals += std::format("{} = OpConstant %zz_float {:.9g}\n", id, std::bit_cast<float>(a));
			ids.push_back(id);
			continue;
		case Op::Input: {
			auto input = a ? "%zz_in_loc" + std::to_string(a - 1) : "%zz_in_FragCoord";
			auto width = 2u;
			for (; width <= 4; ++width)
				if (text.contains(std::format("{} = OpVariable %zz_ptr_Input_v{}float Input\n", input, width)))
					break;
			if (width > 4 || b >= width)
				return false;
			code += std::format("{}vec = OpLoad %zz_v{}float {}\n", id, width, input);
			expr = std::format("OpCompositeExtract %zz_float {}vec {}", id, b);
			break;
		}
		case Op::VertexInput:
			if (sources.vertex && vertex.sources.empty()) {
				const auto &inputs = std::get<VertexSite::Vectors>(sources.vertex->inputs);
				expr = std::format("OpCompositeExtract %zz_float {} {}", inputs[a / 3], a % 3);
				break;
			}
			ids.push_back(vertex.sources[a]);
			continue;
		case Op::SampleArgument:
			if (!mapped(sources.argument, "%zz_float "))
				return false;
			ids.push_back(sources.argument);
			continue;
		case Op::BlendInput: case Op::SampleValue: case Op::SampleUV: {
			const bool uv = op == Op::SampleUV;
			const auto &source = uv ? sources.uv : op == Op::BlendInput ? sources.blend_samples[b] : sample;
			if (source.empty() || (uv && a >= 2) || !mapped(source, uv ? "%zz_v2float " : "%zz_v4float "))
				return false;
			expr = std::format("OpCompositeExtract %zz_float {} {}", source, a);
			break;
		}
		case Op::Normal:
			if (sources.transform) {
				expr = std::format("OpCompositeExtract %zz_float %{} {}", sources.transform->normal, a);
				break;
			}
			if (a >= 3 || sources.normal.empty() || text.find("\n" + std::string(sources.normal) + " = OpExtInst ") >= at)
				return false;
			expr = std::format("OpCompositeExtract %zz_float {} {}", sources.normal, a);
			break;
		case Op::Register: case Op::Buffer: {
			if (sources.vertex && op == Op::Buffer) {
				auto &row = sources.vertex->rows.at({a, b});
				if (row.empty())
					return false;
				expr = std::format("OpCompositeExtract %zz_float {} {}", row, c);
				break;
			}
			if (auto inputs = program.guard_inputs(); inputs && op == Op::Buffer) {
				const auto slot = (*inputs)[0].component.row == ConstantBufferRow{a, b} ? 0 : 1;
				const auto &input = (*inputs)[slot];
				auto &row = buffer_rows[slot];
				if (row.empty()) {
					if (auto vector = std::get_if<std::string>(&input.source))
						row = *vector;
					else {
						row = id + "row";
						code += row + "ptr = OpAccessChain %zz_ptr_Uniform_v4float";
						for (auto index : std::get<std::vector<uint32_t>>(input.source))
							code += std::format(" %{}", index);
						code += std::format("\n{0} = OpLoad %zz_v4float {0}ptr\n", row);
					}
				}
				expr = std::format("OpCompositeExtract %zz_float {} {}", row, c);
				break;
			}
			if (sources.transform && op == Op::Buffer) {
				// Recreate the static uniform access in the output block, including the pointer.
				auto offset = b - sources.transform->first.index;
				auto matrix = sources.transform->matrix_type;
				auto &row = buffer_rows[matrix ? 0 : offset];
				if (row.empty()) {
					auto pointer = std::format("\n%{} = ", sources.transform->pointers[matrix ? 0 : offset]);
					auto pos = text.find(pointer, entry);
					if (pos >= end)
						return false;
					pos += pointer.size();
					auto chain = View(text).substr(pos, text.find('\n', pos) - pos);
					if (!chain.starts_with("OpAccessChain "))
						return false;
					row = id + "row";
					if (sources.transform->array_index)
						code += std::format("{}ptr = {} {}\n", row, chain.substr(0, chain.rfind(' ')),
							index(*sources.transform->array_index + offset));
					else
						code += std::format("{}ptr = {}\n", row, chain);
					code += std::format("{0} = OpLoad %{1} {0}ptr\n", row, matrix ? std::to_string(matrix) : "zz_v4float");
				}
				if (matrix) {
					// SPIR-V indexes columns first even when memory is row-major.
					if (sources.transform->row_major)
						std::swap(offset, c);
					expr = std::format("OpCompositeExtract %zz_float {} {} {}", row, offset, c);
				} else
					expr = std::format("OpCompositeExtract %zz_float {} {}", row, c);
				break;
			}
			auto source = std::string(mapping_prefix) + projection_input(op, a, b, c);
			if (!mapped(source, "%zz_float "))
				return false;
			ids.push_back(std::move(source));
			continue;
		}
		case Op::Output: expr = std::format("OpCompositeExtract %zz_float {} {}", originals.at(a), b); break;
		case Op::Ini:
			if (b >= ini_params)
				return false;
			code += std::format("{}ptr = OpAccessChain %zz_ptr_Uniform_v4float %IniParams {} {}\n", id, index(0), index(b));
			expr = "OpLoad %zz_v4float " + id + "ptr";
			break;
		case Op::WordIndex:
			expr = "OpShiftRightLogical %zz_uint " + ids[a] + " " + index(2);
			break;
		case Op::RawStore: {
			const auto &store = program.stores[a];
			const auto buffer = raw_image(store.slot);
			if (store.predicate)
				code += std::format("OpSelectionMerge {0}done None\nOpBranchConditional {1} {0}write {0}done\n{0}write = OpLabel\n",
					id, ids[store.predicate]);
			code += std::format("{}base = OpShiftRightLogical %zz_uint {} {}\n", id, ids[store.address], index(2));
			for (unsigned i = 0; i < store.words.size() && store.words[i]; ++i) {
				const auto lane = id + "lane" + std::to_string(i);
				if (i)
					code += std::format("{}pos = OpIAdd %zz_uint {}base {}\n", lane, id, index(i));
				code += std::format("{0}valid = OpULessThan %zz_bool {3} {2}size\n"
					"OpSelectionMerge {0}end None\nOpBranchConditional {0}valid {0}write {0}end\n{0}write = OpLabel\n"
					"{0} = OpCompositeConstruct %zz_v4uint {1} {1} {1} {1}\nOpImageWrite {2} {3} {0}\n"
					"OpBranch {0}end\n{0}end = OpLabel\n", lane, ids[store.words[i]], buffer, i ? lane + "pos" : id + "base");
			}
			if (store.predicate)
				code += std::format("OpBranch {0}done\n{0}done = OpLabel\n", id);
			ids.emplace_back();
			continue;
		}
		case Op::RawLoad: {
			const auto buffer = raw_image(a);
			code += std::format("{0}valid = OpULessThan %zz_bool {1} {2}size\n"
				"{0}pos = OpSelect %zz_uint {0}valid {1} {3}zero\n"
				"{0}raw = {4} %zz_v4uint {2} {0}pos\n"
				"{0}bits = OpCompositeExtract %zz_uint {0}raw 0\n"
				"{0}word = OpSelect %zz_uint {0}valid {0}bits {3}zero\n",
				id, ids[b], buffer, prefix, store_mask & (1ull << a) ? "OpImageRead" : "OpImageFetch");
			expr = "OpBitcast %zz_float " + id + "word";
			break;
		}
		case Op::BufferLoad:
			code += std::format("{}img = OpLoad %zz_imagebuffer_float %tb{}\n", id, a);
			expr = std::format("OpImageFetch %zz_v4float {}img {}", id, ids[b]);
			break;
		case Op::Resample: {
			auto pos = text.rfind("OpImageSample", at);
			if (pos == text.npos)
				return false;
			auto line = View(text).substr(pos);
			constexpr View type = " %zz_v4float ";
			auto pair = line.find(type);
			auto end = line.find('\n');
			if (pair >= end || sources.sampler.empty())
				return false;
			pair += type.size();
			auto tail = line.find(' ', pair);
			if (tail >= end)
				return false;
			code += std::format("{0}img = OpLoad %zz_image2d_float %t{1}\n"
				"{0}pair = OpSampledImage %zz_sampled_image2d_float {0}img {2}\n", id, a, sources.sampler);
			expr = std::format("{}{}pair{}", line.substr(0, pair), id, line.substr(tail, end - tail));
			break;
		}
		case Op::Size: case Op::Load: case Op::Sample: {
			const SpirvDeclaration resource{image, a};
			code += std::format("{}img = OpLoad %zz_{} %{}\n", id, resource.image_type(), resource.variable());
			if (op == Op::Size)
				expr = "OpImageQuerySizeLod %zz_v2int " + id + "img " + index(0);
			else if (op == Op::Load) {
				if (!load_constants) {
					globals += std::format("{0}origin = OpConstantNull %zz_v2uint\n{0}black = OpConstantNull %zz_float\n", prefix);
					load_constants = true;
				}
				code += std::format(
					"{0}uv = OpCompositeConstruct %zz_v2uint {1} {2}\n"
					"{0}size = OpImageQuerySizeLod %zz_v2uint {0}img {3}\n"
					"{0}inside = OpULessThan %zz_v2bool {0}uv {0}size\n"
					"{0}safe = OpSelect %zz_v2uint {0}inside {0}uv {4}origin\n"
					"{0}valid = OpAll %zz_bool {0}inside\n",
					id, ids[b], ids[c], index(0), prefix);
				expr = std::format("OpImageFetch %zz_v4float {0}img {0}safe Lod {1}", id, index(0));
			} else {
				auto handle = id + "s";
				if (program.sample_update && sampler == program.sample_update->source.sampler)
					handle = sources.sampler;
				else if (!(program.inherited_samplers & (1u << sampler)))
					code += std::format("{} = OpLoad %zz_sampler %s{}\n", handle, sampler);
				else if (!sources.sampler_variables.empty()) {
					if (sampler >= sources.sampler_variables.size() || !sources.sampler_variables[sampler])
						return false;
					code += std::format("{} = OpLoad %zz_sampler %{}\n", handle, sources.sampler_variables[sampler]);
				} else {
					handle = std::format("{}dxbc_s{}", mapping_prefix, sampler);
					if (!mapped(handle, "%zz_sampler ")) {
						if (sampler || sources.sampler.empty())
							return false;
						handle = id + "s";
						code += std::format("{} = OpLoad %zz_sampler {}\n", handle, sources.sampler);
					}
				}
				code += z ? std::format("{}uv = OpCompositeConstruct %zz_v3float {} {} {}\n", id, ids[b], ids[c], ids[z]) :
					std::format("{}uv = OpCompositeConstruct %zz_v2float {} {}\n", id, ids[b], ids[c]);
				code += std::format("{0}pair = OpSampledImage %zz_sampled_{1} {0}img {2}\n", id, resource.image_type(), handle);
				expr = lod ? std::format("OpImageSampleExplicitLod %zz_v4float {0}pair {0}uv Lod {1}", id, ids[lod]) :
					std::format("OpImageSampleImplicitLod %zz_v4float {0}pair {0}uv", id);
			}
			break;
		}
		case Op::Component:
			if (program.values[a - 1].op == Op::Size) {
				if (b == 3)
					code += std::format("{}i = OpImageQueryLevels %zz_int {}img\n", id, ids[a]);
				else
					code += std::format("{}i = OpCompositeExtract %zz_int {} {}\n", id, ids[a], b);
				expr = (type == Type::UInt ? "OpBitcast %zz_uint " : "OpConvertSToF %zz_float ") + id + "i";
			} else if (program.values[a - 1].op == Op::Load) {
				auto outside = prefix + "black";
				if (b == 3) {
					// D3D fills a missing alpha channel with one even for an out-of-bounds load.
					if (!alpha_mask) {
						code += std::format(
							"{0}maskptr = OpAccessChain %zz_ptr_Uniform_v4float %IniParams {1} {2}\n"
							"{0}maskbits = OpLoad %zz_v4float {0}maskptr\n"
							"{0}missing = OpBitcast %zz_v4uint {0}maskbits\n", prefix, index(0), index(ini_params));
						alpha_mask = true;
					}
					const auto slot = program.values[a - 1].a;
					code += std::format(
						"{0}word = OpCompositeExtract %zz_uint {1}missing {2}\n"
						"{0}bit = OpBitFieldUExtract %zz_uint {0}word {3} {4}\n"
						"{0}alpha = OpConvertUToF %zz_float {0}bit\n", id, prefix, slot / 32, index(slot % 32), index(1));
					outside = id + "alpha";
				}
				code += std::format("{}lane = OpCompositeExtract %zz_float {} {}\n", id, ids[a], b);
				expr = std::format("OpSelect %zz_float {}valid {}lane {}", ids[a], id, outside);
			} else
				expr = std::format("OpCompositeExtract %zz_float {} {}", ids[a], b);
			break;
		case Op::Add: expr = binary("OpFAdd %zz_float"); break;
		case Op::Multiply: expr = binary("OpFMul %zz_float"); break;
		case Op::Divide: expr = binary("OpFDiv %zz_float"); break;
		case Op::Min: expr = binary("OpExtInst %zz_float %zz_glsl FMin"); break;
		case Op::Max: expr = binary("OpExtInst %zz_float %zz_glsl FMax"); break;
		case Op::Negate: expr = (type == Type::UInt ? "OpSNegate %zz_uint " : "OpFNegate %zz_float ") + ids[a]; break;
		case Op::Unary:
			expr = std::format("{} {}", unary_ops[b].spirv, ids[a]);
			if (unary_ops[b].opcode == "sat") {
				globals += std::format("{0}lo = OpConstant %zz_float 0\n{0}hi = OpConstant %zz_float 1\n", id);
				expr += " " + id + "lo " + id + "hi";
			}
			break;
		case Op::Equal: expr = binary("OpFOrdEqual %zz_bool"); break;
		case Op::NotEqual: expr = binary("OpFUnordNotEqual %zz_bool"); break;
		case Op::Less: expr = binary("OpFOrdLessThan %zz_bool"); break;
		case Op::GreaterEqual: expr = binary("OpFOrdGreaterThanEqual %zz_bool"); break;
		case Op::And: expr = binary("OpLogicalAnd %zz_bool"); break;
		case Op::Not: expr = "OpLogicalNot %zz_bool " + ids[a]; break;
		case Op::ToUInt: expr = "OpConvertFToU %zz_uint " + ids[a]; break;
		case Op::ToInt:
			code += std::format("{}s = OpConvertFToS %zz_int {}\n", id, ids[a]);
			expr = "OpBitcast %zz_uint " + id + "s";
			break;
		case Op::UIntFloat: expr = "OpConvertUToF %zz_float " + ids[a]; break;
		case Op::IntFloat:
			code += std::format("{}s = OpBitcast %zz_int {}\n", id, ids[a]);
			expr = "OpConvertSToF %zz_float " + id + "s";
			break;
		case Op::UIntEqual: expr = binary("OpIEqual %zz_bool"); break;
		case Op::UIntLess: expr = binary("OpULessThan %zz_bool"); break;
		case Op::IntLess: expr = binary("OpSLessThan %zz_bool"); break;
		case Op::IntAdd: expr = binary("OpIAdd %zz_uint"); break;
		case Op::IntMul: expr = binary("OpIMul %zz_uint"); break;
		case Op::BitAnd: expr = binary("OpBitwiseAnd %zz_uint"); break;
		case Op::BitOr: expr = binary("OpBitwiseOr %zz_uint"); break;
		case Op::BitXor: expr = binary("OpBitwiseXor %zz_uint"); break;
		case Op::Select:
			expr = std::format("OpSelect %zz_{} {} {} {}", type == Type::Bool ? "bool" : type == Type::UInt ? "uint" : "float", ids[a], ids[b], ids[c]);
			break;
		case Op::Discard:
			// Splitting a block with successors would invalidate their OpPhi predecessors.
			if (program.has_color() && !View(text).substr(at).starts_with("OpReturn\n"))
				return false;
			code += std::format("OpSelectionMerge {0}end None\nOpBranchConditional {1} {0}kill {0}end\n"
				"{0}kill = OpLabel\nOpKill\n{0}end = OpLabel\n", id, ids[a]);
			ids.emplace_back();
			continue;
		}
		code += id + " = " + expr + "\n";
		ids.push_back(id);
	}
	if (program.sample_update) {
		const auto &c = program.sample_update->result;
		code += std::format("{} = OpCompositeConstruct %zz_v4float {} {} {} {}\n",
			sources.sample, ids[c[0]], ids[c[1]], ids[c[2]], ids[c[3]]);
	}
	for (const auto &[target, color] : program.colors) {
		const auto &c = color.lanes;
		code += std::format("{0}color{5} = OpCompositeConstruct %zz_v4float {1} {2} {3} {4}\nOpStore %zz_out_loc{5} {0}color{5}\n",
			prefix, ids[c[0]], ids[c[1]], ids[c[2]], ids[c[3]], target);
	}
	if (sources.vertex && !vertex.rewrite(text, at, end, *sources.vertex, program, ids, code, prefix))
		return false;
	vertex.replace(text, ids);
	for (size_t i = program.guards.size(); i-- > 0;) {
		const auto &guard = program.guards[i];
		auto pos = guard.locate(text, entry, end);
		if (pos == std::string::npos || (i + 1 < program.guards.size() && pos >= at))
			return false;
		at = pos;
		const auto value = prefix + "guard" + std::to_string(i);
		if (auto literal = std::get_if<ShaderPatch::Guard::Literal>(&guard.operand)) {
			text.replace(at + guard.instruction.rfind(guard.result), guard.result.size(), value);
			code += std::format("{} = OpSelect %zz_float {} {} {}\n",
				value, ids[guard.condition], guard.result, ids[literal->value]);
		} else if (auto replacement = guard.replacement(ids); !replacement) {
			const auto operand = guard.instruction.find("OpBranchConditional " + guard.result + " ");
			if (operand == std::string::npos)
				return false;
			auto original = guard.additional_discard ? value + "_original" : value;
			auto gate = std::format("{} = OpLogicalAnd %zz_bool {} {}\n", original, ids[guard.condition], guard.result);
			if (guard.additional_discard)
				gate += std::format("{} = OpLogicalOr %zz_bool {} {}\n", value, original, ids[guard.additional_discard]);
			text.replace(at + operand + View("OpBranchConditional ").size(), guard.result.size(), value);
			text.insert(at, gate);
		} else {
			if (!guard.instruction.starts_with(guard.result + " = "))
				return false;
			text.replace(at, guard.result.size(), value);
			at = text.find('\n', at) + 1;
			code += std::format("{} = OpSelect %zz_float {} {} {}\n",
				guard.result, ids[guard.condition], *replacement, value);
		}
	}
	text.insert(at, code);
	text.insert(global, globals);
	return true;
}
