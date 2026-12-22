#pragma once

#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <compare>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <set>
#include <utility>
#include <variant>
#include <vector>

struct TextureOverride;

namespace Dx12Ray {

struct SceneStorage;
struct VertexStream;

struct TextureView {
	UINT format, mip, mips, clamp, mapping;
	bool operator==(const TextureView &) const = default;
};

struct MaterialTexture {
	UINT64 original, replacement;
	UINT slot;
	Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	D3D12_SHADER_RESOURCE_VIEW_DESC view;
	TextureView source;
	bool operator==(const MaterialTexture &other) const;
};

class HitCoordinates {
public:
	struct Channel {
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		UINT64 address;
		UINT stride, offset, vertices;
		DXGI_FORMAT format;
		D3D12_BUFFER_SRV BufferView() const;
	};
private:
	std::map<UINT, Channel> channels;
public:
	// Supply immutable ranges. The consumer verifies shader access before use.
	void Add(UINT index, DXGI_FORMAT format, UINT offset, const VertexStream &stream, UINT vertices);
	void Intersect(const HitCoordinates &other);
	const auto &Channels() const { return channels; }
};

class HitMaterials {
	friend class BottomLevel;
	UINT run_count;
	std::set<UINT64> observed;
	std::map<UINT64, std::vector<MaterialTexture>> columns;
public:
	HitCoordinates coordinates;
	// Each column follows one native texture across draws. A null resource
	// keeps the copied native descriptor for that draw.
	HitMaterials(std::span<const std::vector<MaterialTexture>> runs, HitCoordinates uv);
	void Merge(const HitMaterials &pass);
	void Observe(UINT64 source) { observed.insert(source); }
	void Exclude(UINT64 source) { Observe(source); columns.erase(source); }
	const auto &Columns() const { return columns; }
};

struct Range {
	UINT64 resource, address;
	auto operator<=>(const Range &) const = default;
};

struct Geometry {
	Range vertices, indices;
	UINT stride, width, count;
	UINT64 PositionBytes(UINT vertices_count) const { return UINT64(vertices_count - 1) * stride + 12; }
	UINT64 IndexBytes() const { return UINT64(count) * width; }
	auto operator<=>(const Geometry &) const = default;
};

class IndexBlock;

struct Draw {
	D3D12_VERTEX_BUFFER_VIEW vertices;
	D3D12_INDEX_BUFFER_VIEW indices;
	UINT start, count;
	INT base;
	UINT64 skin = 0;
	std::shared_ptr<const IndexBlock> packed;

	std::optional<Geometry> Key(UINT64 vertex_id, UINT64 index_id) const;
};

struct IndexKey {
	UINT64 id, version;
	UINT offset, width, count, vertices;
	INT base;
	auto operator<=>(const IndexKey &) const = default;
};

struct IndexError {
	enum Reason { SourceUnavailable, SourceRange, VertexRange, Budget } reason;
	UINT position = 0;
	INT64 vertex = 0;
};

class IndexBlock {
	explicit IndexBlock(IndexKey key);
	std::unique_ptr<UINT[]> data;
	UINT min_vertex = UINT_MAX, max_vertex = 0;
	UINT64 reserved = 0;
public:
	const IndexKey key;
	~IndexBlock();
	IndexBlock(const IndexBlock &) = delete;
	using Result = std::expected<std::shared_ptr<const IndexBlock>, IndexError>;
	static Result Create(IndexKey key, std::span<const BYTE> bytes);
	std::pair<UINT, UINT> VertexBounds() const { return {min_vertex, max_vertex}; }
	std::span<const UINT> Values() const { return {data.get(), key.count}; }
};

// Keep the material boundary even when adjacent ranges share a copy.
struct IndexRun {
	UINT64 address;
	UINT width, count, first_primitive;
	INT base;
	std::shared_ptr<const IndexBlock> packed;
	bool operator==(const IndexRun &other) const;
};

struct Pose {
	Range native;
	UINT64 output;
	UINT count, stride;
	UINT64 skin = 0;
};

struct Selection {
	std::vector<IndexRun> runs;
	UINT indices = 0;

	bool Add(const Pose &pose, const Draw &draw);
	bool AddPacked(const std::shared_ptr<const IndexBlock> &block, UINT64 address = 0);
	bool HasPackedIndices(UINT vertices) const;
	bool CopyIndices(UINT vertices, std::span<UINT> output) const;
	bool operator==(const Selection &) const = default;
};

struct BufferSpan {
	Range start;
	UINT64 bytes;
	auto operator<=>(const BufferSpan &) const = default;
};

struct Write {
	UINT64 resource;
	UINT dispatch;
	UINT64 address = 0, bytes = 0;
	struct Copy {
		ID3D12Resource *source;
		UINT64 from, to, bytes;
	};
	std::optional<Copy> copy;
	bool Overlaps(BufferSpan span) const;
};

struct Skin {
	Pose pose;
	UINT dispatch;
};

struct Surface {
	Geometry original;
	UINT number;
	std::vector<Draw> outputs;
	bool unsupported;
	bool skipped = false;
	bool auxiliary = false;
	std::weak_ptr<SceneStorage> replacement;
	std::shared_ptr<const HitMaterials> materials;
};

struct Triangle {
	Geometry geometry;
	UINT slot;
};

struct Bottom {
	Range result;
	size_t first_triangle = 0;
	UINT triangle_count = 0;
	bool single_build = false;
	std::weak_ptr<SceneStorage> native;
};

struct Top {
	Range result = {};
	Range instances = {};
	UINT count = 0;
	std::weak_ptr<SceneStorage> snapshot;
};

struct Barrier {
	UINT64 resource;
};

struct Invalidate {};
using Command = std::variant<Write, Skin, Surface, Bottom, Top, Barrier, Invalidate>;

struct Recording {
	struct Entry {
		UINT ordinal;
		Command command;
	};
	UINT generation = 0;
	std::vector<Entry> commands;
	std::vector<Triangle> triangles;

