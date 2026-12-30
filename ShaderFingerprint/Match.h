#pragma once

#include "Features.h"

namespace ShaderFingerprint {

enum class Mode { Strict, Family };
enum class Decision { Insufficient, Structure, Operations, Native, Common };

struct Binding {
	uint32_t slot, shape, reads;
	uint64_t outputs = 0;
	bool requires_outputs = false;
	static constexpr uint32_t cb_base = 128, limit = cb_base + 14;
};

struct SlotMapping {
	uint32_t logical, physical;
};

struct TextureRole {
	uint32_t shape, reads;
	uint64_t outputs;
	auto operator<=>(const TextureRole &) const = default;
};

struct Fingerprint {
	Format format;
	Stage stage;
	bool portable, clamp;
	uint64_t layout, native;
	uint64_t access = 0;
	TextureAccess textures;
	uint64_t texel_addresses = 0;
	uint32_t constant_reads = 0;
	uint64_t common = 0;
	Semantics semantics;
	uint64_t semantic_key = 0;
	std::vector<Binding> bindings;
	std::vector<TextureRole> roles;
	std::vector<uint32_t> distribution;
	std::vector<uint64_t> triples;
};

struct Result {
	Decision decision;
	uint16_t operations = 0;
	uint16_t triples = 0;
	bool accepted() const { return decision == Decision::Native || decision == Decision::Common; }
};

inline constexpr std::string_view TokenPrefix = "sfp1-";
constexpr size_t MaxTokenChars = TokenPrefix.size() + (41 + 2 * TextureAccess::Count + Binding::limit * 5 + MaxComputeInstructions) * 8;
std::optional<std::vector<uint32_t>> ParseBindingSlots(std::string_view slots);
std::optional<uint32_t> MapBinding(const Fingerprint &reference, const Fingerprint &target, uint32_t slot);
std::optional<std::vector<SlotMapping>> MapBindings(std::span<const Binding> requested, const Features &target);
std::optional<std::vector<Binding>> SelectBindings(const Fingerprint &reference, std::string_view slots);
std::optional<Fingerprint> Summarize(const Features &features);
std::string Token(const Features &features);
std::optional<Fingerprint> ParseToken(std::string_view token);
Result Compare(const Fingerprint &target, std::span<const Fingerprint> references, Mode mode);

}
