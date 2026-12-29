#include "Semantics.h"
#include "../DirectX11/dx12/DxilMetadata.h"

#include <unordered_map>

namespace ShaderFingerprint::IR {
namespace {
class Reader final : public DxilInstructionSink {
	Graph &graph;
	const DxilSignature &signature;
	const Dx12DxilResources &bindings;
	std::unordered_map<uint64_t, Vector> values;
	Labels labels;
	uint64_t switch_block = 0, default_block = 0;
	std::unordered_map<uint64_t, Id> guards;
	uint64_t block = 0;
	enum class Guard { None, Discard, Exit };
	Guard pending = Guard::None;
	size_t instructions = 0;

	Id value(uint64_t id, unsigned lane = 0) const
	{
		auto it = values.find(id);
		return it == values.end() ? 0 : it->second[lane];
	}

public:
	Reader(Graph &graph, const DxilSignature &signature, const Dx12DxilResources &bindings)
		: graph(graph), signature(signature), bindings(bindings) {}

	void literal(uint64_t id, uint32_t bits) override
	{
		if (!graph.limited())
			values[id] = {graph.constant(bits)};
	}

	void instruction(uint64_t result, std::span<const uint64_t> r, DxilNumber type) override
	{
		if (++instructions > MaxInstructions || graph.limited())
			return;
		auto operand = [&](uint64_t delta, unsigned lane = 0) {
			return delta && delta <= result ? value(result - delta, lane) : 0;
		};
		if (pending != Guard::None) {
			const bool exit = pending == Guard::Exit && r[0] == 11 && r.size() == 2 && r[1] == block + 1;
			pending = Guard::None;
			if (exit) {
				++block;
				return;
			}
			graph.branch();
		}
		switch (r[0]) {
		case 2: // BINOP
			if (type == DxilNumber::Integer && r.size() >= 4 && r[3] == 0)
				values[result] = {graph.binary(Op::IntegerAdd, operand(r[1]), operand(r[2]))};
			else if (type == DxilNumber::Floating && (r.size() == 4 || r.size() == 5)) {
				Op op = r[3] == 0 ? Op::Add : r[3] == 1 ? Op::Sub :
					r[3] == 2 ? Op::Mul : r[3] == 4 ? Op::Div : Op::Unknown;
				constexpr uint64_t unsafe_algebra = 1;
				if (op == Op::Mul && (r.size() == 4 || !(r[4] & unsafe_algebra)))
					op = Op::PreciseMul;
				values[result] = {graph.binary(op, operand(r[1]), operand(r[2]))};
			}
			break;
		case 3: // CAST
			if (r.size() == 4 && (r[3] == 4 || r[3] == 5))
				values[result] = {graph.unary(r[3] == 4 ? Op::FloatToInt : Op::UIntToFloat, operand(r[1]))};
			break;
		case 29: // VSELECT
			if (r.size() == 4)
				values[result] = {graph.binary(Op::Select, operand(r[3]),
					graph.binary(Op::Alternatives, operand(r[1]), operand(r[2])))};
			break;
		case 26: // EXTRACTVAL
			if (r.size() == 3 && r[2] < 4)
				values[result] = {operand(r[1], unsigned(r[2]))};
			break;
		case 28: // FCMP
			if (r.size() >= 4 && (r[3] == 4 || r[3] == 3))
				values[result] = {graph.binary(r[3] == 4 ? Op::Less : Op::GreaterEqual, operand(r[1]), operand(r[2]))};
			break;
		case 11: // BR
			if (r.size() == 4)
				guards[r[1]] = operand(r[3]);
			// Only skip a diamond whose true block contains exactly discard(true) and a direct rejoin.
			if (r.size() == 4 && r[1] == block + 1 && r[2] == block + 2)
				pending = Guard::Discard;
			else
				graph.branch();
			++block;
			break;
		case 12: // SWITCH has absolute case IDs.
			graph.branch();
			if (r.size() < 4 || !labels.empty() || !graph.is_input(operand(r[2])))
				graph.ambiguous_switch();
			switch_block = block;
			if (r.size() >= 4)
				default_block = r[3];
			for (size_t i = 4; i + 1 < r.size(); i += 2) {
				auto label = graph.bits(value(r[i]));
				if (!label || !labels.emplace(r[i + 1], *label).second)
					graph.ambiguous_switch();
			}
			++block;
			break;
		case 16: { // PHI uses signed relative values, including forward references.
			// A direct default edge enters the PHI from the switch itself.
			if (!labels.empty()) {
				auto predecessor = default_block == block ? switch_block : default_block;
				auto [it, inserted] = labels.emplace(predecessor, default_case);
				if (!inserted && it->second != default_case)
					graph.ambiguous_switch();
			}
			Phi phi(labels);
			for (size_t i = 2; i + 1 < r.size(); i += 2)
				phi.incoming(graph, r[i + 1], (r[i] & 1) ? 0 : operand(r[i] >> 1));
			values[result] = {phi.finish(graph)};
			break;
		}
		}
	}

