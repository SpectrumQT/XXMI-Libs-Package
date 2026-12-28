#include "Semantics.h"
#include "../DirectX11/ByteCodeReader.h"
#include "um/d3d11TokenizedProgramFormat.hpp"

#include <cstring>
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

	bool operand(const uint8_t *&p, const uint8_t *end, Operand &out)
	{
		auto word = [&] {
			uint32_t n;
			memcpy(&n, p, sizeof(n));
			p += sizeof(n);
			return n;
		};
		if (p == end)
			return false;
		auto token = out.token = word();
		auto modifier = D3D10_SB_OPERAND_MODIFIER_NONE;
		if (DECODE_IS_D3D10_SB_OPERAND_EXTENDED(token)) {
			if (p == end)
				return false;
			auto extra = word();
			if (DECODE_D3D10_SB_EXTENDED_OPERAND_TYPE(extra) != D3D10_SB_EXTENDED_OPERAND_MODIFIER ||
				(extra & ~(D3D10_SB_EXTENDED_OPERAND_TYPE_MASK | D3D10_SB_OPERAND_MODIFIER_MASK)))
				return false;
			modifier = DECODE_D3D10_SB_OPERAND_MODIFIER(extra);
			if (modifier > D3D10_SB_OPERAND_MODIFIER_ABSNEG)
				return false;
		}
		auto type = DECODE_D3D10_SB_OPERAND_TYPE(token);
		if (modifier && type != D3D10_SB_OPERAND_TYPE_TEMP && type != D3D10_SB_OPERAND_TYPE_INPUT)
			return false;
		if (type == D3D10_SB_OPERAND_TYPE_IMMEDIATE32) {
			auto components = DECODE_D3D10_SB_OPERAND_NUM_COMPONENTS(token);
			if (components == D3D10_SB_OPERAND_1_COMPONENT && p < end)
				out.lanes.fill(graph.constant(word()));
			else if (components == D3D10_SB_OPERAND_4_COMPONENT && end - p >= 16) {
				for (auto &lane : out.lanes)
					lane = graph.constant(word());
			} else
				return false;
			return true;
		}
		if (p == end || DECODE_D3D10_SB_OPERAND_INDEX_DIMENSION(token) != D3D10_SB_OPERAND_INDEX_1D ||
			DECODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, token) != D3D10_SB_OPERAND_INDEX_IMMEDIATE32)
			return false;
		out.index = word();
		if (out.index >= 4096)
			return false;
		if (type == D3D10_SB_OPERAND_TYPE_TEMP || type == D3D10_SB_OPERAND_TYPE_INPUT) {
			for (unsigned i = 0; i < 4; ++i) {
				unsigned c = out.component(i);
				out.lanes[i] = type == D3D10_SB_OPERAND_TYPE_INPUT ? graph.input(out.index, c) : temps[out.index][c];
				if (modifier & D3D10_SB_OPERAND_MODIFIER_ABS)
					out.lanes[i] = graph.unary(Op::Absolute, out.lanes[i]);
				if (modifier & D3D10_SB_OPERAND_MODIFIER_NEG)
					out.lanes[i] = graph.unary(Op::Negate, out.lanes[i]);
			}
		}
		return true;
	}

	void unknown()
	{
		temps.clear();
		graph.branch();
		if (in_switch)
			graph.ambiguous_switch();
	}

