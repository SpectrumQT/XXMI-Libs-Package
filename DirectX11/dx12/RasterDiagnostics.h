#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Dx12RasterLog {
extern std::atomic<bool> enabled;
void Configure(bool enable);

struct Section {
	uint32_t generation, owner, hash, first, count;
	uintptr_t source;
	std::string path, name;
	uint32_t pixel_checks, unsupported_pixels, texture_rules, pixel_bindings;
};

struct Candidate {
	uintptr_t source;
	uint32_t owner, hash, first, count;
	std::optional<bool> active;
};

struct Pass {
	uint64_t vs, ps, depth;
	uintptr_t pipeline;
	std::array<float, 4> viewport;
	std::array<uint64_t, 8> targets;
	uint32_t target_count, start, count;
	uint64_t vb, ib;
};

struct Binding {
	const char *reason = nullptr;
	uint32_t pose_frame = 0, output_vertices = 0;
	uint64_t build_order = 0;
	bool bound = false, hidden = false, refreshed = false, history = false;
};

struct Texture {
	uint32_t run, slot, offset, hash, generation;
	uint64_t serial;
	std::string name;
	const char *status;
};

struct Draw {
	Pass pass;
	Binding binding;
	uint32_t ordinal, recorded, vertices;
	uint64_t previous;
	uintptr_t source = 0;
	std::vector<Candidate> candidates;
	std::vector<std::array<int64_t, 3>> runs;
	std::vector<uint32_t> materials;
	std::vector<Texture> textures;
	struct PixelInput {
		uint32_t slot, format, width, height, hash;
		const char *status;
	};
	std::vector<PixelInput> pixel_inputs;
	uint32_t pixel_reads = 0;
	uint32_t run_count = 0, material_count = 0, texture_count = 0;
	uint32_t channels = 0, channel_stride = 0;
	bool colors = false, prepared = false, retained_view_table = false;
	const char *fallback = nullptr;
	std::optional<uint64_t> decision;
	std::optional<bool> native;
};

struct Build {
	uint32_t ordinal, owner, hash, writers, sections, windows, output_vertices;
	uint64_t pose_budget;
	const char *failure;
};

struct Batch {
	uint32_t generation, frame, index;
	uint64_t order, record, mesh_bytes, pose_available;
	std::vector<Draw> draws;
	std::vector<Build> builds;
};

void Write(Section section);
void Write(Batch batch);
}
