#include "Match.h"
#include "Fnv.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>
#include <sstream>
#include <tuple>

namespace ShaderFingerprint {
namespace {
static_assert(std::endian::native == std::endian::little);
constexpr size_t header = 7;
constexpr uint32_t has_texture_access = 1u << 25;
constexpr bool valid_operation_count(Stage stage, size_t count)
{
	// One complete triple is sufficient when the stage execution contract must also match.
	return count >= (requires_execution(stage) ? 3u : 5u) &&
		count <= (stage == Stage::Compute ? MaxComputeInstructions : MaxInstructions);
}
constexpr uint32_t has_access = 1u << 18;
constexpr uint32_t has_common = 1u << 19;
constexpr uint32_t has_bindings = 1u << 20;
constexpr uint32_t has_semantics = 1u << 21;
constexpr uint32_t has_roles = 1u << 22;
constexpr uint32_t has_texel_addresses = 1u << 23;
constexpr size_t semantic_words = 13;
constexpr uint32_t has_colors = 1u << 24;

std::vector<Binding> bindings(const Features &f)
{
	std::vector<Binding> result;
	if (f.resources.size() > 2 * Binding::limit)
		return {};
	auto key = [](const ResourceUse &u) { return std::tuple{u.kind, u.space, u.binding}; };
	std::span<const ResourceUse> uses = f.uses;
	std::vector<ResourceUse> sorted;
	if (!std::ranges::is_sorted(uses, {}, key)) {
		sorted = f.uses;
		std::ranges::sort(sorted, {}, key);
		uses = sorted;
	}
	for (auto &r : f.resources) {
		if (r.kind == Kind::Sampler || r.kind == Kind::Storage)
			continue;
		const auto descriptor = std::tuple{r.kind, r.space, r.slot};
		auto use = std::ranges::lower_bound(uses, descriptor, {}, key);
		const bool found = use != uses.end() && key(*use) == descriptor;
		if (f.format == Format::SPIRV ? !found : r.space != 0)
			continue;
		uint32_t slot = f.format == Format::SPIRV ? use->slot : r.slot;
		if (r.kind == Kind::Constants) {
			if (slot >= Binding::limit - Binding::cb_base || !r.bytes)
				continue;
			result.push_back({Binding::cb_base + slot, r.bytes, 0});
		} else if (slot < Binding::cb_base) {
			uint32_t shape = uint32_t(r.kind) | (uint32_t(r.dimension) << 8) |
				(uint32_t(r.texture_type) << 16) | (uint32_t(r.depth) << 20) | (uint32_t(r.sample_count) << 24);
			uint32_t reads = r.kind == Kind::Structured ? r.bytes : found ? use->reads : 0;
			result.push_back({slot, shape, reads, found ? use->outputs : 0});
		}
	}
	std::ranges::sort(result, {}, &Binding::slot);
	if (std::ranges::adjacent_find(result, {}, &Binding::slot) != result.end())
		return {};
	return result;
}

void index_roles(Fingerprint &fp)
{
	if (!fp.textures.reads_complete)
		return;
	auto texture = [](const Binding &b) {
		return b.slot < Binding::cb_base && Kind(b.shape & 255) == Kind::Texture;
	};
	const auto count = std::ranges::count_if(fp.bindings, texture);
	if (count < 2)
		return;
	fp.roles.reserve(count);
	for (const auto &b : fp.bindings) {
		if (!texture(b))
			continue;
		auto reads = b.reads;
		// Compilers may coalesce repeated loads of the same 1D parameter.
		if (fp.semantics.loads && Dimension((b.shape >> 8) & 255) == Dimension::D1)
			reads = fp.semantics.loads << 16;
		fp.roles.push_back({b.shape, reads, b.outputs});
	}
	std::ranges::sort(fp.roles);
}

bool conflicting_roles(const Fingerprint &a, const Fingerprint &b)
{
	if (a.roles.empty() || b.roles.empty())
		return false;
	const bool complete = std::ranges::all_of(a.roles, &TextureRole::outputs) &&
		std::ranges::all_of(b.roles, &TextureRole::outputs);
	return !std::ranges::equal(a.roles, b.roles, [complete](const auto &x, const auto &y) {
		return x.shape == y.shape && x.reads == y.reads && (!complete || x.outputs == y.outputs);
	});
}

bool same_profile(const Binding &a, const Binding &b)
{
	return (a.slot < Binding::cb_base) == (b.slot < Binding::cb_base) && a.shape == b.shape && a.reads == b.reads;
}

// DXIL scalarizes arithmetic. Compare full-width transform operations in
// scalar units, counting fused multiply-adds as both operations.
uint64_t common_key(const Features &f, std::span<const Resource *const> resources, bool color_only, bool clamp, bool semantic)
{
	const bool vertex = f.stage == Stage::Vertex;
	const auto &s = f.semantics;
	const bool arithmetic = semantic && s.outputs && f.outputs.size() == 1 && f.resources.empty() && !f.discards;
	if (f.inputs.empty() || f.outputs.empty() || (!semantic && (f.resources.empty() || f.discards)))
		return 0;
	if (semantic && !arithmetic && !(s.coordinates && (vertex ?
		s.loads >= 2 && s.branches && !f.discards && !f.samples : s.predicates && f.samples == 1)))
		return 0;
	const bool texture = std::ranges::any_of(f.resources, [](auto &r) { return r.kind == Kind::Texture; });
	if (!vertex && (!color_only || (!texture && !arithmetic) || (f.samples >= 2 && !s.outputs)))
		return 0;
	uint32_t add = 0, mul = 0, dot = 0, fetch = 0, system = 0;
	uint32_t switches = 0;
	bool precise = false, exponent = false, logarithm = false;
	for (auto &input : f.inputs) {
		if (!input.semantic.starts_with("sv_"))
			continue;
		if (!input.active && f.format != Format::SPIRV) {
			if (vertex && texture && input.semantic == "sv_instanceid")
				system |= 8;
			continue;
		}
		if (input.semantic == "sv_vertexid") system |= 1;
		else if (input.semantic == "sv_instanceid") system |= 2;
		else if (input.semantic == "sv_position") system |= 4;
		else return 0;
	}
	for (auto op : f.operations) {
		auto code = op & 0xffff;
		switch (f.format) {
		case Format::DXBC:
			code &= 0x7ff;
			precise |= (op & 0x780000) != 0;
			add += (op >> 24) * (code == 0 || code == 50);
			mul += (op >> 24) * (code == 56 || code == 50);
			dot += code >= 15 && code <= 17;
			fetch += code == 45;
			switches += code == 76;
			exponent |= code == 25;
			logarithm |= code == 47;
			break;
		case Format::DXIL:
			precise |= code >= 256 && code <= 258 && !(op >> 16);
			add += code == 256 || code == 257 || code == 512 + 46;
			mul += code == 258 || code == 512 + 46;
			dot += code >= 512 + 54 && code <= 512 + 56;
			fetch += code == 512 + 66;
			switches += code == 12;
			exponent |= code == 512 + 21;
			logarithm |= code == 512 + 23;
			break;
		case Format::SPIRV: {
			precise |= (op >> 31) != 0;
			const bool fma = (op & 0xffffff) == (12 | 50 << 16);
			const auto width = (op >> 24) & 7;
			add += width * (code == 129 || code == 131 || fma);
			mul += width * (code == 133 || code == 142 || fma);
			dot += code == 148;
			fetch += code == 95;
			switches += code == 251;
			exponent |= op == (12 | 29 << 16) || op == (12 | 26 << 16);
			logarithm |= op == (12 | 30 << 16) || op == (12 | 26 << 16);
			break;
		}
		}
	}
	if (arithmetic) {
		add = mul = 0;
	} else if (vertex && !texture) {
		if (add + mul < 12 && dot < 3)
			return 0;
	} else {
		if (!mul || (vertex && (!(system & 1) || !switches || !fetch || !add)) ||
				(!vertex && !fetch && f.samples < 2))
			return 0;
		add = !!add;
		mul = !!mul;
		if (semantic) {
			auto direct = std::ranges::find_if(f.uses, [](const auto &use) { return use.reads >> 16; });
			if (direct == f.uses.end() || (direct->reads >> 16) != fetch || (vertex && switches != 1))
				return 0;
			fetch = s.loads;
		}
	}
	const uint32_t values[] = {uint32_t(f.stage), system, add, mul, dot, fetch, precise, clamp,
		f.samples, switches, exponent, logarithm, uint32_t(f.resources.size())};
	auto key = fnv_64_buf(values, sizeof(values));
	if (semantic) {
		const uint64_t evidence[] = {s.coordinates, s.branches, s.predicates, s.outputs, f.discards};
		key = fnv_64_buf(evidence, sizeof(evidence), key);
	}
	bool position = false;
	for (const auto *fields : {&f.inputs, &f.outputs}) {
		const bool output = fields == &f.outputs;
		const VaryingLocations varying(*fields);
		for (const auto &field : *fields) {
			if (field.semantic == "sv_position") {
				if (output && (field.mask != 15 || field.scalar != Scalar::Float))
					return 0;
				position |= output;
				continue;
			}
			if (field.semantic.starts_with("sv_") && field.semantic != "sv_target") {
				if (output)
					return 0;
				continue;
			}
			auto interpolation = field.interpolation == Interpolation::Undefined ? Interpolation::Linear : field.interpolation;
			const uint32_t io[] = {output, varying(field.location), field.mask, uint32_t(field.scalar), uint32_t(interpolation)};
			key = fnv_64_buf(io, sizeof(io), key);
		}
	}
	if (vertex && !position)
		return 0;
	for (auto *item : resources) {
		const auto &r = *item;
		if (r.kind > Kind::Texture || (r.kind == Kind::Constants && !r.bytes))
			return 0;
		// A DXBC declaration can end at the last used constant. Slot mapping still requires equal sizes.
		const uint32_t resource[] = {uint32_t(r.kind), uint32_t(r.dimension), uint32_t(r.texture_type), r.sample_count};
		key = fnv_64_buf(resource, sizeof(resource), key);
	}
	return key;
}

void index(Fingerprint &fp, std::span<const uint32_t> operations)
{
	fp.distribution.assign(operations.begin(), operations.end());
	if (fp.format == Format::DXIL)
		fp.constant_reads = uint32_t(std::ranges::count_if(operations, [](auto op) {
			return op == 512 + 58 || op == 512 + 59;
		}));
	std::ranges::sort(fp.distribution);
	fp.triples.reserve(operations.size() - 2);
	for (size_t i = 2; i < operations.size(); ++i)
		fp.triples.push_back(fnv_64_buf(&operations[i - 2], 3 * sizeof(uint32_t)));
	std::ranges::sort(fp.triples);
}

bool clamp(Format format, uint32_t op)
{
	switch (format) {
	case Format::DXBC: return (op & 0x2000) != 0;
	case Format::DXIL: return op == 512 + 7;
	case Format::SPIRV: return op == (12 | 43 << 16);
	}
	return false;
}

// Only native comparisons have instruction overlap as independent evidence for a single example.
bool shared_colors(const Fingerprint &target, std::span<const Fingerprint> references, bool native)
{
	const auto &colors = target.semantics.colors;
	if (!target.portable || !target.semantics.input_channels)
		return false;
	const Fingerprint *first = nullptr;
	unsigned variable = 0;
	for (auto &ref : references) {
		if ((ref.format == target.format) != native || !ref.portable || ref.layout != target.layout || ref.common || ref.semantic_key)
			continue;
		if (!first)
			first = &ref;
		for (unsigned i = 0; i < colors.size(); ++i) {
			if (bool(colors[i]) != bool(ref.semantics.colors[i]))
				return false;
			if (ref.semantics.colors[i] != first->semantics.colors[i])
				variable |= 1u << i;
		}
	}
	if (!first)
		return false;
	if (native && !variable) {
		if (target.semantics.input_channels == first->semantics.input_channels &&
			(!target.semantics.family_outputs || target.semantics.family_outputs != first->semantics.family_outputs))
			return false;
		for (unsigned i = 0; i < colors.size(); ++i)
			if (colors[i] != first->semantics.colors[i])
				variable |= 1u << i;
	}
	if (!std::has_single_bit(variable))
		return false;
	unsigned shared = 0;
	for (unsigned i = 0; i < colors.size(); ++i) {
		if (!colors[i] || (variable & (1u << i)))
			continue;
		if (colors[i] != first->semantics.colors[i])
			return false;
		++shared;
	}
	return shared >= 3;
}

// FXC can combine scalar writes into a vector multiply with identity lanes.
// Only compare unmodified arithmetic this way after every color expression has matched.
bool same_dxbc_arithmetic(const Fingerprint &a, const Fingerprint &b)
{
	auto counts = [](const Fingerprint &fp) -> std::optional<std::array<size_t, 3>> {
		std::array<size_t, 3> result{};
		for (auto op : fp.distribution) {
			switch (op & 0xffffff) {
			case 0: ++result[0]; break;
			case 50: ++result[1]; break;
			case 56: ++result[2]; break;
			case 54: case 62: break; // MOV, RET
			default: return {};
			}
		}
		return result;
	};
	auto left = counts(a);
	return left && left == counts(b);
}

uint16_t overlap(const auto &a, const auto &b)
{
	size_t i = 0, j = 0, common = 0;
	while (i < a.size() && j < b.size()) {
		if (a[i] < b[j])
			++i;
		else if (b[j] < a[i])
			++j;
		else {
			++common;
			++i;
			++j;
		}
	}
	return uint16_t(1000 * common / std::max(a.size(), b.size()));
}
}

std::optional<std::vector<uint32_t>> ParseBindingSlots(std::string_view slots)
{
	std::istringstream stream{std::string(slots)};
	std::vector<uint32_t> selected;
	for (std::string word; stream >> word;) {
		std::string_view number = word;
		bool cb = number.starts_with("cb");
		if (!cb && !number.starts_with("t"))
			return {};
		number.remove_prefix(cb ? 2 : 1);
		uint32_t slot;
		auto end = number.data() + number.size();
		auto parsed = std::from_chars(number.data(), end, slot);
		if (parsed.ec != std::errc{} || parsed.ptr != end || slot >= (cb ? Binding::limit - Binding::cb_base : Binding::cb_base))
			return {};
		if (cb)
			slot += Binding::cb_base;
		if (std::ranges::contains(selected, slot))
			return {};
		selected.push_back(slot);
	}
	if (selected.empty())
		return {};
	return selected;
}

static std::optional<Binding> select_binding(const Fingerprint &reference, uint32_t slot)
{
	auto it = std::ranges::find(reference.bindings, slot, &Binding::slot);
	if (it == reference.bindings.end())
		return {};
	if (!reference.textures.reads_complete && slot < Binding::cb_base && Kind(it->shape & 255) == Kind::Texture)
		return {};
	Binding role = *it;
	for (const auto &other : reference.bindings) {
		if (other.slot == slot || !same_profile(*it, other))
			continue;
		if (!it->outputs || !other.outputs || it->outputs == other.outputs)
			return {};
		role.requires_outputs = true;
	}
	return role;
}

std::optional<std::vector<Binding>> SelectBindings(const Fingerprint &reference, std::string_view slots)
{
	auto requested = ParseBindingSlots(slots);
	if (!requested)
		return {};
	std::vector<Binding> selected;
	selected.reserve(requested->size());
	for (auto slot : *requested) {
		auto role = select_binding(reference, slot);
		if (!role)
			return {};
		selected.push_back(*role);
	}
	return selected;
}

static std::optional<uint32_t> map_binding(const Binding &source, std::span<const Binding> candidates, const TextureAccess &textures)
{
	if (!textures.reads_complete && source.slot < Binding::cb_base && Kind(source.shape & 255) == Kind::Texture)
		return {};
	const Binding *match = nullptr;
	const Binding *role = nullptr;
	unsigned profiles = 0, roles = 0;
	bool complete = true;
	for (const auto &candidate : candidates) {
		if (!same_profile(source, candidate))
			continue;
		++profiles;
		match = &candidate;
		complete &= candidate.outputs != 0;
		if (source.outputs && candidate.outputs == source.outputs) {
			role = &candidate;
			++roles;
		}
	}
	if (profiles != 1 || source.requires_outputs) {
		if (!complete || roles != 1)
			return {};
		match = role;
	}
	return match->slot;
}

std::optional<uint32_t> MapBinding(const Fingerprint &reference, const Fingerprint &target, uint32_t slot)
{
	auto role = select_binding(reference, slot);
	return role ? map_binding(*role, target.bindings, target.textures) : std::nullopt;
}

std::optional<std::vector<SlotMapping>> MapBindings(std::span<const Binding> requested, const Features &target)
{
	auto candidates = bindings(target);
	std::vector<SlotMapping> result;
	for (auto &source : requested) {
		auto physical = map_binding(source, candidates, target.textures);
		if (!physical)
			return {};
		result.push_back({source.slot, *physical});
	}
	return result;
}

std::optional<Fingerprint> Summarize(const Features &f)
{
	if (f.stage > Stage::Compute || requires_execution(f.stage) != bool(f.execution) || !f.resources_known || f.specialized ||
		!valid_operation_count(f.stage, f.operations.size()))
		return {};
	Fingerprint fp{f.format, f.stage};
	fp.access = f.access;
	fp.textures = f.textures;
	fp.texel_addresses = f.texel_addresses;
	auto mix = [](uint64_t &hash, auto value) {
		hash = fnv_64_buf(&value, sizeof(value), hash);
	};
	mix(fp.layout, f.samples);
	mix(fp.layout, f.discards);
	if (f.execution) {
		mix(fp.layout, f.stage);
		mix(fp.layout, f.execution);
	}
	uint32_t colors = 0;
	bool color_only = true;
	for (const auto *fields : {&f.inputs, &f.outputs}) {
		const bool output = fields == &f.outputs;
		const VaryingLocations varying(*fields);
		mix(fp.native, uint32_t(fields->size()));
		for (const auto &field : *fields) {
			if (!field.mask || field.scalar == Scalar::Unknown)
				return {};
			if (output && f.stage == Stage::Pixel) {
				color_only &= field.location < 8 && (f.format == Format::SPIRV ? field.index == 0 : field.semantic == "sv_target");
				if (field.mask == 15)
					++colors;
			}
			mix(fp.native, field.index);
			mix(fp.native, field.active);
			const auto standard = field.semantic == "sv_position" ? Interpolation::NoPerspective : Interpolation::Linear;
			if (field.interpolation != Interpolation::Undefined && field.interpolation != standard)
				mix(fp.layout, field.interpolation);
			fp.native = fnv_64_buf(field.semantic.c_str(), field.semantic.size() + 1, fp.native);
			if (field.semantic.starts_with("sv_") && field.semantic != "sv_target") {
				mix(fp.native, field.location);
				if (!output && f.stage == Stage::Pixel && field.semantic != "sv_position")
					fp.layout = fnv_64_buf(field.semantic.c_str(), field.semantic.size() + 1, fp.layout);
				mix(fp.native, field.mask);
				mix(fp.native, field.scalar);
				continue;
			}
			mix(fp.layout, output);
			mix(fp.layout, varying(field.location));
			mix(fp.native, field.location);
			mix(fp.layout, field.mask);
			mix(fp.layout, field.scalar);
		}
	}
	mix(fp.layout, uint32_t(f.resources.size()));
	bool texture = false, constants = false, native_only = f.execution != 0;
	std::vector<const Resource *> resources;
	resources.reserve(f.resources.size());
	for (auto &r : f.resources)
		resources.push_back(&r);
	// The common fields form a prefix so native details cannot reorder distinct portable shapes.
	std::ranges::sort(resources, {}, [](const Resource *r) {
		return std::tie(r->kind, r->dimension, r->texture_type, r->sample_count, r->bytes, r->used,
			r->dynamic, r->sampler_mode, r->depth, r->has_counter, r->globally_coherent, r->rasterizer_ordered,
			r->array_offset, r->array_count, r->element_type, r->element_bits, r->element_components, r->uniforms);
	});
	for (auto *item : resources) {
		const auto &resource = *item;
		if (resource.kind == Kind::Texture && resource.dimension == Dimension::None)
			return {};
		texture |= resource.kind == Kind::Texture;
		constants |= resource.kind == Kind::Constants;
		mix(fp.layout, resource.kind);
		mix(fp.layout, resource.dimension);
		if ((f.execution && resource.kind == Kind::Storage) || resource.texture_type == Scalar::Signed || resource.texture_type == Scalar::Unsigned)
			mix(fp.layout, resource.texture_type);
		if (resource.multisampled()) {
			mix(fp.layout, resource.sample_count);
			native_only |= f.format == Format::SPIRV;
		}
		const uint8_t uav_flags = (resource.has_counter ? 1 : 0) | (resource.globally_coherent ? 2 : 0) |
			(resource.rasterizer_ordered ? 4 : 0);
		native_only |= uav_flags || resource.depth || resource.element_type != Scalar::Unknown ||
			resource.array_offset || resource.array_count || (f.execution &&
				(resource.kind == Kind::Structured || resource.kind == Kind::Storage));
		mix(fp.native, resource.texture_type);
		mix(fp.native, uav_flags);
		mix(fp.native, resource.depth);
		mix(fp.native, resource.array_offset);
		mix(fp.native, resource.array_count);
		mix(fp.native, resource.element_type);
		mix(fp.native, resource.element_bits);
		mix(fp.native, resource.element_components);
		auto mix_arrays = [&](const std::vector<SpirvArray> &arrays) {
			mix(fp.native, uint32_t(arrays.size()));
			for (auto array : arrays) {
				mix(fp.native, array.count);
				mix(fp.native, array.stride);
			}
		};
		mix(fp.native, uint32_t(resource.uniforms.members.size()));
		for (const auto &member : resource.uniforms.members) {
			mix(fp.native, member.offset);
			mix(fp.native, member.scalar);
			mix(fp.native, member.bits);
			mix(fp.native, member.components);
			mix_arrays(member.arrays);
		}
		mix(fp.native, uint32_t(resource.uniforms.matrices.size()));
		for (const auto &matrix : resource.uniforms.matrices) {
			mix(fp.native, matrix.offset);
			mix(fp.native, matrix.stride);
			mix(fp.native, matrix.rows);
			mix(fp.native, matrix.columns);
			mix(fp.native, matrix.bits);
			mix(fp.native, matrix.row_major);
			mix_arrays(matrix.arrays);
		}
		native_only |= !resource.uniforms.matrices.empty();
		mix(fp.native, resource.sampler_mode);
		native_only |= resource.sampler_mode == ShaderSamplers::Comparison || resource.sampler_mode == ShaderSamplers::Mono;
		mix(fp.native, resource.bytes);
		mix(fp.native, resource.used.value_or(UINT32_MAX));
		mix(fp.native, uint8_t(resource.dynamic ? unsigned(*resource.dynamic) : 2));
	}
	fp.clamp = std::ranges::any_of(f.operations, [&](auto op) { return clamp(f.format, op); });
	const bool traced = f.semantics.outputs || (f.discards == 1 && f.semantics.predicates);
	fp.portable = traced && color_only && !native_only && f.stage == Stage::Pixel &&
		(colors >= 3 || (colors && f.samples && texture && constants && (fp.clamp || f.semantics.outputs)));
	fp.semantics = f.semantics;
	if (!native_only) {
		fp.common = common_key(f, resources, color_only, fp.clamp, false);
		fp.semantic_key = common_key(f, resources, color_only, fp.clamp, true);
	}
	index(fp, f.operations);
	fp.bindings = bindings(f);
	index_roles(fp);
	return fp;
}

std::string Token(const Features &f)
{
	auto fp = Summarize(f);
	if (!fp)
		return {};
	std::vector<uint32_t> words(header);
	words[0] = has_texture_access | uint32_t(f.stage) | uint32_t(f.format) << 8 | unsigned(fp->portable) << 16 | unsigned(fp->clamp) << 17;
	words[6] = fp->textures.unknown << 8 | unsigned(!fp->textures.reads_complete) << 16;
	words[1] = uint32_t(f.operations.size());
	memcpy(&words[2], &fp->layout, 8);
	memcpy(&words[4], &fp->native, 8);
	if (fp->access) {
		words[0] |= has_access;
		words.resize(header + 2);
		memcpy(&words[header], &fp->access, 8);
	}
	if (fp->common) {
		words[0] |= has_common;
		words.push_back(uint32_t(fp->common));
		words.push_back(uint32_t(fp->common >> 32));
	}
	auto append = [&](uint64_t value) {
		words.push_back(uint32_t(value));
		words.push_back(uint32_t(value >> 32));
	};
	for (unsigned i = 0; i < TextureAccess::Count; ++i)
		if (fp->textures.keys[i]) {
			words[6] |= 1u << i;
			append(fp->textures.keys[i]);
		}
	if (fp->semantics != Semantics{}) {
		words[0] |= has_semantics;
		append(fp->semantic_key);
		append(fp->semantics.coordinates);
		append(fp->semantics.branches);
		append(fp->semantics.predicates);
		append(fp->semantics.outputs);
		append(fp->semantics.family_outputs);
		words.push_back(fp->semantics.loads);
		if (fp->semantics.input_channels) {
			words[0] |= has_colors;
			words.push_back(fp->semantics.input_channels);
			for (auto color : fp->semantics.colors)
				append(color);
		}
	}
	if (fp->texel_addresses) {
		words[0] |= has_texel_addresses;
		append(fp->texel_addresses);
	}
	const auto &slots = fp->bindings;
	if (std::ranges::any_of(slots, &Binding::outputs))
		words[0] |= has_roles;
	for (auto &b : slots) {
		words[0] |= has_bindings;
		words.insert(words.end(), {b.slot, b.shape, b.reads});
		if (words[0] & has_roles)
			append(b.outputs);
	}
	words.insert(words.end(), f.operations.begin(), f.operations.end());
	words.push_back(uint32_t(fnv_64_buf(words.data(), words.size() * 4)));
	std::string token(TokenPrefix);
	constexpr char hex[] = "0123456789abcdef";
	token.reserve(token.size() + words.size() * 8);
	for (auto byte : std::as_bytes(std::span(words))) {
		token += hex[uint8_t(byte) >> 4];
		token += hex[uint8_t(byte) & 15];
	}
	return token;
}

std::optional<Fingerprint> ParseToken(std::string_view token)
{
	if (!token.starts_with(TokenPrefix) || token.size() > MaxTokenChars)
		return {};
	token.remove_prefix(TokenPrefix.size());
	if (token.size() % 8 || token.size() < (header + 4) * 8)
		return {};
	std::vector<uint32_t> words(token.size() / 8);
	for (auto &byte : std::as_writable_bytes(std::span(words))) {
		unsigned value = 0;
		for (char c : token.substr(0, 2)) {
			if (c >= '0' && c <= '9')
				value = value * 16 + c - '0';
			else if (c >= 'a' && c <= 'f')
				value = value * 16 + c - 'a' + 10;
			else
				return {};
		}
		byte = std::byte(value);
		token.remove_prefix(2);
	}
	const size_t start = header + ((words[0] & has_access) ? 2 : 0);
	const size_t texture_start = start + ((words[0] & has_common) ? 2 : 0);
	constexpr unsigned fields = (1u << TextureAccess::Count) - 1;
	const size_t semantic_start = texture_start + 2 * std::popcount(words[6] & fields);
	const size_t color_start = semantic_start + ((words[0] & has_semantics) ? semantic_words : 0);
	const size_t address_start = color_start + ((words[0] & has_colors) ? 17 : 0);
	const size_t binding_start = address_start + ((words[0] & has_texel_addresses) ? 2 : 0);
	if (!valid_operation_count(Stage(words[0] & 255), words[1]) || (words[0] & ~(has_texture_access - 1)) != has_texture_access ||
		(words[6] & ~(fields | fields << 8 | 1u << 16)) ||
		binding_start + words[1] + 1 > words.size() ||
		words.back() != uint32_t(fnv_64_buf(words.data(), (words.size() - 1) * 4)))
		return {};
	Fingerprint fp{Format((words[0] >> 8) & 255), Stage(words[0] & 255), bool(words[0] & 65536), bool(words[0] & 131072)};
	if (fp.format > Format::SPIRV || fp.stage > Stage::Compute ||
		(requires_execution(fp.stage) && (words[0] & (has_common | has_semantics | has_texel_addresses))) ||
		(fp.portable && fp.stage != Stage::Pixel))
		return {};
	memcpy(&fp.layout, &words[2], 8);
	memcpy(&fp.native, &words[4], 8);
	if (words[0] & has_access) {
		memcpy(&fp.access, &words[header], 8);
		if (!fp.access)
			return {};
	}
	if (words[0] & has_common) {
		memcpy(&fp.common, &words[start], 8);
		if (!fp.common)
			return {};
	}
	auto wide = [&](size_t i) { return words[i] | (uint64_t(words[i + 1]) << 32); };
	fp.textures.unknown = (words[6] >> 8) & fields;
	fp.textures.reads_complete = !(words[6] & (1u << 16));
	size_t pos = texture_start;
	for (unsigned i = 0; i < TextureAccess::Count; ++i)
		if (words[6] & (1u << i)) {
			fp.textures.keys[i] = wide(pos);
			if (!fp.textures.keys[i])
				return {};
			pos += 2;
		}
	if (!fp.textures.valid())
		return {};
	if (words[0] & has_texel_addresses) {
		fp.texel_addresses = wide(address_start);
		if (!fp.texel_addresses)
			return {};
	}
	if (words[0] & has_semantics) {
		fp.semantic_key = wide(semantic_start);
		auto &s = fp.semantics;
		s = {wide(semantic_start + 2), wide(semantic_start + 4), wide(semantic_start + 6),
			wide(semantic_start + 8), wide(semantic_start + 10), words[semantic_start + 12]};
		if (s == Semantics{} || bool(s.loads) != bool(s.coordinates) || s.loads > words[1] ||
				(s.family_outputs && (!s.outputs || fp.stage != Stage::Pixel)) ||
				(s.branches && fp.stage != Stage::Vertex) || (s.predicates && fp.stage != Stage::Pixel))
			return {};
	}
	if (words[0] & has_colors) {
		if (!fp.portable || !fp.semantics.outputs || !words[color_start])
			return {};
		fp.semantics.input_channels = words[color_start];
		for (size_t i = 0; i < fp.semantics.colors.size(); ++i)
			fp.semantics.colors[i] = wide(color_start + 1 + 2 * i);
	}
	const size_t extra = words.size() - binding_start - words[1] - 1;
	const size_t stride = words[0] & has_roles ? 5 : 3;
	if (bool(words[0] & has_bindings) != bool(extra) || extra % stride || extra > stride * Binding::limit)
		return {};
	for (size_t i = binding_start; i < binding_start + extra; i += stride) {
		if (words[i] >= Binding::limit || !words[i + 1] || (!fp.bindings.empty() && fp.bindings.back().slot >= words[i]))
			return {};
		fp.bindings.push_back({words[i], words[i + 1], words[i + 2], stride == 5 ? wide(i + 3) : 0});
	}
	if (bool(words[0] & has_roles) != std::ranges::any_of(fp.bindings, &Binding::outputs))
		return {};
	auto operations = std::span(words).subspan(binding_start + extra, words[1]);
	if ((fp.portable && !fp.semantics.outputs && !fp.semantics.predicates) || fp.clamp != std::ranges::any_of(operations, [&](auto op) { return clamp(fp.format, op); }))
		return {};
	index(fp, operations);
	index_roles(fp);
	return fp;
}

Result Compare(const Fingerprint &target, std::span<const Fingerprint> references, Mode mode)
{
	const bool native = std::ranges::any_of(references, [&](const auto &ref) {
		return ref.format == target.format && ref.stage == target.stage;
	});
	const bool family_colors = mode == Mode::Family && !target.common && !target.semantic_key &&
		shared_colors(target, references, native);
	Result best{Decision::Insufficient};
	for (const auto &ref : references) {
		if (ref.stage != target.stage || (ref.format == target.format) != native)
			continue;
		const auto &a = ref.semantics, &b = target.semantics;
		const bool tint = native && mode == Mode::Family && !a.input_channels && !b.input_channels &&
			a.family_outputs && a.family_outputs == b.family_outputs;
		if (ref.textures.conflicts(target.textures) || conflicting_roles(ref, target) ||
			ref.texel_addresses != target.texel_addresses || a.coordinates != b.coordinates ||
			a.branches != b.branches || a.predicates != b.predicates || (!family_colors && !tint && a.outputs != b.outputs)) {
			if (best.decision == Decision::Insufficient)
				best.decision = Decision::Structure;
			continue;
		}
		if (!native && (ref.semantic_key || target.semantic_key)) {
			if (ref.semantic_key == target.semantic_key)
				return {Decision::Common};
			continue;
		}
		if (!native && ref.common && ref.common == target.common)
			return {Decision::Common};
		if (!native && (ref.common || target.common || !target.portable || !ref.portable))
			continue;
		if (target.layout != ref.layout || (native && (target.native != ref.native ||
				target.constant_reads != ref.constant_reads || (ref.access && ref.access != target.access))) ||
			(mode == Mode::Strict && target.clamp != ref.clamp)) {
			if (best.decision == Decision::Insufficient)
				best.decision = Decision::Structure;
			continue;
		}
		if (!native)
			return {Decision::Common};
		Result result{Decision::Operations, overlap(target.distribution, ref.distribution), overlap(target.triples, ref.triples)};
		const bool similar = mode == Mode::Strict ? result.operations == 1000 && result.triples >= 900 :
			result.operations >= 750 && result.triples >= 625;
		if (similar || (family_colors && target.format == Format::DXBC && a.family_outputs &&
				a.family_outputs == b.family_outputs && same_dxbc_arithmetic(ref, target))) {
			result.decision = Decision::Native;
			return result;
		}
		if (best.decision != Decision::Operations || std::tie(result.operations, result.triples) > std::tie(best.operations, best.triples))
			best = result;
	}
	return best;
}
}
