#pragma once

#include <cstdint>
#include <span>
#include <vector>

struct LodIndex {
	uint32_t hash, first, count, instances;
	uint32_t width;
	uint32_t data_hash = 0;
	bool operator==(const LodIndex &) const = default;

	bool covers(uint64_t bytes) const
	{
		return hash && count && (width == 2 || width == 4) && (uint64_t(first) + count) * width <= bytes;
	}
};

enum class LodBackend : uint32_t { Dx11, Dx12, Vulkan };
enum class LodSubmission : uint32_t { Original, Blend, Skin };

struct LodSlots {
	uint8_t position, uv, blend;
	bool operator==(const LodSlots &) const = default;
	explicit operator bool() const { return position != uv && position != blend && uv != blend; }
	// D3D11 can bind UVs for identification without declaring them in the shader input layout.
	uint32_t dx11_mask() const { return (1u << position) | (1u << blend); }
	uint32_t mask() const { return dx11_mask() | (1u << uv); }
};

struct LodObservation {
	uint64_t generation, shader;
	LodIndex index;
	uint32_t output, uv, blend;
	uint32_t stride, uv_stride, blend_stride;
	uint32_t blend_bytes = 0;
	uint64_t position_serial = 0, pixel_shader = 0;
	LodBackend backend = LodBackend::Dx11;
	LodSubmission submission = LodSubmission::Original;
	uint32_t position_data = 0, uv_data = 0;
	LodSlots slots{};
	bool operator==(const LodObservation &) const = default;
};

struct LodBatch {
	static constexpr size_t limit = 512;
	std::vector<LodObservation> entries;
	bool truncated = false;

	void append(std::span<const LodObservation> events)
	{
		if (events.size() > limit - entries.size())
			truncated = true;
		if (!truncated)
			entries.insert(entries.end(), events.begin(), events.end());
	}
};
