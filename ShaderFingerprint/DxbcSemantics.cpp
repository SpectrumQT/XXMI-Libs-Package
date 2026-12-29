#include "Semantics.h"
#include "../DirectX11/ByteCodeReader.h"
#include "um/d3d11TokenizedProgramFormat.hpp"

#include <unordered_map>

namespace ShaderFingerprint::IR {
namespace {
struct Operand {
	uint32_t token = 0, index = 0;
	Vector lanes{};
	unsigned component(unsigned i) const
	{
		switch (DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(token)) {
		case D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE: return (token >> (4 + 2 * i)) & 3;
		case D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE: return (token >> 4) & 3;
		default: return i;
		}
	}
};

class Reader final : public DxbcInstructionSink {
	Graph &graph;
	const ShaderBindings &bindings;
	std::unordered_map<uint32_t, Vector> temps;
	std::map<uint32_t, Cases> assignments;
	std::optional<uint64_t> current;
	unsigned cases = 0;
	size_t instructions = 0;
	bool in_switch = false;

	bool operand(std::span<const DxbcOperand> &operands, Operand &out)
	{
		if (operands.empty())
			return false;
		const auto &source = operands.front();
		operands = operands.subspan(1);
		const auto token = out.token = source.token;
		const auto modifier = source.modifier;
		if (source.unsupported_extension || modifier > D3D10_SB_OPERAND_MODIFIER_ABSNEG)
			return false;
		auto type = DECODE_D3D10_SB_OPERAND_TYPE(token);
		if (type == D3D11_SB_OPERAND_TYPE_INPUT_COVERAGE_MASK || unsigned(type) == 42) {
			out.lanes.fill(graph.input(type == D3D11_SB_OPERAND_TYPE_INPUT_COVERAGE_MASK ?
				Graph::Coverage : Graph::InnerCoverage, 0));
			return true;
		}
		if (type == D3D10_SB_OPERAND_TYPE_NULL)
			return true;
		const bool cb = type == D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER;
		if (modifier && !cb && type != D3D10_SB_OPERAND_TYPE_TEMP && type != D3D10_SB_OPERAND_TYPE_INPUT)
			return false;
		if (type == D3D10_SB_OPERAND_TYPE_IMMEDIATE32) {
			if (source.words == 1)
				out.lanes.fill(graph.constant(source.word(0)));
			else
				for (unsigned i = 0; i < 4; ++i)
					out.lanes[i] = graph.constant(source.word(i));
			return true;
		}
		if (source.words != (cb ? 2u : 1u))
			return false;
		out.index = source.word(0);
		const auto row = cb ? source.word(1) : 0;
		if (out.index >= 4096 || row >= 4096)
			return false;
		if (cb || type == D3D10_SB_OPERAND_TYPE_TEMP || type == D3D10_SB_OPERAND_TYPE_INPUT) {
			for (unsigned i = 0; i < 4; ++i) {
				unsigned c = out.component(i);
				out.lanes[i] = cb ? graph.buffer(row * 16 + c * 4) :
					type == D3D10_SB_OPERAND_TYPE_INPUT ? graph.input(out.index, c) : temps[out.index][c];
				if (modifier & D3D10_SB_OPERAND_MODIFIER_ABS)
					out.lanes[i] = graph.unary(Op::Absolute, out.lanes[i]);
				if (modifier & D3D10_SB_OPERAND_MODIFIER_NEG)
					out.lanes[i] = graph.unary(Op::Negate, out.lanes[i]);
			}
		}
		return true;
	}

	void invalidate(const Operand &dst)
	{
		const auto type = DECODE_D3D10_SB_OPERAND_TYPE(dst.token);
		if (in_switch || (type != D3D10_SB_OPERAND_TYPE_OUTPUT && type != D3D10_SB_OPERAND_TYPE_TEMP &&
				type != D3D10_SB_OPERAND_TYPE_NULL))
			return unknown();
		for (unsigned i = 0; i < 4; ++i) {
			if (!(dst.token & (16u << i)))
				continue;
			if (type == D3D10_SB_OPERAND_TYPE_OUTPUT)
				graph.output(dst.index, i, 0);
			else if (type == D3D10_SB_OPERAND_TYPE_TEMP)
				temps[dst.index][i] = 0;
		}
	}

	void unknown()
	{
		temps.clear();
		graph.branch();
		if (in_switch)
			graph.ambiguous_switch();
	}

public:
	Reader(Graph &graph, const ShaderBindings &bindings)
		: graph(graph), bindings(bindings) {}

