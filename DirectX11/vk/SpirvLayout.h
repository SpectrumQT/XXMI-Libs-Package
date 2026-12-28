#pragma once

#include <compare>
#include <cstdint>
#include <vector>

struct SpirvVarying {
	uint32_t location;
	uint32_t components;
	bool flat = false;
	enum Scalar : uint8_t { Unknown, Float, Signed, Unsigned };
};

struct SpirvEntryVarying : SpirvVarying {
	uint32_t component = 0;
	uint32_t index = 0;
	Scalar scalar = Unknown;
	uint32_t builtin = UINT32_MAX;
	uint32_t array_count = 0, member_count = 0;
	bool patch = false;
	bool no_perspective = false, centroid = false, sample = false;
};

struct SpirvArray {
	uint32_t count, stride;
	auto operator<=>(const SpirvArray &) const = default;
};

struct SpirvUniform {
	uint32_t offset;
	SpirvVarying::Scalar scalar;
	uint8_t bits, components;
	std::vector<SpirvArray> arrays;
	auto operator<=>(const SpirvUniform &) const = default;
};

struct SpirvMatrix {
	uint32_t offset, stride, rows, columns, bits;
	bool row_major;
	std::vector<SpirvArray> arrays;
	auto operator<=>(const SpirvMatrix &) const = default;
};

struct SpirvUniformLayout {
	std::vector<SpirvUniform> members;
	std::vector<SpirvMatrix> matrices;
	auto operator<=>(const SpirvUniformLayout &) const = default;
};
