#include "Match.h"
#include "Fnv.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <tuple>

namespace ShaderFingerprint {
namespace {
static_assert(std::endian::native == std::endian::little);
constexpr size_t header = 6;
constexpr uint32_t has_access = 1u << 18;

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

std::optional<Fingerprint> Summarize(const Features &f)
{
	if ((f.stage != Stage::Vertex && f.stage != Stage::Pixel) || !f.resources_known || f.specialized ||
		f.operations.size() < 5 || f.operations.size() > MaxInstructions)
		return {};
	Fingerprint fp{f.format, f.stage};
	fp.access = f.access;
	auto mix = [](uint64_t &hash, auto value) {
		hash = fnv_64_buf(&value, sizeof(value), hash);
	};
	mix(fp.layout, f.samples);
	mix(fp.layout, f.discards);
	uint32_t colors = 0;
	bool color_only = true;
	for (const auto *fields : {&f.inputs, &f.outputs}) {
		const bool output = fields == &f.outputs;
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
			// Preserve the v1 encoding for ordinary linear inputs and SV_Position.
			const auto standard = field.semantic == "sv_position" ? Interpolation::NoPerspective : Interpolation::Linear;
			if (field.interpolation != Interpolation::Undefined && field.interpolation != standard)
				mix(fp.layout, field.interpolation);
			fp.native = fnv_64_buf(field.semantic.c_str(), field.semantic.size() + 1, fp.native);
			if (field.semantic.starts_with("sv_") && field.semantic != "sv_target") {
				if (!output && f.stage == Stage::Pixel && field.semantic != "sv_position")
					fp.layout = fnv_64_buf(field.semantic.c_str(), field.semantic.size() + 1, fp.layout);
				mix(fp.native, field.mask);
				mix(fp.native, field.scalar);
				continue;
			}
			mix(fp.layout, output);
			mix(fp.layout, field.location);
			mix(fp.layout, field.mask);
			mix(fp.layout, field.scalar);
		}
	}
	mix(fp.layout, uint32_t(f.resources.size()));
	bool texture = false, constants = false, native_only = false;
	for (const auto &resource : f.resources) {
		if (resource.kind == Kind::Texture && resource.dimension == Dimension::None)
			return {};
		texture |= resource.kind == Kind::Texture;
		constants |= resource.kind == Kind::Constants;
		mix(fp.layout, resource.kind);
		mix(fp.layout, resource.dimension);
		if (resource.texture_type == Scalar::Signed || resource.texture_type == Scalar::Unsigned)
			mix(fp.layout, resource.texture_type);
		if (resource.multisampled()) {
			mix(fp.layout, resource.sample_count);
			native_only |= f.format == Format::SPIRV;
		}
		const uint8_t uav_flags = (resource.has_counter ? 1 : 0) | (resource.globally_coherent ? 2 : 0) |
			(resource.rasterizer_ordered ? 4 : 0);
		if (uav_flags) {
			mix(fp.native, uav_flags);
			native_only = true;
		}
		if (resource.depth) {
			mix(fp.native, resource.depth);
			native_only = true;
		}
		if (resource.element_type != Scalar::Unknown || resource.array_offset || resource.array_count) {
			mix(fp.native, resource.array_offset);
			mix(fp.native, resource.array_count);
			mix(fp.native, resource.element_type);
			mix(fp.native, resource.element_bits);
			mix(fp.native, resource.element_components);
			native_only = true;
		}
		auto mix_arrays = [&](const std::vector<SpirvArray> &arrays) {
			mix(fp.native, uint32_t(arrays.size()));
			for (auto array : arrays) {
				mix(fp.native, array.count);
				mix(fp.native, array.stride);
			}
		};
		if (!resource.uniforms.members.empty()) {
			mix(fp.native, uint32_t(resource.uniforms.members.size()));
			for (const auto &member : resource.uniforms.members) {
				mix(fp.native, member.offset);
				mix(fp.native, member.scalar);
				mix(fp.native, member.bits);
				mix(fp.native, member.components);
				mix_arrays(member.arrays);
			}
		}
		if (!resource.uniforms.matrices.empty()) {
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
			native_only = true;
		}
		if (resource.sampler_mode == ShaderSamplers::Comparison || resource.sampler_mode == ShaderSamplers::Mono) {
			mix(fp.native, resource.sampler_mode);
			native_only = true;
		}
		mix(fp.native, resource.bytes);
		mix(fp.native, resource.used.value_or(UINT32_MAX));
		mix(fp.native, uint8_t(resource.dynamic ? unsigned(*resource.dynamic) : 2));
	}
	fp.clamp = std::ranges::any_of(f.operations, [&](auto op) { return clamp(f.format, op); });
	fp.portable = color_only && !native_only && f.stage == Stage::Pixel &&
		(colors >= 3 || (colors && f.samples && texture && constants && fp.clamp));
	index(fp, f.operations);
	return fp;
}

std::string Token(const Features &f)
{
	auto fp = Summarize(f);
	if (!fp)
		return {};
	std::vector<uint32_t> words(header);
	words[0] = uint32_t(f.stage) | uint32_t(f.format) << 8 | unsigned(fp->portable) << 16 | unsigned(fp->clamp) << 17;
	words[1] = uint32_t(f.operations.size());
	memcpy(&words[2], &fp->layout, 8);
	memcpy(&words[4], &fp->native, 8);
	if (fp->access) {
		words[0] |= has_access;
		words.resize(header + 2);
		memcpy(&words[header], &fp->access, 8);
	}
	words.insert(words.end(), f.operations.begin(), f.operations.end());
	words.push_back(uint32_t(fnv_64_buf(words.data(), words.size() * 4)));
	std::string token = "sfp1-";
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
	if (!token.starts_with("sfp1-") || token.size() > MaxTokenChars)
		return {};
	token.remove_prefix(5);
	if (token.size() % 8 || token.size() < (header + 6) * 8)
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
	if (words.back() != uint32_t(fnv_64_buf(words.data(), (words.size() - 1) * 4)) ||
		words[1] < 5 || words[1] > MaxInstructions || words[1] != words.size() - start - 1 || (words[0] >> 19))
		return {};
	Fingerprint fp{Format((words[0] >> 8) & 255), Stage(words[0] & 255), bool(words[0] & 65536), bool(words[0] & 131072)};
	if (fp.format > Format::SPIRV || (fp.stage != Stage::Pixel && fp.stage != Stage::Vertex) ||
		(fp.portable && fp.stage != Stage::Pixel))
		return {};
	memcpy(&fp.layout, &words[2], 8);
	memcpy(&fp.native, &words[4], 8);
	if (words[0] & has_access) {
		memcpy(&fp.access, &words[header], 8);
		if (!fp.access)
			return {};
	}
	auto operations = std::span(words).subspan(start, words[1]);
	if (fp.clamp != std::ranges::any_of(operations, [&](auto op) { return clamp(fp.format, op); }))
		return {};
	index(fp, operations);
	return fp;
}

Result Compare(const Fingerprint &target, std::span<const Fingerprint> references, Mode mode)
{
	const bool native = std::ranges::any_of(references, [&](const auto &ref) {
		return ref.format == target.format && ref.stage == target.stage;
	});
	Result best{Decision::Insufficient};
	for (const auto &ref : references) {
		if (ref.stage != target.stage || (ref.format == target.format) != native)
			continue;
		if (!native && (!target.portable || !ref.portable))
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
		if (mode == Mode::Strict ? result.operations == 1000 && result.triples >= 900 :
				result.operations >= 750 && result.triples >= 625) {
			result.decision = Decision::Native;
			return result;
		}
		if (best.decision != Decision::Operations || std::tie(result.operations, result.triples) > std::tie(best.operations, best.triples))
			best = result;
	}
	return best;
}
}
