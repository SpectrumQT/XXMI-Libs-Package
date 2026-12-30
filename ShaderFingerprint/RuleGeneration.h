#pragma once
#include "Selector.h"

namespace ShaderFingerprint {

enum class Label { Include, Exclude, Review };

struct Example {
	Label label;
	const Record &record;
	const Fingerprint *fingerprint;
};

struct GeneratedRule {
	Selector selector;
	std::string body, outputs, resources;
	std::vector<Result> results;
	bool valid = true;
	bool tested_exclusions = false;
};

std::string FormatOutputs(const std::array<uint8_t, 8> &outputs);
GeneratedRule GenerateRule(Mode mode, std::span<const Example> examples);

}
