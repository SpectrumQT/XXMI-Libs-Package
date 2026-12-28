#include "Semantics.h"

#include <algorithm>
#include <unordered_map>

namespace ShaderFingerprint::IR {

void read_spirv(std::span<const uint32_t> code, uint32_t entry, Features &f)
{
	struct Decoration {
		uint32_t location = UINT32_MAX, builtin = UINT32_MAX, binding = UINT32_MAX, space = 0;
	};
	struct Value {
		Vector lanes{};
		uint32_t width = 1;
		uint32_t texture = UINT32_MAX;
	};
	if (f.operations.size() > MaxInstructions)
		return;
	Graph graph;
	std::unordered_map<uint32_t, Decoration> decorations;
	std::unordered_map<uint32_t, Value> values;
	std::unordered_map<uint32_t, uint32_t> widths;
	Labels labels;
	const bool position = f.stage == Stage::Pixel && std::ranges::any_of(f.inputs,
		[](auto &field) { return field.semantic == "sv_position"; });
	std::unordered_map<uint32_t, Id> guards;
	uint32_t function = 0, block = 0;
	// The module scan in AnalyzeSpirv has already checked instruction lengths.
	for (auto words = code.subspan(5); !words.empty(); words = words.subspan(words[0] >> 16)) {
		auto w = words.first(words[0] >> 16);
		auto op = w[0] & 0xffff;
		if (op == 54 && w.size() >= 3)
			function = w[2];
		if (op == 56)
			function = 0;
		if (function && function != entry)
			continue;
		if (graph.limited() || values.size() > 32768 || decorations.size() > 32768)
			return;
		if (op == 71 && w.size() == 4) { // OpDecorate
			auto &d = decorations[w[1]];
			switch (w[2]) {
			case 30: d.location = w[3]; break;
			case 11: d.builtin = w[3]; break;
			case 33: d.binding = w[3]; break;
			case 34: d.space = w[3]; break;
			}
		} else if (op == 23 && w.size() == 4 && w[3] <= 4)
			widths[w[1]] = w[3];
		else if (op == 248 && w.size() == 2)
			block = w[1];
		else if (op == 250 && w.size() >= 4) {
			graph.branch();
			guards[w[2]] = values[w[1]].lanes[0];
		} else if (op == 251 && w.size() >= 3) {
			graph.branch();
			if (!labels.empty() || !graph.is_input(values[w[1]].lanes[0]))
				graph.ambiguous_switch();
			labels.emplace(w[2], default_case);
			for (size_t i = 3; i + 1 < w.size(); i += 2)
				if (!labels.emplace(w[i + 1], w[i]).second)
					graph.ambiguous_switch();
		} else if (op == 252 || op == 4416)
			graph.discard(guards[block]);
		else if (op == 62 && w.size() >= 3) { // OpStore
			auto &d = decorations[w[1]];
			if (d.builtin != 0 && d.location >= 32)
				continue;
			uint32_t slot = d.builtin == 0 ? 0 : d.location + (f.stage == Stage::Vertex);
			auto &v = values[w[2]];
			for (unsigned i = 0; i < v.width; ++i)
				graph.output(slot, i, v.lanes[i]);
		} else if (w.size() >= 4) {
			Value v;
			if (auto it = widths.find(w[1]); it != widths.end())
				v.width = it->second;
			auto &out = v.lanes;
			if (op == 43 && w.size() == 4)
				out[0] = graph.constant(w[3]);
			else if (op == 44 || op == 80) { // Composite constant or construction
				unsigned lane = 0;
				for (auto id : w.subspan(3)) {
					auto &part = values[id];
					for (unsigned i = 0; i < part.width && lane < v.width; ++i)
						out[lane++] = part.lanes[i];
				}
			} else if (op == 61) { // OpLoad
				auto &d = decorations[w[3]];
				if (d.binding != UINT32_MAX) {
					for (auto &u : f.uses)
						if (u.kind == Kind::Texture && u.binding == d.binding && u.space == d.space)
							v.texture = u.slot;
				} else {
					auto location = d.builtin == 42 || d.builtin == 15 ? 0 :
						d.location < 32 ? d.location + position : UINT32_MAX;
					for (unsigned i = 0; i < v.width; ++i)
						out[i] = graph.input(location, i);
				}
			} else if (op == 86 || op == 100)
				v.texture = values[w[3]].texture;
			else if ((op == 87 || op == 88 || op == 95) && w.size() >= 5) {
				auto slot = values[w[3]].texture;
				auto coord = values[w[4]].lanes;
				if (op == 95)
					graph.load(slot, coord[0], w.size() == 7 && w[5] == 2 ? values[w[6]].lanes[0] : 0);
				out = graph.texture(op == 95 ? Op::Load : Op::Sample, slot, coord[0], coord[1]);
			} else if (op == 79 && w.size() == 5 + v.width) {
				auto &a = values[w[3]], &b = values[w[4]];
				for (unsigned i = 0; i < v.width; ++i) {
					auto j = w[5 + i];
					out[i] = j < a.width ? a.lanes[j] : j - a.width < b.width ? b.lanes[j - a.width] : 0;
				}
			} else if (op == 81 && w.size() == 5 && w[4] < 4)
				out[0] = values[w[3]].lanes[w[4]];
			else if (op == 245) { // OpPhi
				for (unsigned lane = 0; lane < v.width; ++lane) {
					Phi phi(labels);
					for (size_t i = 3; i + 1 < w.size(); i += 2)
						phi.incoming(graph, w[i + 1], values[w[i]].lanes[lane]);
					out[lane] = phi.finish(graph);
				}
			} else if (op == 12 && w.size() == 8 && w[4] == 50) {
				for (unsigned i = 0; i < v.width; ++i)
					out[i] = graph.binary(Op::Add, graph.binary(Op::Mul,
						values[w[5]].lanes[i], values[w[6]].lanes[i]), values[w[7]].lanes[i]);
			} else if (w.size() == 5) {
				Op operation;
				switch (op) {
				case 129: operation = Op::Add; break;
				case 131: operation = Op::Sub; break;
				case 133: case 142: operation = Op::Mul; break;
				case 136: operation = Op::Div; break;
				case 184: operation = Op::Less; break;
				default: continue;
				}
				for (unsigned i = 0; i < v.width; ++i)
					out[i] = graph.binary(operation, values[w[3]].lanes[i], values[w[4]].lanes[op == 142 ? 0 : i]);
			} else
				continue;
			values[w[2]] = v;
		}
	}
	graph.finish(f);
}
}