	void intrinsic(uint64_t result, uint32_t op, std::span<const uint64_t> args, UINT texture) override
	{
		if (++instructions > MaxInstructions || graph.limited())
			return;
		auto arg = [&](size_t i) {
			return i < args.size() && args[i] && args[i] <= result ? value(result - args[i]) : 0;
		};
		auto number = [&](size_t i) { return graph.bits(arg(i)).value_or(UINT_MAX); };
		if (pending != Guard::None) {
			if (pending == Guard::Discard && op == 82 && graph.bits(arg(1)).value_or(0))
				pending = Guard::Exit;
			else {
				graph.branch();
				pending = Guard::None;
			}
		}
		if (op == 4 || op == 5) {
			const auto &elements = op == 4 ? signature.inputs : signature.outputs;
			auto it = elements.find(number(1));
			const auto row = number(2), col = number(3);
			if (it == elements.end() || row >= it->second.rows || col >= it->second.width) {
				if (op == 5)
					graph.branch();
				return;
			}
			auto slot = it->second.start + row;
			if (op == 4)
				values[result] = {graph.input(slot, it->second.column + col)};
			else {
				for (UINT target = 0; target < bindings.target_ids.size(); ++target)
					if (bindings.target_ids[target] == it->first)
						slot = target;
				graph.output(slot, it->second.column + col, arg(4));
			}
		} else if (op == 91 || op == 92)
			values[result] = {graph.input(op == 91 ? Graph::Coverage : Graph::InnerCoverage, 0)};
		else if (op == 59 && number(2) < 4096) {
			auto &row = values[result];
			for (unsigned c = 0; c < 4; ++c)
				row[c] = graph.buffer(number(2) * 16 + c * 4);
		} else if (op == 6 || op == 7 || op == 22 || op == 26 || op == 27) {
			const auto unary = op == 6 ? Op::Absolute : op == 7 ? Op::Saturate :
				op == 22 ? Op::Fraction : op == 26 ? Op::Round : Op::Floor;
			values[result] = {graph.unary(unary, arg(1))};
		} else if (op == 21 || (op >= 23 && op <= 25))
			values[result] = {graph.unary(Op::Dependency, arg(1))};
		else if (op == 72 && texture < 128)
			values[result] = graph.texture(Op::Size, texture, arg(2), 0);
		else if (op >= 60 && op <= 66 && texture < 128) {
			if (op == 66) {
				const auto dim = bindings.srv_dimensions[texture];
				if (dim == D3D_SRV_DIMENSION_TEXTURE1D)
					graph.load(texture, arg(3), arg(2));
				else if (dim == D3D_SRV_DIMENSION_TEXTURE2D)
					graph.texel_address(arg(3), arg(4), arg(2));
			}
			const auto dim = bindings.srv_dimensions[texture];
			values[result] = graph.texture(op == 66 ? Op::Load : Op::Sample, texture, arg(3),
				dim == D3D_SRV_DIMENSION_TEXTURE1D ? 0 : arg(4), op == 60 || op == 66);
		} else if (op == 46)
			values[result] = {graph.binary(Op::Add, graph.binary(Op::Mul, arg(1), arg(2)), arg(3))};
		else if (op == 82)
			graph.discard(graph.bits(arg(1)).value_or(0) ? guards[block] : arg(1));
	}
};
}

bool read_dxil(std::span<const uint8_t> program, Features &features, const DxilSignature &signature,
	const Dx12DxilResources &bindings, DxilTextureAccess &textures, Graph &graph)
{
	Reader reader(graph, signature, bindings);
	return Dx12ReadDxilOperations(program, features.operations, features.access, bindings, textures,
		features.stage == Stage::Vertex || features.stage == Stage::Pixel ? &reader : nullptr);
}
}
