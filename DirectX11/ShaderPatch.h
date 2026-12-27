#pragma once

#include "ShaderRegex.h"
#include <algorithm>
#include <functional>
#include <map>
#include <unordered_map>
#include <variant>

struct Dx12ShaderInfo;

enum class SampleMethod { Implicit, Bias, Level, Grad };

struct SampleKey {
	SampleMethod method;
	unsigned texture, sampler;
	size_t site = SIZE_MAX;
	SampleKey binding() const { return {method, texture, sampler}; }
	auto operator<=>(const SampleKey &) const = default;
};

struct SampleReplacement {
	SampleKey source;
	unsigned replacement;
	unsigned layers = 0;
	std::array<std::string, 2> branches;

	static std::string prefix(std::string_view id, unsigned layer);
};

struct NormalDecode {
	bool red_alpha_green = false;
	bool rg = false;
	bool ba = false;
};

struct ConstantBufferComponent {
	ConstantBufferRow row;
	unsigned lane;
	bool operator==(const ConstantBufferComponent &) const = default;
};

using InputUV = std::array<unsigned, 2>;
struct SelectedUV {
	uint32_t condition;
	bool operator==(const SelectedUV &) const = default;
};
enum class UVOffset { Add, Subtract };
using UVTransform = std::variant<InputUV, SelectedUV, ConstantBufferComponent, UVOffset>;

struct BufferSum {
	ConstantBufferRow first, second;
	BufferSum(ConstantBufferRow a, ConstantBufferRow b) : first(a), second(b) {
		if (second < first)
			std::swap(first, second);
	}
	auto operator<=>(const BufferSum &) const = default;
};

struct SampleContext {
	SampleKey key;
	unsigned input, sequence;
	UVTransform transform;
	std::variant<std::monostate, float, ConstantBufferRow, BufferSum> argument;
	NormalDecode normal;
	std::optional<ConstantBufferRow> multiplier;
	std::string_view mask = "xyzw";
	std::optional<std::array<float, 2>> blend_with_previous;
	std::optional<unsigned> blend_target;
	std::optional<std::string> following;

	// Allow a preserved wildcard span without inventing adjacency or a short bounded gap.
	static std::string opaque_interval(size_t instructions) {
		std::string result;
		for (size_t i = 0; i < instructions; ++i)
			result += "unknown _\n";
		return result;
	}

	static void link_sequence(std::span<SampleContext> samples, auto operations) {
		for (size_t i = 1; i < samples.size(); ++i) {
			auto &previous = samples[i - 1];
			previous.following = operations(previous, samples[i], samples[i].sequence == previous.sequence + 1);
		}
	}

	bool computed_uv() const {
		return std::holds_alternative<SelectedUV>(transform) || std::holds_alternative<ConstantBufferComponent>(transform);
	}
	unsigned temporary_count() const {
		if (computed_uv() || std::holds_alternative<BufferSum>(argument))
			return 8;
		return std::holds_alternative<UVOffset>(transform) ? 4 : 2;
	}
	bool forms_pair_with(const SampleContext &first) const {
		return !std::holds_alternative<UVOffset>(transform) && !std::holds_alternative<UVOffset>(first.transform) &&
			(!(std::holds_alternative<BufferSum>(argument) || std::holds_alternative<BufferSum>(first.argument)) || argument == first.argument) &&
			first.sequence + 1 == sequence && first.input == input &&
			first.key.sampler == key.sampler;
	}
};

// DXIL can commute each scalar add independently. Group the lanes by
// their source SSA values, then report weights in lookup order.
template<class Id>
class SampleBlends {
public:
	struct Term {
		Id sample;
		float weight;
	};
	struct Blend {
		std::array<float, 2> weights;
		std::array<Id, 4> result;
	};
private:
	struct Entry {
		Blend blend;
		unsigned mask = 0;
	};
	std::map<std::pair<Id, Id>, Entry> entries;
public:
	void record(Term a, Term b, unsigned lane, Id result) {
		if (a.sample == b.sample)
			return;
		if (b.sample < a.sample)
			std::swap(a, b);
		auto &entry = entries[{a.sample, b.sample}];
		const std::array weights{a.weight, b.weight};
		if (!entry.mask)
			entry.blend.weights = weights;
		if (entry.blend.weights != weights || (entry.mask & (1u << lane))) {
			entry.mask = UINT32_MAX;
			return;
		}
		entry.mask |= 1u << lane;
		entry.blend.result[lane] = result;
	}

