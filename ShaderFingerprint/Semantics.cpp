#include "Semantics.h"
#include "Fnv.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace ShaderFingerprint::IR {
namespace {
uint64_t digest(std::initializer_list<uint64_t> words)
{
	return fnv_64_buf(words.begin(), words.size() * sizeof(uint64_t));
}
}

Id Graph::node(Op op, uint32_t value, Id left, Id right, uint64_t key)
{
	if (limited())
		return 0;
	if (nodes.empty())
		nodes.emplace_back();
	// A known dependency can still reach an output when its exact expression is unavailable.
	if (op == Op::Dependency || (left && !nodes[left].key) || (right && !nodes[right].key))
		key = 0;
	nodes.push_back({op, value, left, right, key});
	return uint32_t(nodes.size() - 1);
}

Id Graph::constant(uint32_t bits)
{
	return node(Op::Constant, bits, 0, 0, digest({uint64_t(Op::Constant), bits}));
}

std::optional<uint32_t> Graph::bits(Id id) const
{
	if (id && nodes[id].op == Op::Constant)
		return nodes[id].value;
	return {};
}

Graph::Graph(const Features &features)
{
	for (uint32_t i = 0; i < inputs.size(); ++i)
		inputs[i] = i;
	if (features.format == Format::SPIRV)
		return;
	const VaryingLocations varying(features.inputs);
	for (const auto &field : features.inputs) {
		if (field.location >= 32)
			continue;
		uint32_t slot = field.semantic == "sv_position" ? Position :
			field.semantic == "sv_vertexid" ? VertexIndex :
			field.semantic == "sv_instanceid" ? InstanceIndex :
			field.semantic.starts_with("sv_") ? SystemRegisterBase + field.location : varying(field.location);
		for (unsigned i = 0; i < 4; ++i)
			if (field.mask & (1u << i))
				inputs[field.location * 4 + i] = slot * 4 + i;
	}
}

Id Graph::buffer(uint32_t offset)
{
	return node(Op::Buffer, offset, 0, 0, digest({uint64_t(Op::Buffer), offset}));
}

Id Graph::input(uint32_t location, unsigned component)
{
	if (location > InnerCoverage || component >= 4)
		return 0;
	const uint32_t lane = location < 32 ? inputs[location * 4 + component] : location * 4 + component;
	return node(Op::Input, lane, 0, 0, digest({uint64_t(Op::Input), lane}));
}

Id Graph::unary(Op op, Id value)
{
	if (op == Op::Step) {
		if (!value || nodes[value].op != Op::GreaterEqual)
			return 0;
		return binary(Op::Step, nodes[value].left, nodes[value].right);
	}
	return value ? node(op, 0, value, 0, digest({uint64_t(op), nodes[value].key})) : 0;
}

void Graph::texel_address(Id x, Id y, Id mip)
{
	if (!x || !y || !mip || !nodes[x].key || !nodes[y].key || !nodes[mip].key)
		known_addresses = false;
	else if (known_addresses) {
		const auto address = digest({nodes[x].key, nodes[y].key, nodes[mip].key});
		texel_addresses = fnv_64_buf(&address, sizeof(address), texel_addresses);
	}
}

