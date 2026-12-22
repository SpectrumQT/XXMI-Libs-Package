#pragma once

#include <d3d12.h>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <variant>

struct SkinMesh {
	UINT64 source_va, source_serial, weights_va, weights_serial;
	UINT count, stride, weight_stride;
	uint32_t weights_hash;

	bool operator==(const SkinMesh &) const = default;
};

struct SkinTexcoord {
	UINT64 va, serial;
	UINT bytes, stride;
	uint32_t hash, data_hash;

	bool SameView(const SkinTexcoord &other) const
	{
		return bytes == other.bytes && stride == other.stride && hash == other.hash && data_hash == other.data_hash;
	}
};

struct SkinObservation {
	UINT64 generation, output_va, output_serial;
	UINT64 bytes;
	UINT stride;
	// A dispatch without a mesh supersedes an earlier writer to the same output.
	std::variant<std::optional<SkinMesh>, SkinTexcoord> binding;
};

class SkinMeshTracker {
	struct Producer {
		SkinMesh mesh;
		UINT64 serial;
		ID3D12CommandQueue *queue;
		UINT64 order;
		UINT frame;
	};
	struct Association {
		enum class State { Available, Unavailable, Conflict };
		SkinTexcoord uv;
		UINT frame;
		State state = State::Available;
	};
	struct Hash {
		size_t operator()(const SkinMesh &mesh) const
		{
			return size_t(mesh.source_va ^ (mesh.source_serial * 0x9e3779b97f4a7c15ull) ^ mesh.weights_va ^ mesh.weights_hash);
		}
	};

	std::mutex mutex;
	std::unordered_map<UINT64, Producer> producers;
	std::unordered_map<SkinMesh, Association, Hash> associations;
	UINT64 generation = 0;
public:
	static constexpr size_t limit = 4096;
	static constexpr UINT idle_frames = 60;
	void Reset(UINT64 config);
	void Submit(std::span<const SkinObservation> observations, ID3D12CommandQueue *queue, UINT64 order, UINT frame);
	void Expire(UINT frame);
	std::optional<SkinTexcoord> Lookup(const SkinMesh &mesh, UINT frame);
};

extern SkinMeshTracker dx12_skin_meshes;
