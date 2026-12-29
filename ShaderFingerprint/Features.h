#pragma once
#include "TextureAccess.h"

#include "../DirectX11/ShaderDeclarations.h"
#include "../DirectX11/vk/SpirvLayout.h"

#include <array>
#include <compare>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ShaderFingerprint {

constexpr size_t MaxInstructions = 4096;
constexpr size_t MaxComputeInstructions = 8192;

enum class Format : uint8_t { DXBC, DXIL, SPIRV };
enum class Stage : uint8_t { Vertex, Hull, Domain, Geometry, Pixel, Compute };
inline constexpr std::string_view StageNames[] = {"vs", "hs", "ds", "gs", "ps", "cs"};
constexpr bool requires_execution(Stage stage)
{
	return stage != Stage::Vertex && stage != Stage::Pixel;
}
enum class Scalar : uint8_t { Unknown, Float, Signed, Unsigned };
// DXBC and DXIL use the same interpolation mode numbers.
enum class Interpolation : uint8_t {
	Undefined, Flat, Linear, Centroid, NoPerspective, NoPerspectiveCentroid, Sample, NoPerspectiveSample
};
enum class Kind : uint8_t { Constants, Sampler, Texture, Structured, Raw, Storage };
enum class Dimension : uint8_t { None, Buffer, D1, D1Array, D2, D2Array, D2MS, D2MSArray, D3, Cube, CubeArray };

struct Interface {
	uint32_t location;
	uint8_t mask;
	Scalar scalar;
	std::string semantic;
	uint32_t index;
	uint8_t active = 0;
	Interpolation interpolation = Interpolation::Undefined;
	auto operator<=>(const Interface &) const = default;
};

// Only remove registers occupied exclusively by builtins. Explicit location gaps remain significant.
class VaryingLocations {
	uint32_t builtins = 0;
public:
	explicit VaryingLocations(std::span<const Interface> fields);
	uint32_t operator()(uint32_t location) const;
};

struct Resource {
	Kind kind;
	Dimension dimension;
	uint32_t space, slot;
	uint32_t bytes = 0;
	std::optional<uint32_t> used;
	std::optional<bool> dynamic;
	ShaderSamplers::Mode sampler_mode = ShaderSamplers::None;
	Scalar texture_type = Scalar::Unknown;
	uint8_t sample_count = 0;
	bool has_counter = false;
	bool globally_coherent = false;
	bool rasterizer_ordered = false;
	bool depth = false;
	Scalar element_type = Scalar::Unknown;
	uint8_t element_bits = 0, element_components = 0;
	uint32_t array_offset = 0;
	uint32_t array_count = 0; // Zero denotes a runtime array for SPIR-V storage buffers.
	SpirvUniformLayout uniforms;
	bool multisampled() const { return dimension == Dimension::D2MS || dimension == Dimension::D2MSArray; }
	auto operator<=>(const Resource &) const = default;
};

struct ResourceUse {
	Kind kind;
	// Descriptor coordinates identify the declaration. Slot is the XXMI command index.
	// Reads pack sample/gather and direct load counts in the low and high halves.
	uint32_t space, binding, slot, reads;
	uint64_t outputs = 0;
	bool operator==(const ResourceUse &) const = default;
};

struct Semantics {
	uint64_t coordinates = 0, branches = 0, predicates = 0, outputs = 0;
	uint64_t family_outputs = 0;
	uint32_t loads = 0, input_channels = 0;
	std::array<uint64_t, 8> colors{};
	bool operator==(const Semantics &) const = default;
};

struct Features {
	Format format;
	Stage stage;
	std::vector<Interface> inputs, outputs;
	std::vector<Resource> resources;
	std::vector<uint32_t> operations;
	uint32_t samples = 0;
	uint32_t discards = 0;
	bool resources_known = true;
	bool specialized = false;
	uint64_t execution = 0;
	uint64_t access = 0;
	TextureAccess textures;
	uint64_t texel_addresses = 0;
	std::vector<ResourceUse> uses;
	Semantics semantics;
	bool operator==(const Features &) const = default;
};

std::optional<Features> AnalyzeD3D(std::span<const uint8_t> code);
std::optional<Features> AnalyzeSpirv(std::span<const uint32_t> code, Stage stage, std::string_view entry);

}
