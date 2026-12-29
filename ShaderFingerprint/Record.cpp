#include "Record.h"
#include "../ThirdPartyLibs/nlohmann/json.hpp"
#include <algorithm>
#include <set>
#include <tuple>

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(SpirvArray, count, stride)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(SpirvUniform, offset, scalar, bits, components, arrays)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(SpirvMatrix, offset, stride, rows, columns, bits, row_major, arrays)

namespace ShaderFingerprint {

constexpr int record_version = 1;

inline void to_json(nlohmann::json &document, const Interface &field)
{
	document = {{"location", field.location}, {"mask", field.mask}, {"scalar", field.scalar},
		{"semantic", field.semantic}, {"index", field.index}, {"active", field.active}};
	if (field.interpolation != Interpolation::Undefined)
		document["interpolation"] = field.interpolation;
}

inline void from_json(const nlohmann::json &document, Interface &field)
{
	document.at("location").get_to(field.location);
	document.at("mask").get_to(field.mask);
	document.at("scalar").get_to(field.scalar);
	document.at("semantic").get_to(field.semantic);
	document.at("index").get_to(field.index);
	document.at("active").get_to(field.active);
	field.interpolation = document.value("interpolation", Interpolation::Undefined);
}

inline void to_json(nlohmann::json &document, const Resource &resource)
{
	document = {{"kind", resource.kind}, {"dimension", resource.dimension}, {"space", resource.space},
		{"slot", resource.slot}, {"bytes", resource.bytes}, {"used", resource.used}, {"dynamic", resource.dynamic}};
	if (resource.sampler_mode != ShaderSamplers::None)
		document["sampler_mode"] = resource.sampler_mode;
	if (resource.texture_type != Scalar::Unknown)
		document["texture_type"] = resource.texture_type;
	if (resource.sample_count)
		document["sample_count"] = resource.sample_count;
	if (resource.has_counter)
		document["has_counter"] = true;
	if (resource.globally_coherent)
		document["globally_coherent"] = true;
	if (resource.rasterizer_ordered)
		document["rasterizer_ordered"] = true;
	if (resource.depth)
		document["depth"] = true;
	if (resource.element_type != Scalar::Unknown) {
		document["element_type"] = resource.element_type;
		document["element_bits"] = resource.element_bits;
		document["element_components"] = resource.element_components;
	}
	if (!resource.uniforms.members.empty())
		document["members"] = resource.uniforms.members;
	if (!resource.uniforms.matrices.empty())
		document["matrices"] = resource.uniforms.matrices;
	if (resource.array_offset)
		document["array_offset"] = resource.array_offset;
	if (resource.array_count)
		document["array_count"] = resource.array_count;
}

inline void from_json(const nlohmann::json &document, Resource &resource)
{
	document.at("kind").get_to(resource.kind);
	document.at("dimension").get_to(resource.dimension);
	document.at("space").get_to(resource.space);
	document.at("slot").get_to(resource.slot);
	document.at("bytes").get_to(resource.bytes);
	resource.sampler_mode = document.value("sampler_mode", ShaderSamplers::None);
	resource.texture_type = document.value("texture_type", Scalar::Unknown);
	resource.sample_count = document.value("sample_count", uint8_t{});
	resource.has_counter = document.value("has_counter", false);
	resource.globally_coherent = document.value("globally_coherent", false);
	resource.rasterizer_ordered = document.value("rasterizer_ordered", false);
	resource.depth = document.value("depth", false);
	resource.element_type = document.value("element_type", Scalar::Unknown);
	resource.element_bits = document.value("element_bits", uint8_t{});
	resource.element_components = document.value("element_components", uint8_t{});
	if (document.contains("members"))
		document.at("members").get_to(resource.uniforms.members);
	if (document.contains("matrices"))
		document.at("matrices").get_to(resource.uniforms.matrices);
	resource.array_offset = document.value("array_offset", 0u);
	resource.array_count = document.value("array_count", 0u);
	if (!document.at("used").is_null())
		resource.used = document.at("used").get<uint32_t>();
	if (!document.at("dynamic").is_null())
		resource.dynamic = document.at("dynamic").get<bool>();
}

inline void to_json(nlohmann::json &document, const ResourceUse &use)
{
	document = {{"kind", use.kind}, {"space", use.space}, {"binding", use.binding}, {"slot", use.slot}, {"reads", use.reads}};
	if (use.outputs)
		document["outputs"] = use.outputs;
}

inline void from_json(const nlohmann::json &document, ResourceUse &use)
{
	document.at("kind").get_to(use.kind);
	document.at("space").get_to(use.space);
	document.at("binding").get_to(use.binding);
	document.at("slot").get_to(use.slot);
	document.at("reads").get_to(use.reads);
	use.outputs = document.value("outputs", uint64_t{});
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Semantics, coordinates, branches, predicates, outputs, family_outputs, loads, input_channels, colors)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(TextureAccess, keys, unknown, reads_complete)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Features, format, stage, inputs, outputs, resources, operations, textures,
	samples, discards, resources_known, specialized)
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Record, id, hash, entry, features)

std::string Encode(const Record &record)
{
	nlohmann::json document = record;
	if (record.features.execution)
		document["features"]["execution"] = record.features.execution;
	if (record.features.access)
		document["features"]["access"] = record.features.access;
	if (record.features.texel_addresses)
		document["features"]["texel_addresses"] = record.features.texel_addresses;
	if (!record.features.uses.empty())
		document["features"]["uses"] = record.features.uses;
	if (record.features.semantics != Semantics{})
		document["features"]["semantics"] = record.features.semantics;
	document["version"] = record_version;
	return document.dump();
}