	std::optional<Blend> find(Id first, Id second) const {
		auto it = entries.find(std::minmax(first, second));
		if (it == entries.end() || it->second.mask != 15)
			return {};
		auto blend = it->second.blend;
		if (second < first)
			std::swap(blend.weights[0], blend.weights[1]);
		return blend;
	}
};

struct GuardSite {
	enum Kind { Minimum, Maximum, Discard } kind;
	std::string instruction, result, left, right;
	struct Threshold {
		float offset, reference;
		size_t end;
		std::optional<uint32_t> mask;
	};
	std::optional<Threshold> threshold;
	struct Predicate {
		ConstantBufferComponent input;
		float reference;
		struct Mask {
			ConstantBufferComponent input;
			unsigned bits;
		};
		struct NextDiscard {};
		std::variant<std::monostate, NextDiscard, float, Mask> next;
	};
	std::optional<Predicate> predicate;
	struct DiscardTest {
		struct Dot2 {};
		struct Difference {
			ConstantBufferComponent indexed;
		};
		struct Maximum {
			ConstantBufferComponent input, left, right;
			float reference;
		};
		std::variant<Dot2, Difference, Maximum> source;
		float threshold;
		bool terminal;
	};
	std::optional<DiscardTest> discard_test;
	bool single_discard = true;
	struct Clip {
		Kind inner, outer;
		float bound, offset, reference;
		size_t discard;
	};
	std::optional<Clip> clip;
	struct Bound {
		Kind kind;
		float value;
		bool right;
	};
	std::optional<Bound> bound;
	struct Input {
		ConstantBufferComponent component;
		std::variant<std::string, std::vector<uint32_t>> source;
		bool operator==(const Input &) const = default;
	};
	using Inputs = std::array<Input, 2>;
	std::optional<Inputs> inputs;
	struct Dither {
		ConstantBufferComponent left;
		std::optional<ConstantBufferComponent> right;
		float threshold;
		unsigned bits;
		std::vector<float> table;
	};
	std::optional<Dither> dither;
	struct DiscardOffset {
		std::string instruction, literal;
		float offset, reference;
	};
	std::optional<DiscardOffset> discard_offset;

	static void link_clip(std::span<GuardSite> sites, size_t block, size_t start, Kind inner, Kind outer,
		float bound, float offset, float reference) {
		for (auto &site : sites.subspan(block)) {
			if (site.kind == Discard)
				break;
			if (site.threshold && site.threshold->end < start)
				site.clip.emplace(inner, outer, bound, offset, reference, sites.size() - 1);
		}
	}
};

class GuardReferences {
	std::unordered_map<std::string_view, unsigned> counts;
public:
	template<class Line>
	bool single_use(const std::vector<Line> &lines, std::string_view id) {
		if (counts.empty()) {
			for (std::string_view line : lines) {
				auto code = line.substr(0, line.find(';'));
				for (auto pos = code.find('%'); pos != code.npos; pos = code.find('%')) {
					code.remove_prefix(pos + 1);
					auto digits = code.find_first_not_of("0123456789");
					if (digits)
						++counts[code.substr(0, digits)];
				}
			}
		}
		// Both native listings include the SSA definition as well as its consumers.
		auto it = counts.find(id);
		return it != counts.end() && it->second == 2;
	}
};

template<class Id>
class GuardThresholds {
	std::map<Id, std::optional<GuardSite::Threshold>> tests;
public:
	void record(Id source, float offset, float reference, size_t end, std::optional<uint32_t> mask = {}) {
		auto [it, unique] = tests.try_emplace(source, GuardSite::Threshold{offset, reference, end, mask});
		if (!unique)
			it->second.reset();
	}
	std::optional<GuardSite::Threshold> find(Id source) const {
		auto it = tests.find(source);
		return it == tests.end() ? std::nullopt : it->second;
	}
};