Id Graph::binary(Op op, Id a, Id b)
{
	if (!a || !b || op == Op::Unknown)
		return 0;
	if (op == Op::Sub) {
		b = bits(b) ? constant(nodes[b].value ^ 0x80000000u) : unary(Op::Negate, b);
		if (!b)
			return 0;
		op = Op::Add;
	}
	if (op == Op::Select && nodes[a].op == Op::Less && nodes[b].op == Op::Alternatives &&
		bits(nodes[b].left) == 0 && bits(nodes[b].right) == 0x3f800000)
		return binary(Op::Step, nodes[a].left, nodes[a].right);
	if (op == Op::Mul) {
		if (bits(a) && !bits(b))
			std::swap(a, b);
		if (nodes[a].op == Op::Negate && nodes[nodes[a].left].op == Op::Buffer && bits(b))
			return unary(Op::Negate, binary(Op::Mul, nodes[a].left, b));
		if (bits(b)) {
			// Only combine exactly representable constant factors. Compilers may fold either scale first.
			Id factor = a, other = 0;
			if (nodes[a].op == Op::Mul) {
				factor = nodes[a].left;
				other = nodes[a].right;
				if (!bits(factor))
					std::swap(factor, other);
			}
			if (bits(factor)) {
				const auto x = std::bit_cast<float>(*bits(factor)), y = std::bit_cast<float>(*bits(b));
				const auto power = [](float v) {
					return std::isnormal(v) && !(std::bit_cast<uint32_t>(v) & 0x7fffff);
				};
				const auto product = x * y;
				if ((!other || power(x) || power(y)) && std::isfinite(product) && double(x) * y == product) {
					b = constant(std::bit_cast<uint32_t>(product));
					if (!other || !b)
						return b;
					a = other;
				}
			}
		}
	}
	if (op == Op::Add) {
		if (bits(a) == 0)
			return b;
		if (bits(b) == 0)
			return a;
	}
	if ((op == Op::Add || op == Op::Mul || op == Op::PreciseMul || op == Op::Merge) && nodes[a].key > nodes[b].key)
		std::swap(a, b);
	// Keep the product opaque to reassociation by a later, non-precise instruction.
	if (op == Op::PreciseMul)
		return node(op, 0, a, b, digest({uint64_t(Op::Mul), nodes[a].key, nodes[b].key}));
	if (op == Op::Mul && (nodes[a].op == Op::Mul) != (nodes[b].op == Op::Mul)) {
		const auto &pair = nodes[nodes[a].op == Op::Mul ? a : b];
		uint64_t factors[] = {nodes[pair.left].key, nodes[pair.right].key, nodes[nodes[a].op == Op::Mul ? b : a].key};
		std::ranges::sort(factors);
		return node(op, 0, a, b, digest({uint64_t(op), factors[0], factors[1], factors[2]}));
	}
	return node(op, 0, a, b, digest({uint64_t(op), nodes[a].key, nodes[b].key}));
}

Id Graph::merge(Id a, Id b)
{
	if (!a || !b)
		return 0;
	if (nodes[a].key && nodes[a].key == nodes[b].key)
		return a;
	if (nodes[a].op == Op::Merge || nodes[b].op == Op::Merge)
		return 0;
	return binary(Op::Merge, a, b);
}

void Phi::incoming(Graph &graph, uint64_t block, Id value)
{
	if (labels.empty()) {
		joined = joined ? graph.merge(*joined, value) : value;
		return;
	}
	auto label = labels.find(block);
	if (label != labels.end())
		if (auto literal = graph.bits(value))
			cases.emplace(label->second, *literal);
}

Id Phi::finish(Graph &graph) const
{
	if (labels.empty())
		return joined.value_or(0);
	return cases.size() == labels.size() ? graph.choice(cases) : 0;
}

Id Graph::choice(const Cases &cases)
{
	if (cases.size() < 3 || !cases.contains(default_case))
		return 0;
	uint64_t key = uint64_t(Op::Choice);
	for (auto [label, literal] : cases)
		key = digest({key, label, literal});
	return node(Op::Choice, 0, 0, 0, key);
}

Vector Graph::texture(Op op, uint32_t slot, Id x, Id y, bool exact)
{
	Vector result{};
	if (slot >= 128 || !x || (op == Op::Sample && !y))
		return result;
	for (uint32_t lane = 0; lane < 4; ++lane)
		result[lane] = node(op, slot * 4 + lane, x, y,
			exact ? digest({uint64_t(op), lane, nodes[x].key, y ? nodes[y].key : 0}) : 0);
	return result;
}

void Graph::load(uint32_t slot, Id coordinate, Id lod)
{
	if (parameter == UINT32_MAX)
		parameter = slot;
	auto index = bits(coordinate);
	if (!index || bits(lod) != 0 || slot != parameter)
		valid_reads = false;
	else
		coordinates.push_back(*index);
}

