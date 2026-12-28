#include "Semantics.h"
#include "../DirectX11/dx12/DxilMetadata.h"

#include <unordered_map>

namespace ShaderFingerprint::IR {
namespace {
class Reader final : public DxilInstructionSink {
	Graph &graph;
	std::unordered_map<uint64_t, Vector> values;
	Labels labels;
	std::unordered_map<uint64_t, Id> guards;
	uint64_t block = 0;
	size_t instructions = 0;

	Id value(uint64_t id, unsigned lane = 0) const
	{
		auto it = values.find(id);
		return it == values.end() ? 0 : it->second[lane];
	}

public:
	explicit Reader(Graph &graph) : graph(graph) {}

	void literal(uint64_t id, uint32_t bits) override
	{
		if (!graph.limited())
			values[id] = {graph.constant(bits)};
	}

	void instruction(uint64_t result, std::span<const uint64_t> r) override
	{
		if (++instructions > MaxInstructions || graph.limited())
			return;
		auto operand = [&](uint64_t delta, unsigned lane = 0) {
			return delta && delta <= result ? value(result - delta, lane) : 0;
		};
		switch (r[0]) {
		case 2: // BINOP
			if (r.size() == 4 || r.size() == 5) {
				Op op = r[3] == 0 ? Op::Add : r[3] == 1 ? Op::Sub :
					r[3] == 2 ? Op::Mul : r[3] == 4 ? Op::Div : Op::Unknown;
				values[result] = {graph.binary(op, operand(r[1]), operand(r[2]))};
			}
			break;
		case 26: // EXTRACTVAL
			if (r.size() == 3 && r[2] < 4)
				values[result] = {operand(r[1], unsigned(r[2]))};
			break;
		case 28: // FCMP OLT
			if (r.size() >= 4 && r[3] == 4)
				values[result] = {graph.binary(Op::Less, operand(r[1]), operand(r[2]))};
			break;
		case 11: // BR
			graph.branch();
			if (r.size() == 4)
				guards[r[1]] = operand(r[3]);
			++block;
			break;
		case 12: // SWITCH has absolute case IDs.
			graph.branch();
			if (r.size() < 4 || !labels.empty() || !graph.is_input(operand(r[2])))
				graph.ambiguous_switch();
			// A default edge straight to the merge uses the switch block as its predecessor.
			labels.emplace(block, default_case);
			for (size_t i = 4; i + 1 < r.size(); i += 2) {
				auto label = graph.bits(value(r[i]));
				if (!label || !labels.emplace(r[i + 1], *label).second)
					graph.ambiguous_switch();
			}
			++block;
			break;
		case 16: { // PHI uses signed relative values, including forward references.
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
		if (op == 4 && number(2) == 0)
			values[result] = {graph.input(number(1), number(3))};
		else if (op == 5 && number(2) == 0)
			graph.output(number(1), number(3), arg(4));
		else if (op >= 60 && op <= 66 && texture < 128) {
			if (op == 66)
				graph.load(texture, arg(3), arg(2));
			values[result] = graph.texture(op == 66 ? Op::Load : Op::Sample, texture, arg(3), arg(4));
		} else if (op == 46)
			values[result] = {graph.binary(Op::Add, graph.binary(Op::Mul, arg(1), arg(2)), arg(3))};
		else if (op == 82)
			graph.discard(graph.bits(arg(1)).value_or(0) ? guards[block] : arg(1));
	}
};
}

bool read_dxil(std::span<const uint8_t> program, Features &features, std::array<uint32_t, 128> &reads, Graph &graph)
{
	Reader reader(graph);
	return Dx12ReadDxilOperations(program, features.operations, features.access, reads,
		features.stage == Stage::Vertex || features.stage == Stage::Pixel ? &reader : nullptr);
}
}
