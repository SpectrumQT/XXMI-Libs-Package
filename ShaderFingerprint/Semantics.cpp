#include "Semantics.h"
#include "Fnv.h"

#include <algorithm>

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

Id Graph::input(uint32_t location, unsigned component)
{
	if (location >= 32 || component >= 4)
		return 0;
	const uint32_t lane = location * 4 + component;
	return node(Op::Input, lane, 0, 0, digest({uint64_t(Op::Input), lane}));
}

Id Graph::unary(Op op, Id value)
{
	return value ? node(op, 0, value, 0, digest({uint64_t(op), nodes[value].key})) : 0;
}

void Graph::texel_address(Id x, Id y, Id mip)
{
	if (!x || !y || !mip)
		known_addresses = false;
	else
		texel_addresses = digest({texel_addresses, nodes[x].key, nodes[y].key, nodes[mip].key});
}

Id Graph::binary(Op op, Id a, Id b)
{
	if (!a || !b || op == Op::Unknown)
		return 0;
	if (op == Op::Sub && bits(b)) {
		b = constant(nodes[b].value ^ 0x80000000u);
		if (!b)
			return 0;
		op = Op::Add;
	}
	if (op == Op::Add && bits(b) == 0)
		return a;
	if ((op == Op::Add || op == Op::Mul || op == Op::Merge) && nodes[a].key > nodes[b].key)
		std::swap(a, b);
	return node(op, 0, a, b, digest({uint64_t(op), nodes[a].key, nodes[b].key}));
}

Id Graph::merge(Id a, Id b)
{
	if (!a || !b)
		return 0;
	if (nodes[a].key == nodes[b].key)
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

Vector Graph::texture(Op op, uint32_t slot, Id x, Id y)
{
	Vector result{};
	if (slot >= 128)
		return result;
	for (uint32_t lane = 0; lane < 4; ++lane)
		result[lane] = node(op, slot * 4 + lane, x, y,
			digest({uint64_t(op), lane, x ? nodes[x].key : 0, op == Op::Sample && y ? nodes[y].key : 0}));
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
	linear = false;
	if (!condition || nodes[condition].op != Op::Less)
		return;
	auto &comparison = nodes[condition];
	auto &lhs = nodes[comparison.left];
	if ((lhs.op == Op::Input || (lhs.op == Op::Sample && lhs.left && lhs.right)) && bits(comparison.right)) {
		input_test |= lhs.op == Op::Input;
		sample_test |= lhs.op == Op::Sample;
		discards.push_back(comparison.key);
	}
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
	uint32_t choices = 0;
	uint64_t branch_key = 0;
	for (auto [lane, id] : outputs) {
		if (id && (nodes[id].op == Op::Choice || nodes[id].op == Op::Load)) {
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
	uint64_t key = 0;
	for (auto &field : f.outputs) {
		if (field.location >= 16 && field.semantic != "sv_position")
			return;
		const uint32_t slot = field.semantic == "sv_position" ? 0 :
			field.location + (f.stage == Stage::Vertex && f.format == Format::SPIRV);
		if (slot >= 16)
			return;
		for (unsigned c = 0; c < 4; ++c) {
			if (!(field.mask & (1u << c)))
				continue;
			auto lane = slot * 4 + c;
			auto it = outputs.find(lane);
			if (it == outputs.end() || !it->second)
				return;
			reach[it->second] |= uint64_t(1) << lane;
			key = digest({key, lane, nodes[it->second].key});
		}
	}
	if (cutout) {
		for (const auto &node : nodes)
			if (node.op == Op::Less)
				key = digest({key, node.key});
		sem.predicates = fnv_64_buf(discards.data(), discards.size() * sizeof(uint64_t), key);
		return;
	}
	// Edges always point to older values. Propagate output lanes to each
	// resource once, even when several expressions share a node.
	bool input = false, arithmetic = false;
	std::array<uint64_t, 128> roles{};
	for (size_t i = nodes.size() - 1; i; --i) {
		if (!reach[i])
			continue;
		const auto &n = nodes[i];
		reach[n.left] |= reach[i];
		reach[n.right] |= reach[i];
		input |= n.op == Op::Input;
		arithmetic |= n.op == Op::Mul || n.op == Op::Add || n.op == Op::Sub || n.op == Op::Div;
		if (n.op == Op::Sample || n.op == Op::Load)
			roles[n.value / 4] |= reach[i];
	}
	if (input && arithmetic && f.resources.empty() && f.outputs.size() == 1 && !f.discards)
		sem.outputs = key;
	for (auto &u : f.uses)
		if (u.kind == Kind::Texture && u.slot < roles.size())
			u.outputs = roles[u.slot];
}
}