public:
	Reader(Graph &graph, const ShaderBindings &bindings) : graph(graph), bindings(bindings) {}

	void instruction(uint32_t token, const uint8_t *p, const uint8_t *end) override
	{
		if (++instructions > MaxInstructions || graph.limited())
			return;
		const auto op = DECODE_D3D10_SB_OPCODE_TYPE(token);
		Operand dst, a, b, c;
		switch (op) {
		case D3D10_SB_OPCODE_RET: return;
		case D3D10_SB_OPCODE_SWITCH:
			graph.branch();
			if (in_switch || cases || !operand(p, end, a) || DECODE_D3D10_SB_OPERAND_TYPE(a.token) != D3D10_SB_OPERAND_TYPE_INPUT)
				graph.ambiguous_switch();
			in_switch = true;
			return;
		case D3D10_SB_OPCODE_CASE:
			current = operand(p, end, a) ? graph.bits(a.lanes[0]) : std::nullopt;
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
			if (operand(p, end, a) && DECODE_D3D10_SB_INSTRUCTION_TEST_BOOLEAN(token) == D3D10_SB_INSTRUCTION_TEST_NONZERO)
				graph.discard(a.lanes[0]);
			return;
		case D3D10_SB_OPCODE_IF: case D3D10_SB_OPCODE_ELSE: case D3D10_SB_OPCODE_ENDIF:
			unknown();
			return;
		default: break;
		}
		const bool unary = op == D3D10_SB_OPCODE_MOV || op == D3D10_SB_OPCODE_ROUND_NE ||
			op == D3D10_SB_OPCODE_ROUND_NI || op == D3D10_SB_OPCODE_FRC ||
			op == D3D10_SB_OPCODE_UTOF || op == D3D10_SB_OPCODE_FTOI;
		if (!operand(p, end, dst) || !operand(p, end, a) || (!unary && !operand(p, end, b)) ||
			((op == D3D10_SB_OPCODE_MAD || op == D3D10_SB_OPCODE_MOVC) && !operand(p, end, c)))
			return unknown();
		if (token & D3D10_SB_INSTRUCTION_SATURATE_MASK)
			return unknown();
		const bool texture = op == D3D10_SB_OPCODE_LD || op == D3D10_SB_OPCODE_SAMPLE ||
			op == D3D10_SB_OPCODE_SAMPLE_L || op == D3D10_SB_OPCODE_RESINFO;
		Vector raw{};
		if (texture) {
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
			raw = graph.texture(read, b.index, a.lanes[0], a.lanes[1]);
		}
		for (unsigned i = 0; i < 4; ++i) {
			if (!(dst.token & (16u << i)))
				continue;
			Id x = a.lanes[i], y = b.lanes[i], result;
			switch (op) {
			case D3D10_SB_OPCODE_MOV: result = x; break;
			case D3D10_SB_OPCODE_UTOF: result = graph.unary(Op::UIntToFloat, x); break;
			case D3D10_SB_OPCODE_FTOI: result = graph.unary(Op::FloatToInt, x); break;
			case D3D10_SB_OPCODE_ROUND_NE: result = graph.unary(Op::Round, x); break;
			case D3D10_SB_OPCODE_ROUND_NI: result = graph.unary(Op::Floor, x); break;
			case D3D10_SB_OPCODE_FRC: result = graph.unary(Op::Fraction, x); break;
			case D3D10_SB_OPCODE_IEQ: result = graph.binary(Op::Equal, x, y); break;
			case D3D10_SB_OPCODE_OR: result = graph.binary(Op::Or, x, y); break;
			case D3D10_SB_OPCODE_GE: result = graph.binary(Op::GreaterEqual, x, y); break;
			case D3D10_SB_OPCODE_MOVC:
				result = graph.binary(Op::Select, x, graph.binary(Op::Alternatives, y, c.lanes[i]));
				break;
			case D3D10_SB_OPCODE_ADD: result = graph.binary(Op::Add, x, y); break;
			case D3D10_SB_OPCODE_MUL: result = graph.binary(Op::Mul, x, y); break;
			case D3D10_SB_OPCODE_DIV: result = graph.binary(Op::Div, x, y); break;
			case D3D10_SB_OPCODE_LT: result = graph.binary(Op::Less, x, y); break;
			case D3D10_SB_OPCODE_MAD: result = graph.binary(Op::Add, graph.binary(Op::Mul, x, y), c.lanes[i]); break;
			default:
				if (!texture)
					return unknown();
				result = raw[b.component(i)];
			}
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