struct VectorNormalization {
	std::optional<float> minimum;
	bool has_length = true;
	bool packed = false;
};

template<class Shape, class T>
struct ShaderCandidates {
	std::vector<Shape> shapes;
	std::vector<T> sources;

	void add(Shape shape, T source) {
		shapes.push_back(shape);
		sources.push_back(std::move(source));
	}
};

class ShaderPatchInference {
	std::string declarations;
	TextureSlots occupied;
	std::map<SampleKey, SampleReplacement> active;
	void commit_texture(const std::string &original, unsigned slot);
	std::optional<std::vector<SampleReplacement>> infer(const std::string &header, const ShaderRegexGroup &provider,
		std::span<const SampleContext> samples, ShaderRegexScratch &scratch) const;
	void project(const std::string &original, std::span<const SampleContext> samples, std::span<const MaterialAlias> aliases);
public:
	static constexpr uint32_t observation_version = 31;
	static constexpr uint32_t cache_version = 33;
	static std::optional<VertexSource> observe_vertex(const std::string &assembly, const ShaderRegexGroup &group,
		const void *data, size_t size);
	static uint64_t observe_guard(const std::string &assembly, const ShaderRegexGroup &group);
	static uint64_t observe_sample(std::string_view assembly, std::string_view patched,
		const ShaderRegexGroup &group, unsigned first_temp);

	void compose(const std::string &original, std::span<const SampleContext> samples, std::span<const SampleContext> sequence,
		std::span<const MaterialAlias> aliases,
		std::span<const GuardSite> guards, std::span<const ConstantBufferRow> transforms, std::span<const VectorNormalization> normalizations,
		std::span<const ShaderRegexGroup *const> providers, std::vector<const ShaderRegexGroup *> &applied,
		ShaderRegexScratch &scratch, const std::function<bool(std::span<const ShaderPatch>)> &emit);
	void commit(const std::string &original, std::span<const SampleReplacement> replacements);
};

template<class T>
class SampleIndex {
	struct Entry {
		SampleKey key;
		T match;
	};
	std::vector<Entry> samples;
	std::map<SampleKey, size_t> positions;
public:
	void add(SampleKey key, T value) {
		auto [it, inserted] = positions.try_emplace(key, samples.size());
		if (!inserted) {
			samples[it->second].key.site = it->second;
			key.site = samples.size();
		}
		samples.push_back({key, std::move(value)});
	}

	template<class Describe>
	std::vector<SampleContext> contexts(Describe describe) const {
		std::vector<SampleContext> result;
		std::set<SampleKey> incomplete;
		for (const auto &[key, match] : samples) {
			auto before = result.size();
			describe(key, match, result);
			// A broad selector might also match a sibling we cannot reconstruct.
			if (before == result.size() && key.site != SIZE_MAX)
				incomplete.insert(key.binding());
		}
		if (!incomplete.empty())
			std::erase_if(result, [&](const auto &sample) { return incomplete.contains(sample.key.binding()); });
		if (result.size() == 2 && samples.size() != 2)
			result.back().blend_target.reset();
		return result;
	}

	std::optional<T> resolve(SampleKey key) const {
		auto pos = key.site;
		if (pos == SIZE_MAX) {
			auto it = positions.find(key);
			if (it == positions.end())
				return {};
			pos = it->second;
		}
		if (pos >= samples.size() || samples[pos].key != key)
			return {};
		return samples[pos].match;
	}
};

struct ShaderPatch {
	static constexpr uint32_t cache_version = 16;
	enum class Op {
		Unused, Literal, Integer, Input, Normal, SampleValue, SampleUV, SampleArgument, BlendInput, Register, Buffer, Output, VertexInput, Ini, Size, Load, BufferLoad, Sample, Resample, Component,
		RawLoad, RawStore, WordIndex, Copy, Bitcast, Add, Multiply, Divide, Min, Max, Negate, Unary,
		Equal, NotEqual, Less, GreaterEqual, And, Not, Select, ToUInt, ToInt, UIntFloat, IntFloat, UIntEqual, UIntLess, IntLess,
		IntAdd, IntMul, BitAnd, BitOr, BitXor, Discard
	};
	enum class Type { Float, UInt, Bool, Vector };
	struct Value {
		Op op;
		Type type;
		unsigned a = 0, b = 0, c = 0, sampler = 0, lod = 0, z = 0;
		SpirvDeclarationKind image = SpirvDeclarationKind::TEXTURE2D;
		bool operator==(const Value &) const = default;
	};

