#include "Semantics.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace ShaderFingerprint::IR {

void read_spirv(std::span<const uint32_t> code, uint32_t entry, const std::unordered_set<uint32_t> &precise, Features &f)
{
	struct Decoration {
		uint32_t component = 0, offset = UINT32_MAX;
		uint32_t location = UINT32_MAX, builtin = UINT32_MAX, binding = UINT32_MAX, space = 0;
	};
	struct Value {
		Vector lanes{};
		uint32_t width = 1;
		uint32_t texture = UINT32_MAX;
	};
	if (f.operations.size() > MaxInstructions)
		return;
	Graph graph(f);
	std::unordered_map<uint32_t, Decoration> decorations;
	std::map<std::pair<uint32_t, uint32_t>, Decoration> members;
	std::unordered_map<uint32_t, uint32_t> types, strides, elements;
	std::unordered_set<uint32_t> scalar32;
	std::unordered_map<uint32_t, std::vector<uint32_t>> structs;
	std::unordered_map<uint32_t, Value> values;
	std::unordered_map<uint32_t, uint32_t> widths;
	Labels labels;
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
		if ((op == 71 && w.size() == 4) || (op == 72 && w.size() == 5)) {
			auto &d = op == 71 ? decorations[w[1]] : members[{w[1], w[2]}];
			switch (w[w.size() - 2]) {
			case 6: strides[w[1]] = w.back(); break;
			case 31: d.component = w.back(); break;
			case 35: d.offset = w.back(); break;
			case 30: d.location = w.back(); break;
			case 11: d.builtin = w.back(); break;
			case 33: d.binding = w[3]; break;
			case 34: d.space = w[3]; break;
			}
		} else if (op == 32 && w.size() == 4) // OpTypePointer
			types[w[1]] = w[3];
		else if (op == 30 && w.size() >= 2)
			structs[w[1]].assign(w.begin() + 2, w.end());
		else if (op == 59 && w.size() >= 4)
			types[w[2]] = types[w[1]];
		else if ((op == 21 || op == 22) && w.size() >= 3 && w[2] == 32)
			scalar32.insert(w[1]);
		else if (op == 28 && w.size() == 4)
			elements[w[1]] = w[2];
		else if ((op == 65 || op == 66) && w.size() >= 5 && w.size() <= 7) {
			auto member = graph.bits(values[w[4]].lanes[0]);
			auto type = types[w[3]];
			auto structure = structs.find(type);
			if (!member || structure == structs.end() || *member >= structure->second.size())
				continue;
			auto field = members.find({type, *member});
			if (field == members.end())
				continue;
			auto d = field->second;
			auto member_type = structure->second[*member];
			size_t next = 5;
			if (next < w.size() && strides.contains(member_type)) {
				const auto index = graph.bits(values[w[next++]].lanes[0]);
				const auto stride = strides.at(member_type);
				if (!index || !stride || d.offset == UINT32_MAX || *index > (UINT32_MAX - d.offset) / stride)
					continue;
				d.offset += *index * stride;
				member_type = elements[member_type];
			}
			if (next < w.size()) {
				const auto lane = graph.bits(values[w[next]].lanes[0]);
				if (next + 1 != w.size() || !lane || !widths.contains(member_type) ||
					*lane >= widths.at(member_type) || !scalar32.contains(elements[member_type]) ||
					d.offset > UINT32_MAX - 4 * *lane || d.offset == UINT32_MAX)
					continue;
				d.offset += 4 * *lane;
			}
			const auto &base = decorations[w[3]];
			if (d.offset != UINT32_MAX && !std::ranges::any_of(f.uses, [&](const auto &u) {
					return u.kind == Kind::Constants && u.space == base.space && u.binding == base.binding;
				}))
				continue;
			decorations[w[2]] = d;
		} else if (op == 23 && w.size() == 4 && w[3] <= 4) {
			widths[w[1]] = w[3];
			elements[w[1]] = w[2];
		} else if (op == 248 && w.size() == 2)
			block = w[1];
		else if (op == 250 && w.size() >= 4) {
			// A terminating block leaves only the other path able to write outputs.
			auto tail = words.subspan(w.size());
			if (tail.size() < 5 || tail[0] != (2u << 16 | 248) || tail[1] != w[2] ||
				(tail[2] != (1u << 16 | 252) && tail[2] != (1u << 16 | 4416)) ||
				tail[3] != (2u << 16 | 248) || tail[4] != w[3])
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
				graph.output(slot, d.component + i, v.lanes[i]);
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
				if (d.offset != UINT32_MAX && d.offset <= UINT32_MAX - 16) {
					for (unsigned i = 0; i < v.width; ++i)
						out[i] = graph.buffer(d.offset + 4 * i);
				} else if (d.binding != UINT32_MAX) {
					for (auto &u : f.uses)
						if (u.kind == Kind::Texture && u.binding == d.binding && u.space == d.space)
							v.texture = u.slot;
				} else {
					auto location = d.builtin == 42 ? Graph::VertexIndex : d.builtin == 43 ? Graph::InstanceIndex :
						d.builtin == 15 ? Graph::Position : d.location < 32 ? d.location : UINT32_MAX;
					for (unsigned i = 0; i < v.width; ++i)
						out[i] = graph.input(location, d.component + i);
				}
			} else if (op == 86 || op == 100)
				v.texture = values[w[3]].texture;
			else if (op == 103 && w.size() == 5)
				out = graph.texture(Op::Size, values[w[3]].texture, values[w[4]].lanes[0], 0);
			else if ((op == 87 || op == 88 || op == 95) && w.size() >= 5) {
				auto slot = values[w[3]].texture;
				auto coord = values[w[4]].lanes;
				if (op == 95) {
					const auto mip = w.size() == 7 && w[5] == 2 ? values[w[6]].lanes[0] : 0;
					if (values[w[4]].width == 1)
						graph.load(slot, coord[0], mip);
					else if (values[w[4]].width == 2)
						graph.texel_address(coord[0], coord[1], mip);
				}
				const bool zero_offset = w.size() == 7 && w[5] == 8 && f.textures.reads_complete &&
					!f.textures.keys[TextureAccess::Offset] && !(f.textures.unknown & (1u << TextureAccess::Offset));
				const bool simple = op == 87 && (w.size() == 5 || (w.size() == 6 && !w[5]) || zero_offset);
				out = graph.texture(op == 95 ? Op::Load : Op::Sample, slot, coord[0], coord[1], op == 95 || simple);
			} else if (op == 79 && w.size() == 5 + v.width) {
				auto &a = values[w[3]], &b = values[w[4]];
				for (unsigned i = 0; i < v.width; ++i) {
					auto j = w[5 + i];
					out[i] = j < a.width ? a.lanes[j] : j - a.width < b.width ? b.lanes[j - a.width] : 0;
				}
			} else if (op == 82 && w.size() == 6 && w[5] < v.width) {
				out = values[w[4]].lanes;
				out[w[5]] = values[w[3]].lanes[0];
			} else if (op == 81 && w.size() == 5 && w[4] < 4)
				out[0] = values[w[3]].lanes[w[4]];
			else if (op == 245) { // OpPhi
				for (unsigned lane = 0; lane < v.width; ++lane) {
					Phi phi(labels);
					for (size_t i = 3; i + 1 < w.size(); i += 2)
						phi.incoming(graph, w[i + 1], values[w[i]].lanes[lane]);
					out[lane] = phi.finish(graph);
				}
			} else if (op == 169 && w.size() == 6) {
				const auto &condition = values[w[3]];
				for (unsigned i = 0; i < v.width; ++i)
					out[i] = graph.binary(Op::Select, condition.lanes[condition.width == 1 ? 0 : i],
						graph.binary(Op::Alternatives, values[w[4]].lanes[i], values[w[5]].lanes[i]));
			} else if ((op == 110 || op == 112 || op == 127) && w.size() == 4) {
				const auto cast = op == 110 ? Op::FloatToInt : op == 112 ? Op::UIntToFloat : Op::Negate;
				for (unsigned i = 0; i < v.width; ++i)
					out[i] = graph.unary(cast, values[w[3]].lanes[i]);
			} else if (op == 12 && w.size() == 6) {
				Op unary;
				switch (w[4]) {
				case 2: unary = Op::Round; break;
				case 4: unary = Op::Absolute; break;
				case 8: unary = Op::Floor; break;
				case 10: unary = Op::Fraction; break;
				case 29: case 30: case 31: case 32: unary = Op::Dependency; break;
				default: continue;
				}
				for (unsigned i = 0; i < v.width; ++i)
					out[i] = graph.unary(unary, values[w[5]].lanes[i]);
			} else if (op == 12 && w.size() == 7 && w[4] == 48) { // Step
				for (unsigned i = 0; i < v.width; ++i)
					out[i] = graph.binary(Op::Step, values[w[6]].lanes[i], values[w[5]].lanes[i]);
			} else if (op == 12 && w.size() == 8 && w[4] == 46) { // FMix
				for (unsigned i = 0; i < v.width; ++i) {
					const auto a = values[w[5]].lanes[i], b = values[w[6]].lanes[i];
					out[i] = graph.binary(Op::Add, a, graph.binary(Op::Mul, values[w[7]].lanes[i],
						graph.binary(Op::Sub, b, a)));
				}
			} else if (op == 12 && w.size() == 8 && w[4] == 43) {
				for (unsigned i = 0; i < v.width; ++i)
					if (graph.bits(values[w[6]].lanes[i]) == 0 && graph.bits(values[w[7]].lanes[i]) == 0x3f800000)
						out[i] = graph.unary(Op::Saturate, values[w[5]].lanes[i]);
			} else if (op == 12 && w.size() == 8 && w[4] == 50) {
				const auto mul = precise.contains(w[2]) ? Op::PreciseMul : Op::Mul;
				for (unsigned i = 0; i < v.width; ++i)
					out[i] = graph.binary(Op::Add, graph.binary(mul,
						values[w[5]].lanes[i], values[w[6]].lanes[i]), values[w[7]].lanes[i]);
			} else if (w.size() == 5) {
				Op operation;
				switch (op) {
				case 128: operation = Op::IntegerAdd; break;
				case 140: operation = Op::Remainder; break;
				case 170: operation = Op::Equal; break;
				case 171: operation = Op::NotEqual; break;
				case 190: operation = Op::GreaterEqual; break;
				case 197: operation = Op::Or; break;
				case 129: operation = Op::Add; break;
				case 131: operation = Op::Sub; break;
				case 133: case 142: operation = precise.contains(w[2]) ? Op::PreciseMul : Op::Mul; break;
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
