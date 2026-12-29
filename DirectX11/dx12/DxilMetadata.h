#pragma once
#include "../../ShaderFingerprint/TextureAccess.h"

#include <array>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "Dx12Common.h"
#include "../ShaderDeclarations.h"

struct Dx12DxilCBuffer {
	UINT space;
	UINT reg;
	// More than one for an array of constant buffers
	UINT count;
	UINT bytes;
};

struct Dx12DxilStructuredBuffer {
	UINT space, reg, count, stride;
	bool uav;
	bool has_counter;
	bool globally_coherent;
	bool rasterizer_ordered;
};

using DxilTargetIds = std::array<std::optional<BYTE>, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT>;

struct DxilInputRow {
	BYTE id = UINT8_MAX;
	BYTE row = 0;
	BYTE interpolation = 0;
};
using DxilInputRows = std::array<DxilInputRow, D3D12_PS_INPUT_REGISTER_COUNT>;

struct DxilRayQuery {
	enum class Access { Unresolved, Status, Distance, HitAttributes, CandidateHandling };
	struct Binding {
		UINT space, reg;
	};
	std::optional<Binding> scene;
	std::optional<UINT> constant_flags, flags, mask;
	std::vector<UINT> operations;
	Access Classify() const;
};

struct DxilTraceCall {
	std::string function;
	std::optional<UINT> flags, mask, contribution, multiplier, miss;
};

// Address dependencies only. This does not establish the pose or the
// coordinate space of the values written to the position stream.
struct DxilSkinCache {
	struct ExtraStream {
		UINT reg, first;
	};
	struct VectorStreams {
		UINT input, output;
	};
	UINT constants, threads;
	UINT input_first, output_first, count, blend_first, blend_stride;
	UINT blends, palette, output;
	std::vector<UINT> positions;
	std::optional<ExtraStream> extra;
	std::optional<VectorStreams> vectors;
};

struct DxilRayLibrary {
	struct Selector {
		bool cbuffer;
		UINT space, reg, element, offset;
		UINT shift = 0, mask = UINT_MAX;
		bool operator==(const Selector &) const = default;
	};
	struct Read {
		UINT opcode, space, reg, count;
		// Bit zero is PrimitiveIndex. Bit n references read n (one-based).
		UINT64 inputs;
		UINT64 descriptor_inputs = 0;
		std::optional<Selector> selector;
		bool operator==(const Read &) const = default;
	};
	bool standard_hit_indexing = false;
	bool uses_geometry_index = false;
	bool independent_of_primitive_index = false;
	std::vector<DxilTraceCall> calls;
	std::map<std::string, std::vector<Read>> primitive_reads;
};

std::optional<DxilRayLibrary> Dx12ReadRayLibrary(std::span<const BYTE> program, bool mesh);

struct DxilVertexFetch {
	struct Pair {
		UINT reg, cb, word;
	};
	struct Channels {
		UINT reg, width_word, mask;
	};
	struct Masked {
		UINT reg, mask_word;
	};
	std::optional<UINT> xyz;
	std::optional<Pair> pair;
	std::optional<Channels> channels;
	std::optional<Masked> masked;
};

struct DxilSignature {
	struct Element {
		BYTE start, rows, column, width, interpolation;
	};
	std::map<UINT, Element> inputs, outputs;
};

struct DxilStageInfo {
	uint64_t execution = 0;
	struct Uav {
		UINT space, reg, dimension, component;
		bool coherent, ordered;
	};
	std::vector<Uav> uavs;
};

struct Dx12DxilResources {
	bool complete = true;
	bool early_depth_stencil = false;
	std::shared_ptr<const DxilSkinCache> skin_cache;
	std::shared_ptr<const DxilVertexFetch> vertex_fetch;
	// Empty when the intrinsic was declared but call provenance is unresolved.
	std::shared_ptr<const std::vector<DxilRayQuery>> queries;
	std::vector<Dx12DxilCBuffer> cbuffers;
	std::vector<Dx12DxilStructuredBuffer> structured;
	struct RawBuffer {
		UINT space, reg;
	};
	std::vector<RawBuffer> raw_srvs;
	std::array<BYTE, 128> srv_dimensions{};
	std::array<BYTE, 128> srv_component_types{};
	std::array<BYTE, 128> srv_sample_counts{};
	ShaderSamplers samplers;
	DxilInputRows input_rows;
	DxilTargetIds target_ids;
};

struct DxilTextureAccess {
	struct Range {
		UINT space, first, count;
	};
	std::map<std::pair<UINT, UINT>, Range> ranges;
	std::array<uint32_t, 128> reads{};
	ShaderFingerprint::TextureAccess access;
};

// Reads sizes and strides from the DXIL part of the container. PSV0 omits them.
bool Dx12ReadDxilResources(std::span<const BYTE> data, Dx12DxilResources *result, bool *no_heap_handles, bool trace_rays = false,
	DxilInputRows *output_rows = nullptr, DxilStageInfo *stage = nullptr, DxilSignature *signature = nullptr,
	DxilTextureAccess *textures = nullptr);

enum class DxilNumber { Unknown, Integer, Floating };

struct DxilInstructionSink {
	virtual void literal(uint64_t id, uint32_t bits) = 0;
	virtual void instruction(uint64_t result, std::span<const uint64_t> record, DxilNumber number) = 0;
	virtual void intrinsic(uint64_t result, uint32_t op, std::span<const uint64_t> args, UINT texture) = 0;
};

// LLVM instruction records below 256, floating-point binary operators from 256, DX intrinsics from 512.
bool Dx12ReadDxilOperations(std::span<const BYTE> program, std::vector<uint32_t> &operations, uint64_t &access,
	const Dx12DxilResources &bindings, DxilTextureAccess &textures, DxilInstructionSink *sink);
