#pragma once

#include "Features.h"

namespace ShaderFingerprint {

enum class Mode { Strict, Family };
enum class Decision { Insufficient, Structure, Operations, Native, Common };

struct Fingerprint {
	Format format;
	Stage stage;
	bool portable, clamp;
	uint64_t layout, native;
	uint64_t access = 0;
	uint32_t constant_reads = 0;
	std::vector<uint32_t> distribution;
	std::vector<uint64_t> triples;
};

struct Result {
	Decision decision;
	uint16_t operations = 0;
	uint16_t triples = 0;
	bool accepted() const { return decision == Decision::Native || decision == Decision::Common; }
};

constexpr size_t MaxInstructions = 4096;
constexpr size_t MaxTokenChars = 5 + (9 + MaxInstructions) * 8;
std::optional<Fingerprint> Summarize(const Features &features);
std::string Token(const Features &features);
std::optional<Fingerprint> ParseToken(std::string_view token);
Result Compare(const Fingerprint &target, std::span<const Fingerprint> references, Mode mode);

}
