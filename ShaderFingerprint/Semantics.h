#pragma once

#include "Features.h"
#include <array>
#include <map>
#include <unordered_map>
#include <unordered_set>

struct DxbcOperations;
struct ShaderBindings;
struct ShaderSamplers;
struct DxilSignature;
struct DxilTextureAccess;
struct Dx12DxilResources;

namespace ShaderFingerprint::IR {

// Zero propagates an unknown producer. Node numbers never enter a fingerprint.
using Id = uint32_t;
using Vector = std::array<Id, 4>;
enum class Op : uint8_t {
	Unknown, Dependency, Constant, Input, Add, Sub, Mul, Div, Sample, Load, Less, Choice, Merge,
	Buffer, Saturate, IntegerAdd, Minimum, Maximum, Negate, Absolute, Round, Floor, Fraction, FloatToInt, UIntToFloat, Size, Equal, Or, GreaterEqual, Select, Alternatives, Step, Remainder, NotEqual,
	PreciseMul
};
constexpr uint64_t default_case = uint64_t(1) << 32;
using Cases = std::map<uint64_t, uint32_t>;
using Labels = std::unordered_map<uint64_t, uint64_t>;

class Graph {
	struct Node {
		Op op;
		uint32_t value;
		Id left, right;
		uint64_t key;
	};
	std::vector<Node> nodes;
	std::map<uint32_t, Id> outputs;
	std::vector<uint32_t> coordinates;
	std::vector<uint64_t> discards;
	uint64_t texel_addresses = 0;
	std::array<uint32_t, 128> inputs{};
	bool known_addresses = true;
	bool input_test = false, sample_test = false;
	uint32_t parameter = UINT32_MAX;
	bool valid_reads = true;
	bool linear = true;
	bool valid_choices = true;
	Id node(Op op, uint32_t value, Id left, Id right, uint64_t key);
public:
	enum Builtin : uint32_t { Position = 32, VertexIndex, InstanceIndex, Coverage, InnerCoverage, SystemRegisterBase };
	explicit Graph(const Features &features);
	Id buffer(uint32_t offset);
	bool limited() const { return nodes.size() >= 32768; }
	void branch() { linear = false; }
	void ambiguous_switch() { valid_choices = false; }
	Id constant(uint32_t bits);
	std::optional<uint32_t> bits(Id id) const;
	Id input(uint32_t location, unsigned component);
	bool is_input(Id id) const { return id && nodes[id].op == Op::Input; }
	Id binary(Op op, Id a, Id b);
	Id unary(Op op, Id value);
	void texel_address(Id x, Id y, Id mip);
	Id choice(const Cases &cases);
	Id merge(Id a, Id b);
	Vector texture(Op op, uint32_t slot, Id x, Id y, bool exact = true);
	void load(uint32_t slot, Id coordinate, Id lod);
	void discard(Id condition);
	void output(uint32_t slot, unsigned component, Id value);
	void finish(Features &features);
};

class Phi {
	const Labels &labels;
	Cases cases;
	std::optional<Id> joined;
public:
	explicit Phi(const Labels &labels) : labels(labels) {}
	void incoming(Graph &graph, uint64_t block, Id value);
	Id finish(Graph &graph) const;
};

bool read_dxbc(std::span<const uint8_t> code, ShaderBindings &bindings, ShaderSamplers &samplers,
	DxbcOperations &operations, Graph *graph);
bool read_dxil(std::span<const uint8_t> program, Features &features, const DxilSignature &signature,
	const Dx12DxilResources &bindings, DxilTextureAccess &textures, Graph &graph);
void read_spirv(std::span<const uint32_t> code, uint32_t entry, const std::unordered_set<uint32_t> &precise, Features &features);

}