void Graph::discard(Id condition)
{
	if (!condition || !nodes[condition].key || nodes[condition].op != Op::Less)
		return;
	auto &comparison = nodes[condition];
	auto &lhs = nodes[comparison.left];
	if ((lhs.op == Op::Input || (lhs.op == Op::Sample && lhs.left && lhs.right)) && bits(comparison.right)) {
		input_test |= lhs.op == Op::Input;
		sample_test |= lhs.op == Op::Sample;
	} else if (!linear)
		return;
	discards.push_back(comparison.key);
}

void Graph::output(uint32_t slot, unsigned component, Id value)
{
	if (slot >= 32 || component >= 4)
		return;
	auto [it, inserted] = outputs.emplace(slot * 4 + component, value);
	if (!inserted)
		it->second = linear ? value : merge(it->second, value);
}

void Graph::finish(Features &f)
{
	if (limited() || !f.resources_known || f.specialized || f.operations.size() > MaxInstructions ||
		(f.stage != Stage::Vertex && f.stage != Stage::Pixel))
		return;
	auto &sem = f.semantics;
	if (known_addresses)
		f.texel_addresses = texel_addresses;
	if (valid_reads && !coordinates.empty()) {
		auto count = std::ranges::count_if(f.resources, [](auto &r) {
			return r.kind == Kind::Texture && r.dimension == Dimension::D1;
		});
		for (auto &u : f.uses) {
			if (count != 1 || u.kind != Kind::Texture || u.slot != parameter || u.reads != coordinates.size() << 16)
				continue;
			if (!std::ranges::any_of(f.resources, [&](auto &r) {
				return r.kind == u.kind && r.slot == u.binding && r.space == u.space && r.dimension == Dimension::D1;
			}))
				continue;
			std::ranges::sort(coordinates);
			coordinates.erase(std::ranges::unique(coordinates).begin(), coordinates.end());
			sem.coordinates = fnv_64_buf(coordinates.data(), coordinates.size() * sizeof(uint32_t), coordinates.size());
			if (sem.coordinates)
				sem.loads = uint32_t(coordinates.size());
		}
	}
	if (f.stage == Stage::Vertex && f.format != Format::SPIRV) {
		const VaryingLocations varying(f.outputs);
		std::map<uint32_t, Id> logical;
		for (const auto &field : f.outputs) {
			if (field.location >= 32)
				return;
			const auto slot = field.semantic == "sv_position" ? 0 : varying(field.location) + 1;
			for (unsigned c = 0; c < 4; ++c) {
				const auto it = outputs.find(field.location * 4 + c);
				if ((field.mask & (1u << c)) && it != outputs.end())
					logical.emplace(slot * 4 + c, it->second);
			}
		}
		outputs.swap(logical);
	}
	uint32_t choices = 0;
	uint64_t branch_key = 0;
	for (auto [lane, id] : outputs) {
		if (id && nodes[id].key && (nodes[id].op == Op::Choice || nodes[id].op == Op::Load)) {
			branch_key = digest({branch_key, lane, nodes[id].key});
			choices += nodes[id].op == Op::Choice;
		}
	}
	if (f.stage == Stage::Vertex && valid_choices && choices >= 2)
		sem.branches = branch_key;
	const bool cutout = f.stage == Stage::Pixel && input_test && sample_test && discards.size() == f.discards;
	if ((!linear && !cutout) || nodes.empty() || outputs.empty() || f.outputs.empty())
		return;

	std::vector<uint64_t> reach(nodes.size());
	uint64_t key = 0, family_key = 0;
	bool exact = true;
	std::array<uint64_t, 8> colors{};
	const VaryingLocations varying(f.outputs);
	for (const auto &field : f.outputs) {
		if (field.location >= 16 && field.semantic != "sv_position")
			return;
		const uint32_t slot = f.stage == Stage::Vertex ?
			(field.semantic == "sv_position" ? 0 : varying(field.location) + 1) : field.location;
		if (slot >= 16)
			return;
		for (unsigned c = 0; c < 4; ++c) {
			if (!(field.mask & (1u << c)))
				continue;
			auto lane = slot * 4 + c;
			auto it = outputs.find(lane);
			if (it == outputs.end() || !it->second)
				return;
			exact &= nodes[it->second].key != 0;
			reach[it->second] |= uint64_t(1) << lane;
			if (slot < colors.size() && field.mask == 15)
				colors[slot] = digest({colors[slot], nodes[it->second].key});
		}
	}
	for (auto [lane, id] : outputs) {
		if (lane >= 64 || !(reach[id] & (uint64_t(1) << lane)))
			continue;
		const auto &n = nodes[id];
		key = digest({key, lane, n.key});
		if (f.stage != Stage::Pixel || f.discards)
			continue;
		// A final positive RGB scale may vary. Preserve alpha, constants and all address expressions.
		auto expression = n.key;
		if (lane % 4 != 3 && n.op == Op::Mul) {
			const auto positive = [&](Id value) {
				auto scale = std::bit_cast<float>(bits(value).value_or(0));
				return scale > 0 && std::isnormal(scale);
			};
			if (positive(n.left) || positive(n.right))
				expression = nodes[positive(n.left) ? n.right : n.left].key;
			else if ((nodes[n.left].op == Op::Mul) != (nodes[n.right].op == Op::Mul)) {
				const auto &pair = nodes[nodes[n.left].op == Op::Mul ? n.left : n.right];
				if (positive(pair.left) || positive(pair.right)) {
					const auto a = nodes[positive(pair.left) ? pair.right : pair.left].key;
					const auto b = nodes[nodes[n.left].op == Op::Mul ? n.right : n.left].key;
					expression = digest({uint64_t(Op::Mul), std::min(a, b), std::max(a, b)});
				}
			}
		}
		family_key = digest({family_key, lane, expression});
	}
	if (cutout) {
		if (!exact)
			return;
		std::ranges::sort(discards);
		sem.predicates = fnv_64_buf(discards.data(), discards.size() * sizeof(uint64_t), key);
		return;
	}
	// Edges always point to older values. Propagate output lanes to each
	// resource once, even when several expressions share a node.
	uint64_t input_channels = 0;
	bool arithmetic = false;
	std::array<uint64_t, 128> roles{};
	for (size_t i = nodes.size() - 1; i; --i) {
		if (!reach[i])
			continue;
		const auto &n = nodes[i];
		reach[n.left] |= reach[i];
		reach[n.right] |= reach[i];
		if (n.op == Op::Input)
			input_channels |= reach[i];
		arithmetic |= n.op == Op::Mul || n.op == Op::PreciseMul || n.op == Op::Add || n.op == Op::Sub || n.op == Op::Div;
		if (n.op == Op::Sample || n.op == Op::Load)
			roles[n.value / 4] |= reach[i];
	}
	if (linear)
		for (auto &u : f.uses)
			if (u.kind == Kind::Texture && u.slot < roles.size())
				u.outputs = roles[u.slot];
	const bool ui = f.samples >= 1 && f.resources.size() == 3 &&
		std::ranges::count(f.resources, Kind::Constants, &Resource::kind) == 1;
	const bool layers = f.samples >= 2 && f.resources.size() == f.samples + 1;
	const bool sampled = f.stage == Stage::Pixel && (ui || layers) &&
		std::ranges::count(f.resources, Kind::Sampler, &Resource::kind) == 1 &&
		std::ranges::count_if(f.resources, [](const auto &r) {
			return r.kind == Kind::Texture && r.dimension == Dimension::D2;
		}) == (ui ? 1u : f.samples);
	if (exact && input_channels && arithmetic && (f.resources.empty() || sampled)) {
		if (f.discards) {
			if (linear && f.stage == Stage::Pixel && f.discards == 1 && discards.size() == 1)
				sem.predicates = digest({key, discards.front()});
			return;
		}
		sem.outputs = key;
		if (f.stage == Stage::Pixel && f.resources.empty() && f.outputs.size() >= 4 &&
			std::ranges::all_of(f.outputs, [&](const auto &field) {
				return f.format == Format::SPIRV ? field.index == 0 : field.semantic == "sv_target";
			}) && std::ranges::count_if(colors, [](auto h) { return h != 0; }) == f.outputs.size()) {
			sem.input_channels = uint32_t(input_channels);
			sem.colors = colors;
		}
		if (sampled || sem.input_channels)
			sem.family_outputs = family_key;
	}
}
}