	ShaderRegexPattern selector;
	std::optional<size_t> normal_source;
	std::optional<ConstantBufferRow> normalized_basis;
	bool matches(const std::string &declarations, ShaderRegexScratch &scratch) const;
	std::vector<SpirvDeclaration> resources;
	std::vector<Value> values;
	struct Store {
		unsigned slot, address, predicate;
		std::array<unsigned, 4> words{};
	};
	std::vector<Store> stores;
	uint64_t store_mask() const {
		uint64_t mask = 0;
		for (const auto &store : stores)
			mask |= 1ull << store.slot;
		return mask;
	}
	std::vector<SampleReplacement> sample_overrides;
	struct SampleUpdate {
		SampleKey source;
		std::array<unsigned, 4> result;
		std::optional<SampleKey> previous;
		bool operator==(const SampleUpdate &) const = default;
	};
	std::optional<SampleUpdate> sample_update;
	struct Guard {
		std::string instruction, result;
		unsigned condition;
		struct Assignment {
			unsigned value;
			GuardSite::Inputs inputs;
			bool operator==(const Assignment &) const = default;
		};
		struct Literal {
			unsigned value;
			bool operator==(const Literal &) const = default;
		};
		std::variant<std::monostate, std::string, Assignment, Literal> operand;
		unsigned additional_discard = 0;

		Guard(const GuardSite::DiscardOffset &site, unsigned condition, Literal update) :
			instruction(site.instruction), result(site.literal), condition(condition), operand(update) {}

		Guard(const GuardSite &site, unsigned condition, bool use_right = false) :
			instruction(site.instruction), result(site.result), condition(condition) {
			if (site.kind != GuardSite::Discard)
				operand = use_right ? site.right : site.left;
		}
		Guard(const GuardSite &site, unsigned condition, Assignment update) :
			instruction(site.instruction), result(site.result), condition(condition), operand(std::move(update)) {}
		const std::string *replacement(std::span<const std::string> ids) const {
			if (auto update = std::get_if<Assignment>(&operand))
				return &ids[update->value];
			return std::get_if<std::string>(&operand);
		}
		bool operator==(const Guard &) const = default;
		size_t locate(const std::string &text, size_t entry, size_t end) const;
	};
	std::vector<Guard> guards;
	const GuardSite::Inputs *guard_inputs() const {
		if (guards.empty())
			return nullptr;
		auto update = std::get_if<Guard::Assignment>(&guards.front().operand);
		return update ? &update->inputs : nullptr;
	}
	struct Color {
		std::array<unsigned, 4> lanes{};
		uint8_t reads = 0, writes = 0;
		bool operator==(const Color &) const = default;
	};
	std::map<unsigned, Color> colors;
	struct VertexLane {
		unsigned input, result;
	};
	std::map<std::string, VertexLane, std::less<>> vertex;
	bool has_color() const { return !colors.empty(); }
	bool reads_sample = false;
	unsigned inherited_samplers = 0;
};

class ColorPatchChain {
	using Groups = std::span<const ShaderRegexGroup *const>;
	using Emit = std::function<bool(const ShaderPatch &, Groups)>;
	std::vector<const ShaderRegexGroup *> pending;
	std::vector<const ShaderRegexGroup *> &applied;
	Emit emit;
public:
	ColorPatchChain(std::vector<const ShaderRegexGroup *> &applied, Emit emit) :
		applied(applied), emit(std::move(emit)) {}
	bool queue(const ShaderRegexGroup &group);
	void flush();
};

const char *ParsePatchResources(const ShaderRegexGroup &group, int ini, std::vector<SpirvDeclaration> &resources);
DxilDeclaration PatchDxilDeclaration(SpirvDeclaration resource);
std::shared_ptr<const ShaderPatch> CompileShaderPatch(const ShaderRegexGroup &group,
	const std::vector<std::string> &pattern, int ini);

