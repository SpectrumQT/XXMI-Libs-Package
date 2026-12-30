#include "Selector.h"
#include <algorithm>
#include <charconv>
#include <sstream>
#include <format>
#include <ranges>
#include "Fnv.h"

namespace ShaderFingerprint {
namespace {
constexpr std::string_view family_prefix = "sff1-";

bool number(std::string_view field, std::optional<uint32_t> &out)
{
	uint32_t value;
	const auto parsed = std::from_chars(field.data(), field.data() + field.size(), value);
	if (parsed.ec != std::errc{} || parsed.ptr != field.data() + field.size() || out)
		return false;
	out = value;
	return true;
}
}

std::string FamilyToken(std::span<const std::string> tokens)
{
	std::string result(family_prefix);
	for (const auto &token : tokens) {
		if (!token.starts_with(TokenPrefix))
			return {};
		result.append(token, TokenPrefix.size());
		result += '.';
	}
	return result + std::format("{:016x}", fnv_64_buf(result.data(), result.size()));
}

std::optional<Selector> ParseSelector(std::span<const std::string> tokens, std::string_view mode,
	std::string_view outputs, std::string_view resources, std::string_view declared, std::string_view used,
	std::optional<uint64_t> hash)
{
	Selector rule;
	rule.hash = hash;
	if (mode == "family")
		rule.mode = Mode::Family;
	else if (mode != "strict")
		return {};
	if (tokens.empty() || tokens.size() > 64)
		return {};
	std::vector<std::string> family;
	if (tokens.front().starts_with(family_prefix)) {
		if (rule.mode != Mode::Family || tokens.size() != 1 || tokens.front().size() > 64 * MaxTokenChars + 21)
			return {};
		const auto &token = tokens.front();
		const auto end = token.rfind('.');
		if (end == std::string::npos || token.size() - end != 17)
			return {};
		for (auto part : std::string_view(token).substr(family_prefix.size(), end - family_prefix.size()) | std::views::split('.')) {
			if (family.size() == 64 || part.empty() || part.size() > MaxTokenChars - TokenPrefix.size())
				return {};
			family.emplace_back(TokenPrefix).append(part.begin(), part.end());
		}
		if (family.empty() || FamilyToken(family) != token)
			return {};
		tokens = family;
	}
	std::vector<std::string_view> unique(tokens.begin(), tokens.end());
	std::ranges::sort(unique);
	unique.erase(std::ranges::unique(unique).begin(), unique.end());
	// The first reference defines the logical slots for map_resources.
	std::iter_swap(unique.begin(), std::ranges::find(unique, tokens.front()));
	for (auto token : unique) {
		auto reference = ParseToken(token);
		if (!reference || (!rule.references.empty() && rule.references.front().stage != reference->stage))
			return {};
		rule.references.push_back(std::move(*reference));
	}
	if (!outputs.empty() && rule.references.front().stage != Stage::Pixel)
		return {};
	if (!ParseConstraints(rule, outputs, resources, declared, used))
		return {};
	return rule;
}

bool ParseConstraints(Layout &rule, std::string_view outputs, std::string_view resources,
	std::string_view declared, std::string_view used)
{
	std::string word;
	std::istringstream fields{std::string(outputs)};
	while (fields >> word) {
		if (word.size() < 4 || word[0] != 'o' || word[1] < '0' || word[1] > '7' || word[2] != '.')
			return {};
		auto &mask = rule.outputs[word[1] - '0'];
		if (mask)
			return {};
		for (char c : std::string_view(word).substr(3)) {
			auto i = std::string_view("xyzw").find(c);
			if (i == std::string_view::npos || (mask & (1u << i)))
				return {};
			mask |= uint8_t(1u << i);
		}
	}
	std::istringstream bindings{std::string(resources)};
	while (bindings >> word) {
		constexpr std::string_view names[] = {"cb", "sampler", "texture", "structured", "raw", "storage"};
		auto split = word.find('=');
		auto name = std::ranges::find(names, word.substr(0, split));
		if (split == std::string::npos || name == std::end(names) ||
			!number(std::string_view(word).substr(split + 1), rule.counts[name - names]))
			return {};
	}
	if ((!declared.empty() && !number(declared, rule.declared)) || (!used.empty() && !number(used, rule.used)) ||
		(rule.declared && rule.used && *rule.used > *rule.declared))
		return {};
	return true;
}

bool Selector::matches_layout(const Features &f) const
{
	return references.front().stage == f.stage && Layout::matches_layout(f);
}

bool Layout::matches_layout(const Features &f) const
{
	for (size_t i = 0; i < outputs.size(); ++i) {
		if (outputs[i] && !std::ranges::any_of(f.outputs, [&](const auto &field) {
			return field.location == i && field.mask == outputs[i];
		}))
			return false;
	}
	for (size_t i = 0; i < counts.size(); ++i)
		if (counts[i] && (!f.resources_known || std::ranges::count(f.resources, Kind(i), &Resource::kind) != *counts[i]))
			return false;
	return (!declared && !used) || (f.resources_known && std::ranges::any_of(f.resources, [&](const Resource &r) {
		return r.kind == Kind::Constants && (!declared || (r.bytes && r.bytes == declared)) && (!used || r.used == used);
	}));
}

bool Selector::matches(const Record &record, const Fingerprint &target) const
{
	return matches_layout(record.features) && (hash == record.hash || Compare(target, references, mode).accepted());
}

Rules::Rules(std::vector<Selector> input) : selectors(std::move(input))
{
	for (size_t id = 0; id < selectors.size(); ++id) {
		auto &rule = selectors[id];
		for (auto &ref : rule.references) {
			by_layout.emplace(ref.layout, id);
			if (ref.common)
				by_common.emplace(ref.common, id);
			if (ref.semantic_key)
				by_semantic.emplace(ref.semantic_key, id);
		}
		if (rule.hash)
			by_hash.emplace(*rule.hash, id);
	}
}

std::vector<size_t> Rules::match(const Record &record, const Fingerprint &target) const
{
	std::vector<size_t> ids;
	for (auto [i, end] = by_layout.equal_range(target.layout); i != end; ++i)
		ids.push_back(i->second);
	for (auto [i, end] = by_common.equal_range(target.common); i != end; ++i)
		ids.push_back(i->second);
	for (auto [i, end] = by_semantic.equal_range(target.semantic_key); i != end; ++i)
		ids.push_back(i->second);
	for (auto [i, end] = by_hash.equal_range(record.hash); i != end; ++i)
		ids.push_back(i->second);
	std::ranges::sort(ids);
	ids.erase(std::ranges::unique(ids).begin(), ids.end());
	std::erase_if(ids, [&](size_t id) { return !selectors[id].matches(record, target); });
	return ids;
}
}
