#include "RuleGeneration.h"
#include <algorithm>
#include <format>
#include <stdexcept>

namespace ShaderFingerprint {

std::string FormatOutputs(const std::array<uint8_t, 8> &outputs)
{
	std::string fields;
	for (size_t i = 0; i < outputs.size(); ++i) {
		if (!outputs[i])
			continue;
		fields += std::format("{}o{}.", fields.empty() ? "" : " ", i);
		for (unsigned bit = 0; bit < 4; ++bit)
			if (outputs[i] & (1u << bit))
				fields += "xyzw"[bit];
	}
	return fields;
}

GeneratedRule GenerateRule(Mode mode, std::span<const Example> examples)
{
	if (examples.empty())
		throw std::runtime_error("missing examples");
	const auto stage = examples.front().record.features.stage;
	std::vector<std::string> tokens;
	std::array<uint8_t, 8> outputs{};
	std::array<std::optional<uint32_t>, 6> counts;
	std::optional<uint32_t> bytes, used;
	for (const auto &example : examples) {
		auto &f = example.record.features;
		if (f.stage != stage)
			throw std::runtime_error("mixed shader stages");
		if (example.label != Label::Include)
			continue;
		if (!example.fingerprint)
			throw std::runtime_error("unsupported inclusion");
		std::array<uint8_t, 8> masks{};
		for (const auto &field : f.outputs)
			if (stage == Stage::Pixel && field.location < masks.size())
				masks[field.location] = field.mask;
		if (tokens.empty())
			outputs = masks;
		else
			for (size_t i = 0; i < masks.size(); ++i)
				if (outputs[i] != masks[i])
					outputs[i] = 0;
		for (size_t i = 0; i < counts.size(); ++i) {
			const auto count = uint32_t(std::ranges::count(f.resources, Kind(i), &Resource::kind));
			if (tokens.empty())
				counts[i] = count;
			else if (count != counts[i])
				counts[i].reset();
		}
		if (counts[0] == 1u) {
			auto &cb = *std::ranges::find(f.resources, Kind::Constants, &Resource::kind);
			if (tokens.empty()) {
				bytes = cb.bytes;
				used = cb.used;
			} else {
				if (bytes != cb.bytes)
					bytes.reset();
				if (used != cb.used)
					used.reset();
			}
		} else {
			bytes.reset();
			used.reset();
		}
		tokens.push_back(Token(f));
	}
	if (tokens.empty())
		throw std::runtime_error("missing supported inclusions");
	std::ranges::sort(tokens);
	tokens.erase(std::ranges::unique(tokens).begin(), tokens.end());
	if (tokens.size() > 64)
		throw std::runtime_error("split this stage into families of at most 64 distinct references");

	auto fields = FormatOutputs(outputs);
	std::string resources;
	constexpr std::string_view names[] = {"cb", "sampler", "texture", "structured", "raw", "storage"};
	for (size_t i = 0; i < counts.size(); ++i)
		if (counts[i].value_or(0))
			resources += std::format("{}{}={}", resources.empty() ? "" : " ", names[i], *counts[i]);
	const auto declared = bytes.value_or(0) ? std::to_string(*bytes) : "";
	const auto accessed = used ? std::to_string(*used) : "";
	const bool family = mode == Mode::Family;
	const auto name = family ? "family" : "strict";
	if (family)
		tokens = {FamilyToken(tokens)};
	auto rule = ParseSelector(tokens, name, fields, resources, declared, accessed, {});
	if (!rule)
		throw std::runtime_error("generated selector failed to parse");
	GeneratedRule generated;
	for (const auto &example : examples) {
		Result result{Decision::Insufficient};
		if (example.fingerprint)
			result = rule->matches_layout(example.record.features) ? Compare(*example.fingerprint, rule->references, mode) : Result{Decision::Structure};
		generated.results.push_back(result);
		if (example.label == Label::Include)
			generated.valid &= result.accepted();
		if (example.label == Label::Exclude) {
			generated.valid &= !result.accepted() && result.decision != Decision::Insufficient;
			generated.tested_exclusions = true;
		}
	}
	generated.selector = std::move(*rule);
	auto &ini = generated.body;
	ini = std::format("match_mode = {}\n", name);
	for (const auto &token : tokens)
		ini += "match_fingerprint = " + token + "\n";
	if (!fields.empty())
		ini += "match_outputs = " + fields + "\n";
	if (!resources.empty())
		ini += "match_resources = " + resources + "\n";
	if (!declared.empty())
		ini += "match_cb_bytes = " + declared + "\n";
	if (!accessed.empty())
		ini += "match_cb_used = " + accessed + "\n";
	generated.outputs = std::move(fields);
	generated.resources = std::move(resources);
	return generated;
}

}