bool ApplyShaderProjections(const std::string &declarations, const ShaderRegexGroup &mapping,
	std::span<const ShaderRegexGroup *const> providers,
	std::vector<const ShaderRegexGroup *> &applied, int ini, ShaderRegexScratch &scratch,
	const std::function<bool(const ShaderPatch &)> &emit);
struct CameraPosition {
	ConstantBufferRow row;
	using Split = std::array<unsigned, 3>;
	std::variant<Split, unsigned> inputs;
	unsigned rows;
	bool operator==(const CameraPosition &) const = default;
};

std::optional<ConstantBufferRow> InferViewBasis(const std::string &header, const CameraPosition &camera, unsigned target,
	std::span<const ShaderRegexGroup *const> providers, ShaderRegexScratch &scratch);

struct DxilNormalTransform {
	ConstantBufferRow first;
	std::array<std::string_view, 3> normal;
	std::array<std::string, 3> loads;
	bool half = false;
};

struct SpirvNormalTransform {
	ConstantBufferRow first;
	uint32_t normal;
	std::array<uint32_t, 3> pointers;
	uint32_t matrix_type = 0;
	bool row_major = false;
	std::optional<unsigned> array_index;
};

struct VertexTransfer {
	std::array<ConstantBufferRow, 4> object, scene;
	unsigned position, uv, clip, texcoord, extra;
	static std::optional<VertexTransfer> from_dxil(const Dx12ShaderInfo &shader);
	static std::optional<VertexTransfer> from_spirv(std::span<const uint32_t> code);
	std::string assembly(std::string_view declarations, unsigned base) const;
};

struct VertexSite {
	struct Translation {
		ConstantBufferRow offset, scale;
		unsigned component;
		bool operator==(const Translation &) const = default;
	};
	struct DotTransform {
		ConstantBufferComponent next;
		static std::optional<DotTransform> match(const std::array<std::optional<ConstantBufferComponent>, 3> &weights);
	};
	struct IndexedDot {
		unsigned slot, rows;
		std::string base, handle, instruction;
		size_t weights_start, weights_size;
	};
	struct MatrixProduct {
		ConstantBufferRow scale;
		bool selected = false;
		std::optional<IndexedDot> indexed_dot;
		static std::optional<MatrixProduct> match(const std::array<ConstantBufferRow, 4> &rows);
	};
	std::variant<Translation, DotTransform, MatrixProduct> operation;
	std::string instruction;
	using Scalars = std::vector<std::string>;
	using Vectors = std::array<std::string, 2>;
	std::variant<Scalars, Vectors> inputs;
	std::map<ConstantBufferRow, std::string> rows;
};

struct VertexPatch {
	const ShaderRegexGroup *provider;
	std::shared_ptr<const ShaderPatch> program;
	VertexSite site;
};

std::optional<VertexPatch> InferVertexPatch(const std::string &header, std::string_view native, std::span<const VertexSite> sites,
	std::span<const ShaderRegexGroup *const> providers, ShaderRegexScratch &scratch);

struct DxilProjectionInputs {
	const DxilNormalTransform *transform = nullptr;
	std::span<const std::string_view> half_normal;
	std::string_view sample, sampler, argument;
	std::array<std::string_view, 2> uv;
	std::array<std::string_view, 2> blend_samples;
	std::array<std::string_view, 4> blend_results;
	const VertexSite *vertex = nullptr;
};

struct SpirvProjectionInputs {
	const SpirvNormalTransform *transform = nullptr;
	std::string_view normal, sampler;
	std::string sample, uv, argument;
	std::span<const uint32_t> sampler_variables;
	std::array<std::string, 2> blend_samples;
	const VertexSite *vertex = nullptr;
};

size_t DxilBodyStart(std::string_view text, size_t entry);
bool PatchDxilProgram(std::string &text, size_t entry, const Dx12ShaderInfo &shader, const ShaderPatch &program, size_t ordinal,
	const DxilProjectionInputs &sources = {});
bool PatchSpirvProgram(std::string &text, const ShaderPatch &program, unsigned ordinal, unsigned ini_params, std::string_view mapping_prefix = {},
	const SpirvProjectionInputs &sources = {});