std::optional<Record> Decode(std::string_view text)
{
	if (text.size() > MaxRecordBytes)
		return {};
	try {
		auto document = nlohmann::json::parse(text);
		if (document.at("version") != record_version)
			return {};
		auto record = document.get<Record>();
		auto &f = record.features;
		if (!f.textures.valid())
			return {};
		f.execution = document.at("features").value("execution", uint64_t{});
		if (f.execution && !requires_execution(f.stage))
			return {};
		f.access = document.at("features").value("access", uint64_t{});
		f.texel_addresses = document.at("features").value("texel_addresses", uint64_t{});
		if (f.texel_addresses && requires_execution(f.stage))
			return {};
		if (document.at("features").contains("semantics")) {
			document.at("features").at("semantics").get_to(f.semantics);
			const auto &s = f.semantics;
			if (bool(s.loads) != bool(s.coordinates) || s.loads > f.operations.size() ||
				(s.branches && f.stage != Stage::Vertex) || (s.predicates && !f.discards) ||
				(s.outputs && f.discards) || (s.family_outputs && (!s.outputs || f.stage != Stage::Pixel)) ||
				(bool(s.input_channels) != (s.colors != Semantics{}.colors)) ||
				(s.input_channels && (!s.outputs || f.stage != Stage::Pixel || !f.resources.empty())))
				return {};
		}
		if (document.at("features").contains("uses"))
			document.at("features").at("uses").get_to(f.uses);
		if (f.uses.size() > f.resources.size())
			return {};
		if (!f.uses.empty()) {
			std::set<std::tuple<Kind, uint32_t, uint32_t>> declarations;
			for (auto &r : f.resources)
				declarations.emplace(r.kind, r.space, r.slot);
			for (auto &u : f.uses)
				if (!declarations.erase({u.kind, u.space, u.binding}) ||
					(f.format != Format::SPIRV && (u.kind != Kind::Texture || u.slot != u.binding || u.space)) ||
					(u.kind != Kind::Texture && (u.reads || u.outputs || (u.kind != Kind::Constants && u.kind != Kind::Structured))) ||
					(u.reads >> 16) + (u.reads & 0xffff) > f.operations.size())
					return {};
		}
		if (!record.id || f.format > Format::SPIRV || f.stage > Stage::Compute ||
			(f.format == Format::SPIRV) != !record.entry.empty() || record.entry.contains('\0') ||
			f.operations.empty() || f.discards > f.operations.size() || f.samples > f.operations.size())
			return {};
		for (const auto *fields : {&f.inputs, &f.outputs}) {
			if (!std::ranges::is_sorted(*fields))
				return {};
			for (const auto &field : *fields)
				if (field.scalar > Scalar::Unsigned || field.mask > 15 || (field.active & ~field.mask) || (!field.mask && field.scalar != Scalar::Unknown) ||
					field.interpolation > Interpolation::NoPerspectiveSample ||
					(field.interpolation != Interpolation::Undefined && (fields != &f.inputs || f.stage != Stage::Pixel)))
					return {};
		}
		if (!std::ranges::is_sorted(f.resources))
			return {};
		for (const auto &resource : f.resources)
			if (resource.kind > Kind::Storage || resource.dimension > Dimension::CubeArray ||
				resource.sampler_mode > ShaderSamplers::Mono ||
				resource.texture_type > Scalar::Unsigned ||
				(resource.sample_count && (f.format == Format::SPIRV || resource.kind != Kind::Texture || !resource.multisampled())) ||
				((resource.has_counter || resource.globally_coherent || resource.rasterizer_ordered) &&
					(f.format == Format::SPIRV || resource.kind != Kind::Storage)) ||
				(resource.depth && (f.format != Format::SPIRV || resource.kind != Kind::Texture)) ||
				((!resource.uniforms.members.empty() || !resource.uniforms.matrices.empty()) &&
					(f.format != Format::SPIRV || (resource.kind != Kind::Constants &&
						(!f.execution || (resource.kind != Kind::Structured && resource.kind != Kind::Storage))))) ||
				(resource.element_type != Scalar::Unknown && (resource.element_type > Scalar::Unsigned ||
					resource.element_components < 1 || resource.element_components > 4 ||
					(resource.element_bits != 8 && resource.element_bits != 16 && resource.element_bits != 32 && resource.element_bits != 64))) ||
				((resource.array_offset || resource.array_count || resource.element_type != Scalar::Unknown) && (f.format != Format::SPIRV ||
					(resource.kind != Kind::Storage && resource.kind != Kind::Structured))) ||
				(resource.texture_type != Scalar::Unknown && resource.kind != Kind::Texture && resource.kind != Kind::Storage) ||
				(resource.sampler_mode != ShaderSamplers::None && (resource.kind != Kind::Sampler ||
					(f.format == Format::SPIRV && resource.sampler_mode != ShaderSamplers::Comparison))))
				return {};
		// The JSON decoder accepts narrowing numeric conversions and duplicate keys.
		if (Encode(record) != text)
			return {};
		return record;
	} catch (const nlohmann::json::exception &) {
		return {};
	}
}

}