	void instruction(uint32_t token, bool offset, std::span<const DxbcOperand> operands) override
	{
		if (++instructions > MaxInstructions || graph.limited())
			return;
		const auto op = DECODE_D3D10_SB_OPCODE_TYPE(token);
		Operand dst, a, b, c;
		switch (op) {
		case D3D10_SB_OPCODE_RET: return;
		case D3D10_SB_OPCODE_SWITCH:
			graph.branch();
			if (in_switch || cases || !operand(operands, a) || DECODE_D3D10_SB_OPERAND_TYPE(a.token) != D3D10_SB_OPERAND_TYPE_INPUT)
				graph.ambiguous_switch();
			in_switch = true;
			return;
		case D3D10_SB_OPCODE_CASE:
			current = operand(operands, a) ? graph.bits(a.lanes[0]) : std::nullopt;
			++cases;
			return;
		case D3D10_SB_OPCODE_DEFAULT:
			current = default_case;
			return;
		case D3D10_SB_OPCODE_BREAK:
			current.reset();
			return;
		case D3D10_SB_OPCODE_ENDSWITCH:
			temps.clear();
			for (auto &[lane, table] : assignments)
				if (table.size() == cases + 1)
					temps[lane / 4][lane % 4] = graph.choice(table);
			current.reset();
			in_switch = false;
			return;
		case D3D10_SB_OPCODE_DISCARD:
			if (operand(operands, a) && DECODE_D3D10_SB_INSTRUCTION_TEST_BOOLEAN(token) == D3D10_SB_INSTRUCTION_TEST_NONZERO)
				graph.discard(a.lanes[0]);
			return;
		case D3D10_SB_OPCODE_IF: case D3D10_SB_OPCODE_ELSE: case D3D10_SB_OPCODE_ENDIF:
			unknown();
			return;
		default: break;
		}
		const bool dependency = op == D3D10_SB_OPCODE_EXP || op == D3D10_SB_OPCODE_LOG ||
			op == D3D10_SB_OPCODE_SQRT || op == D3D10_SB_OPCODE_RSQ || op == D3D11_SB_OPCODE_RCP;
		const bool unary = dependency || op == D3D10_SB_OPCODE_MOV || op == D3D10_SB_OPCODE_ROUND_NE ||
			op == D3D10_SB_OPCODE_ROUND_NI || op == D3D10_SB_OPCODE_FRC ||
			op == D3D10_SB_OPCODE_UTOF || op == D3D10_SB_OPCODE_FTOI;
		if (!operand(operands, dst))
			return unknown();
		if (op == D3D10_SB_OPCODE_SINCOS) {
			if (!operand(operands, a))
				return unknown();
			invalidate(dst);
			return invalidate(a);
		}
		if (op == D3D10_SB_OPCODE_SAMPLE_B || op == D3D10_SB_OPCODE_SAMPLE_D ||
			op == D3D10_SB_OPCODE_SAMPLE_C || op == D3D10_SB_OPCODE_SAMPLE_C_LZ ||
			op == D3D10_1_SB_OPCODE_GATHER4 || op == D3D11_SB_OPCODE_GATHER4_C ||
			op == D3D11_SB_OPCODE_GATHER4_PO || op == D3D11_SB_OPCODE_GATHER4_PO_C)
			return invalidate(dst);
		if (!operand(operands, a) || (!unary && !operand(operands, b)) ||
			((op == D3D10_SB_OPCODE_MAD || op == D3D10_SB_OPCODE_MOVC) && !operand(operands, c))) {
			if (unary || op == D3D10_SB_OPCODE_ADD || op == D3D10_SB_OPCODE_MUL ||
				op == D3D10_SB_OPCODE_DIV || op == D3D10_SB_OPCODE_MAD || op == D3D10_SB_OPCODE_MOVC)
				return invalidate(dst);
			return unknown();
		}
		const bool texture = op == D3D10_SB_OPCODE_LD || op == D3D10_SB_OPCODE_SAMPLE ||
			op == D3D10_SB_OPCODE_SAMPLE_L || op == D3D10_SB_OPCODE_RESINFO;
		Vector raw{};
		if (texture) {
			if (offset)
				return invalidate(dst);
			if (DECODE_D3D10_SB_OPERAND_TYPE(b.token) != D3D10_SB_OPERAND_TYPE_RESOURCE ||
				b.index >= bindings.resources.size())
				return unknown();
			Op read = Op::Sample;
			if (op == D3D10_SB_OPCODE_LD) {
				read = Op::Load;
				const auto dimension = bindings.resources[b.index].dimension;
				if (dimension == D3D_SRV_DIMENSION_TEXTURE1D)
					graph.load(b.index, a.lanes[0], a.lanes[1]);
				else if (dimension == D3D_SRV_DIMENSION_TEXTURE2D)
					graph.texel_address(a.lanes[0], a.lanes[1], a.lanes[2]);
			} else if (op == D3D10_SB_OPCODE_RESINFO) {
				if (DECODE_D3D10_SB_RESINFO_INSTRUCTION_RETURN_TYPE(token) != D3D10_SB_RESINFO_INSTRUCTION_RETURN_UINT)
					return unknown();
				read = Op::Size;
			}
			const auto dim = bindings.resources[b.index].dimension;
			raw = graph.texture(read, b.index, a.lanes[0], dim == D3D_SRV_DIMENSION_TEXTURE1D ? 0 : a.lanes[1],
				op != D3D10_SB_OPCODE_SAMPLE_L);
		}
		for (unsigned i = 0; i < 4; ++i) {
			if (!(dst.token & (16u << i)))
				continue;
			Id x = a.lanes[i], y = b.lanes[i], result;
			const auto mul = (DECODE_D3D11_SB_INSTRUCTION_PRECISE_VALUES(token) & (1u << i)) ? Op::PreciseMul : Op::Mul;
			switch (op) {
			case D3D10_SB_OPCODE_MOV: result = x; break;
			case D3D10_SB_OPCODE_UTOF: result = graph.unary(Op::UIntToFloat, x); break;
			case D3D10_SB_OPCODE_FTOI: result = graph.unary(Op::FloatToInt, x); break;
			case D3D10_SB_OPCODE_ROUND_NE: result = graph.unary(Op::Round, x); break;
			case D3D10_SB_OPCODE_ROUND_NI: result = graph.unary(Op::Floor, x); break;
			case D3D10_SB_OPCODE_FRC: result = graph.unary(Op::Fraction, x); break;
			case D3D10_SB_OPCODE_IEQ: result = graph.binary(Op::Equal, x, y); break;
			case D3D10_SB_OPCODE_AND:
				result = graph.bits(y) == 0x3f800000 ? graph.unary(Op::Step, x) : 0;
				break;
			case D3D10_SB_OPCODE_OR: result = graph.binary(Op::Or, x, y); break;
			case D3D10_SB_OPCODE_GE: result = graph.binary(Op::GreaterEqual, x, y); break;
			case D3D10_SB_OPCODE_MOVC:
				result = graph.binary(Op::Select, x, graph.binary(Op::Alternatives, y, c.lanes[i]));
				break;
			case D3D10_SB_OPCODE_IADD: result = graph.binary(Op::IntegerAdd, x, y); break;
			case D3D10_SB_OPCODE_MIN: result = graph.binary(Op::Minimum, x, y); break;
			case D3D10_SB_OPCODE_MAX: result = graph.binary(Op::Maximum, x, y); break;
			case D3D10_SB_OPCODE_DP2: case D3D10_SB_OPCODE_DP3: case D3D10_SB_OPCODE_DP4:
				result = graph.binary(mul, a.lanes[0], b.lanes[0]);
				for (unsigned k = 1; k <= unsigned(op - D3D10_SB_OPCODE_DP2 + 1); ++k)
					result = graph.binary(Op::Add, result, graph.binary(mul, a.lanes[k], b.lanes[k]));
				break;
			case D3D10_SB_OPCODE_ADD: result = graph.binary(Op::Add, x, y); break;
			case D3D10_SB_OPCODE_MUL: result = graph.binary(mul, x, y); break;
			case D3D10_SB_OPCODE_DIV: result = graph.binary(Op::Div, x, y); break;
			case D3D10_SB_OPCODE_LT: result = graph.binary(Op::Less, x, y); break;
			case D3D10_SB_OPCODE_MAD: result = graph.binary(Op::Add, graph.binary(mul, x, y), c.lanes[i]); break;
			default:
				if (dependency)
					result = graph.unary(Op::Dependency, x);
				else if (texture)
					result = raw[b.component(i)];
				else
					return unknown();
			}
			if (token & D3D10_SB_INSTRUCTION_SATURATE_MASK)
				result = graph.unary(Op::Saturate, result);
			if (DECODE_D3D10_SB_OPERAND_TYPE(dst.token) == D3D10_SB_OPERAND_TYPE_OUTPUT)
				graph.output(dst.index, i, result);
			else if (DECODE_D3D10_SB_OPERAND_TYPE(dst.token) == D3D10_SB_OPERAND_TYPE_TEMP) {
				temps[dst.index][i] = result;
				if (current) {
					auto &table = assignments[dst.index * 4 + i];
					if (auto bits = graph.bits(result))
						table[*current] = *bits;
					else
						table.erase(*current);
				}
			}
		}
	}
};
}

bool read_dxbc(std::span<const uint8_t> code, ShaderBindings &bindings, ShaderSamplers &samplers,
	DxbcOperations &operations, Graph *graph)
{
	if (!graph)
		return get_shader_bindings_from_bytecode(code.data(), code.size(), &bindings, &samplers, &operations);
	Reader reader(*graph, bindings);
	operations.sink = &reader;
	bool ok = get_shader_bindings_from_bytecode(code.data(), code.size(), &bindings, &samplers, &operations);
	operations.sink = nullptr;
	return ok;
}
}
