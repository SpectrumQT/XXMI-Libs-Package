#pragma once

#include "Match.h"
#include "Record.h"
#include <array>
#include <unordered_map>

namespace ShaderFingerprint {

struct Layout {
	std::array<uint8_t, 8> outputs{};
	std::array<std::optional<uint32_t>, 6> counts;
	std::optional<uint32_t> declared, used;
	bool matches_layout(const Features &features) const;
};

bool ParseConstraints(Layout &layout, std::string_view outputs, std::string_view resources,
	std::string_view declared, std::string_view used);

struct Selector : Layout {
	Mode mode = Mode::Strict;
	std::optional<uint64_t> hash;
	std::vector<Fingerprint> references;
	bool matches_layout(const Features &features) const;
	bool matches(const Record &record, const Fingerprint &target) const;
};

std::string FamilyToken(std::span<const std::string> tokens);

std::optional<Selector> ParseSelector(std::span<const std::string> tokens, std::string_view mode,
	std::string_view outputs, std::string_view resources, std::string_view declared, std::string_view used,
	std::optional<uint64_t> hash);

class Rules {
	std::vector<Selector> selectors;
	std::unordered_multimap<uint64_t, size_t> by_layout, by_common, by_semantic, by_hash;
public:
	explicit Rules(std::vector<Selector> selectors);
	std::vector<size_t> match(const Record &record, const Fingerprint &target) const;
};

}