	std::span<const Triangle> Triangles(const Bottom &build) const
	{
		return std::span(triangles).subspan(build.first_triangle, build.triangle_count);
	}

	struct SceneInputs {
		Geometry original;
		Range bottom;
		Top top;
	};
	std::optional<SceneInputs> VisibilityInputs(UINT64 skin, UINT draw, UINT dispatch, UINT ordinal) const;
};

struct Location {
	ID3D12CommandQueue *queue;
	UINT64 order;
	UINT index, ordinal;
	bool operator==(const Location &) const = default;
};

struct RasterPose;
struct SkinIndexCheck;

class RasterHistory {
public:
	struct Part {
		Geometry geometry;
		BufferSpan source, index_buffer;
		UINT first, vertices, section;
		Location build;
		std::shared_ptr<const RasterPose> pose;
		std::shared_ptr<const SkinIndexCheck> indices;
		UINT recorded_frame = 0;
		bool replayed = false;
		std::optional<UINT> last_bound;
		const TextureOverride *hidden_override = nullptr;
		std::array<BufferSpan, 3> Inputs() const;
	};
	struct Pair {
		Part *current;
		const Part *previous;
		const char *rejection = nullptr;
	};
	void Advance(UINT now, UINT config);
	bool Begin(UINT now, UINT config, UINT64 order);
	void Apply(const Write &write);
	void Insert(Part part);
	Pair Resolve(Location draw, const Geometry &geometry, Range previous, std::optional<UINT> delayed_frame = {});
	bool Empty() const { return parts.empty(); }

private:
	struct Entry {
		Part part;
		UINT frame;
		UINT64 version;
	};
	std::map<Geometry, Entry> parts;
	std::map<BufferSpan, UINT64> writes;
	bool Unchanged(const Entry &entry) const;
	UINT frame = 0, generation = 0;
	UINT64 latest = 0, version = 0;
};

// Static BLAS builds can precede the sampled frames. Keep counts separate
// from the per-frame mesh history. They never authorize a substitution.
class GeometryHistory {
	struct Build {
		UINT64 resource;
		UINT count;
		Location writer;
	};
	std::map<UINT64, Build> builds;
	UINT generation = 0;
	UINT64 latest = 0;
public:
	static constexpr size_t limit = 65536;
	struct Change {
		Range destination, source;
		UINT count, snapshot;
	};
	struct Layout {
		Range bottom;
		UINT count;
	};
	using Snapshots = std::map<UINT, std::vector<Layout>>;
	Snapshots Submit(std::span<const Change> changes, Location submission, UINT config);
};

struct Match {
	Location writer;
	Pose pose;
	UINT64 index_version;
	std::optional<Selection> selected;
	UINT passes = 0;
	bool conflict = false;
	bool confirmed = false;
	std::weak_ptr<SceneStorage> replacement;
	Location producer = {};
	Location color = {};
	std::shared_ptr<const HitMaterials> materials;
};

struct Candidate {
	Location build;
	Range bottom;
	UINT slot;
	std::shared_ptr<const Match> match;
};

struct Scene {
	UINT ordinal;
	std::vector<Candidate> candidates;
};

struct SubmittedBottom {
	Range bottom;
	std::shared_ptr<SceneStorage> native;
	struct Part {
		UINT slot;
		std::shared_ptr<SceneStorage> replacement;
		Location producer;
		std::shared_ptr<const HitMaterials> materials;
		bool operator==(const Part &) const = default;
	};
	std::vector<Part> parts;
	Range alternate_positions{};
	bool operator==(const SubmittedBottom &) const = default;
};

struct SubmittedScene {
	Top top;
	std::shared_ptr<SceneStorage> snapshot;
	Location build;
	std::vector<SubmittedBottom> objects;
};

class History {
	struct Build {
		Location location;
		Range result;
		UINT64 version;
		struct Input {
			Triangle triangle;
			std::shared_ptr<Match> mesh;
			UINT64 vertex_version;
		};
		std::vector<Input> inputs;
		std::optional<Location> barrier;
		bool single = false;
		std::weak_ptr<SceneStorage> native;
		UINT slots = 0;
	};
	struct Active {
		Top top;
		Location build;
		std::optional<Location> barrier;
		std::vector<UINT64> bottoms;
	};
	std::optional<Active> active;
	struct Version {
		Location writer;
		Pose pose;
		UINT frame;
		std::map<Geometry, std::shared_ptr<Match>> meshes;
	};

	UINT frame = 0, generation = 0;
	UINT64 latest = 0;
	std::map<UINT64, UINT64> writes;
	std::map<UINT64, Version> poses;
	std::map<UINT64, Build> builds;
	struct PreviousInput {
		Geometry geometry;
		Location build;
	};
	std::map<Range, PreviousInput> previous_inputs;
	UINT requested_frame = 0, requested_generation = 0;
	std::map<UINT64, std::weak_ptr<SceneStorage>> requested_snapshots;

public:
	// Serialized with the deferred reader. Only the current ordered versions
	// with live GPU storage can be used by a subsequent submission.
	std::vector<Scene> Submit(const Recording &recording, Location submission, UINT now, UINT config);
	std::optional<SubmittedScene> Resolve(Location consumer, UINT64 address, UINT now, const Recording &record) const;
	UINT64 SkinWrite(Range vertices, UINT now, UINT config) const;
	void RequestSnapshots(std::span<const UINT64> skins, const Bottom &build, UINT now, UINT config);
	bool NeedsSnapshot(const Geometry &geometry, UINT64 skin, UINT now, UINT config) const;
};

}
