#pragma once

#include <wrl/client.h>
#include <array>
#include <list>
#include <map>
#include <mutex>
#include <tuple>
#include "RayMesh.h"

struct DxilVertexFetch;
struct Dx12RootRange;
struct Dx12ProjectedSkin;
struct SkinSource;

namespace Dx12Ray {

struct GeometryCopyProgram;

struct ScenePool {
	using Key = std::tuple<D3D12_RESOURCE_STATES, D3D12_RESOURCE_FLAGS, UINT64>;
	struct Buffer {
		Key key;
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
		UINT64 charge;
	};
	struct Commands {
		Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
		Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> list;
	};
	struct CommandCache {
		std::array<Commands, 4> entries;
		size_t available = 0;
	};
	struct Readback;
	std::mutex lock;
	CommandCache direct, compute;
	struct ReadbackCache {
		UINT64 capacity;
		size_t limit;
		std::vector<std::shared_ptr<Readback>> idle;
	};
	ReadbackCache small_readbacks{65536, 32}, large_readbacks{(2 << 20) + 65536, 2};
	ReadbackCache &Readbacks(UINT64 bytes)
	{
		return bytes <= small_readbacks.capacity ? small_readbacks : large_readbacks;
	}
	std::list<Buffer> idle;
	std::multimap<Key, std::list<Buffer>::iterator> free;
	UINT64 bytes = 0;
	void Recycle(Buffer buffer);
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> patch;
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> raster_signature;
	std::shared_ptr<GeometryCopyProgram> geometry_copy;
};

struct SceneDevice {
	ID3D12Device5 *device;
	std::shared_ptr<ScenePool> pool;
	SceneDevice(ID3D12Device5 *device, std::shared_ptr<ScenePool> pool = {}) : device(device), pool(std::move(pool)) {}
};

class IndirectTables {
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> signature;
	Microsoft::WRL::ComPtr<ID3D12Resource> commands, grid, output;
	UINT bytes;

	explicit IndirectTables(UINT bytes) : bytes(bytes) {}
public:
	static std::unique_ptr<IndirectTables> Create(ID3D12Device5 *device, UINT bytes, UINT64 &budget);
	void Record(ID3D12GraphicsCommandList *list, ID3D12Resource *arguments, UINT64 offset,
		ID3D12Resource *readback, UINT64 destination) const;
};

class IndexBounds {
	friend class SkinGuard;
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> guard_signature;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
	Microsoft::WRL::ComPtr<ID3D12Resource> result;

	IndexBounds() = default;
public:
	static std::unique_ptr<IndexBounds> Create(ID3D12Device5 *device);
	void Record(ID3D12GraphicsCommandList *list, UINT64 address, UINT count, UINT width,
		ID3D12Resource *readback, UINT64 offset) const;
};

template<size_t N, class T = BYTE>
struct PackedBlend {
	T groups[N], weights[N];
};

struct SkinFiles {
	struct Attribute {
		std::vector<BYTE> data;
		DXGI_FORMAT format;
		UINT stride;
	};
	std::vector<BYTE> indices;
	std::vector<float> positions;
	std::vector<bool> shape_vertices;
	std::vector<UINT16> full_groups, forward, reverse;
	std::variant<std::vector<PackedBlend<4>>, std::vector<PackedBlend<8>>, std::vector<PackedBlend<8, UINT16>>> blends;
	std::optional<Attribute> vectors, channels, colors;
	// Accessed under the shim lock. The snapshot must not retain a device.
	mutable std::weak_ptr<const Dx12ProjectedSkin> projection;
	mutable std::weak_ptr<const SkinSource> upload;
};

struct SkinSection {
	const Selection &selection;
	std::variant<std::span<const PackedBlend<4>>, std::span<const PackedBlend<8>>, std::span<const PackedBlend<8, UINT16>>> blends;
	std::span<const UINT16> forward;
	// Before the importer's blend pass, the original group numbers can exceed one byte.
	std::span<const UINT16> full_groups, reverse;
};

struct Hidden {};

using SkinSlot = std::variant<SkinSection, Hidden>;

struct VertexStream {
	Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
	D3D12_VERTEX_BUFFER_VIEW view;
	std::shared_ptr<ID3D12Resource> snapshot;

	static std::optional<VertexStream> Upload(ID3D12Device5 *device, std::span<const std::byte> bytes,
		UINT stride, UINT64 &budget);

	// Record after the final producer and before reuse. Keep the copy-readable
	// source and the returned stream alive through execution.
	std::optional<VertexStream> Capture(const SceneDevice &context, ID3D12GraphicsCommandList *list,
		UINT count, UINT64 &budget) const;
};

struct ChannelStream {
	VertexStream stream;
	DXGI_FORMAT format;
};

struct RasterStreams {
	std::optional<ChannelStream> channels;
	std::optional<VertexStream> rgba8;
};

class SkinWeights {
public:
	struct Run {
		UINT first, count;
		std::shared_ptr<const IndexBlock> block;
	};
private:
	friend class SkinnedMesh;
	friend class SkinRaster;
	Microsoft::WRL::ComPtr<ID3D12Resource> vertices;
	std::vector<UINT16> groups;
	std::vector<Run> runs;
	std::vector<UINT> section_ends;
	D3D12_INDEX_BUFFER_VIEW indices;
	UINT count, selected;
	std::vector<UINT> compact_indices;
	RasterStreams compact_attributes;
	SkinWeights() = default;
public:
	// All sections share a vertex domain. A shared vertex must resolve to the same influences.
	static std::shared_ptr<const SkinWeights> Create(ID3D12Device5 *device,
		std::span<const SkinSlot> sections, UINT64 &budget, const SkinFiles *files = nullptr);
	const RasterStreams &CompactAttributes() const { return compact_attributes; }
	UINT OutputCount() const { return compact_indices.empty() ? count : selected; }
	std::span<const UINT> CompactIndices() const { return compact_indices; }
	std::span<const Run> Runs(UINT section) const;
	bool Covers(const SkinWeights &selection, std::optional<UINT> section) const;
	D3D12_INDEX_BUFFER_VIEW Indices() const { return indices; }
};

struct PaletteWindow {
	ID3D12Resource *buffer;
	UINT64 offset;
	UINT first_group, groups;
};

inline constexpr UINT matrix_bytes = 3 * 4 * sizeof(float);

// Both inputs are sorted and disjoint. Discard all slices if a group falls in a gap.
template<class Window, class Emit>
bool ForEachPaletteSlice(std::span<const UINT16> groups, std::span<const Window> windows, Emit emit)
{
	size_t index = 0;
	while (!groups.empty()) {
		const UINT first = groups.front();
		while (index < windows.size() && first >= UINT64(windows[index].first_group) + windows[index].groups)
			++index;
		if (index == windows.size() || first < windows[index].first_group)
			return false;
		const UINT offset = first - windows[index].first_group;
		UINT count = 1;
		while (count < groups.size() && count < windows[index].groups - offset && groups[count] == first + count)
			++count;
		emit(index, offset, count);
		groups = groups.subspan(count);
	}
	return true;
}

struct SkinStreams {
	VertexStream positions;
	std::optional<VertexStream> deltas;
	std::optional<VertexStream> vectors;
};

class SkinProgram {
	friend class SkinnedMesh;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
	SkinProgram() = default;
public:
	static std::shared_ptr<SkinProgram> Create(ID3D12Device5 *device);
};

class SkinnedMesh {
	friend class SkinRaster;
	std::shared_ptr<SkinProgram> program;
	std::shared_ptr<const SkinWeights> weights;
	SkinStreams streams;
	std::shared_ptr<ID3D12Resource> palette, output;
	struct Copy {
		Microsoft::WRL::ComPtr<ID3D12Resource> source;
		UINT64 offset;
		UINT destination, bytes;
	};
	std::vector<Copy> copies;
	UINT vector_offset;
	float scale;
	SkinnedMesh() = default;
public:
	static std::shared_ptr<ID3D12Resource> UploadPalette(const SceneDevice &context,
		std::span<const std::byte> bytes, UINT64 &budget);
	static std::unique_ptr<SkinnedMesh> Prepare(const SceneDevice &context, std::shared_ptr<SkinProgram> program,
		std::shared_ptr<const SkinWeights> weights, const SkinStreams &streams,
		std::span<const PaletteWindow> windows, float scale, UINT64 &budget);

	// Shader-readable streams use the selected mesh's vertex order.
	// Palette windows must be copy-readable. Serialize replays and consume
	// only vertices from the validated selection.
	void Record(ID3D12GraphicsCommandList *list) const;
	ID3D12Resource *Resource() const { return output.get(); }
	const std::optional<VertexStream> &Deltas() const { return streams.deltas; }
	D3D12_VERTEX_BUFFER_VIEW Positions() const;
	D3D12_VERTEX_BUFFER_VIEW Vectors() const;
};

struct RasterBindings {
	D3D12_VERTEX_BUFFER_VIEW positions;
	D3D12_INDEX_BUFFER_VIEW indices;
	D3D12_GPU_DESCRIPTOR_HANDLE table;
	D3D12_GPU_VIRTUAL_ADDRESS constants;
};

struct SkinWindow {
	UINT first_index, index_count;
	INT base_vertex;
	UINT first_vertex, vertex_count;
	D3D12_VERTEX_BUFFER_VIEW positions;
};

struct SkinPlan {
	struct Section {
		UINT slot, first_index, indices, first_group, groups;
		Range output;
		bool operator==(const Section &) const = default;
	};
	struct Writer {
		UINT dispatch;
		Range output;
		UINT first, count, groups;
	};
	std::vector<SkinWindow> windows;
	std::vector<UINT> writers;
	// A proposed partition only. SkinGuard must check the actual indices on each execution.
	static std::optional<SkinPlan> Resolve(std::span<const Section> sections, std::span<Writer> writers, UINT vertices);
};

struct DecisionReadback {
	ID3D12Resource *buffer = nullptr;
	UINT64 offset = 0;
};

class SkinRaster;

class SkinGuard {
	friend class SkinRaster;
	friend class PrivateScene;
	Microsoft::WRL::ComPtr<ID3D12Resource> indices;
	const SkinRaster &raster;
	std::shared_ptr<ID3D12Resource> predicate;
	D3D12_INDEX_BUFFER_VIEW view;
	std::vector<SkinWindow> windows;
	explicit SkinGuard(const SkinRaster &raster) : raster(raster) {}
public:
	// The raster owns the upload and must outlive its guards.
	static std::unique_ptr<SkinGuard> Prepare(const SceneDevice &context, ID3D12Resource *indices,
		const D3D12_INDEX_BUFFER_VIEW &view, std::span<const SkinWindow> windows, const SkinRaster &raster, UINT64 &budget);
	// Record once before the dependent passes on each replay. Keep the index
	// range shader-readable and unchanged until all guarded draws finish.
	void Record(ID3D12GraphicsCommandList *list, const IndexBounds &program, bool submitted_range = false,
		DecisionReadback decision = {}) const;
};

struct RasterSlots {
	UINT count = 0;
	UINT xyz = UINT_MAX, vectors = UINT_MAX, channels = UINT_MAX, colors = UINT_MAX;

	static std::optional<RasterSlots> Resolve(const DxilVertexFetch &fetch, std::span<const Dx12RootRange> ranges);
};

struct RasterTable {
	ID3D12DescriptorHeap *heap;
	UINT start;
	std::span<const Dx12RootRange> ranges;
	UINT table_parameter, cb_parameter;
};

struct RasterFormat {
	DXGI_FORMAT channels = DXGI_FORMAT_UNKNOWN;
	UINT channel_stride = 0;
	bool colors = false;

	static RasterFormat From(const SkinFiles &files, UINT vertices);
	static RasterFormat From(const RasterStreams &streams, UINT vertices);
};

struct RasterLayout {
	struct Field { UINT word, value; };
	Field fields[3];
	UINT count = 0;
	UINT channel_bytes = 0, width = 0;

	static std::optional<RasterLayout> Resolve(const DxilVertexFetch &fetch, RasterFormat format,
		UINT vertices, UINT bytes, const char **failure = nullptr);
};

class SkinRaster {
	friend class SkinGuard;
	struct Section {
		UINT64 offset;
		UINT limit;
	};
	std::vector<Section> sections;
	VertexStream positions;
	std::shared_ptr<const SkinWeights> selection;
	std::shared_ptr<ID3D12Resource> current, previous;
	Microsoft::WRL::ComPtr<ID3D12Resource> source;
	std::shared_ptr<ID3D12Resource> arguments;
	RasterLayout layout;
	UINT64 source_offset;
	UINT constant_bytes;
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> signature;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	D3D12_CPU_DESCRIPTOR_HANDLE xyz{}, vectors, channels{}, colors{};
	DXGI_FORMAT channel_format = DXGI_FORMAT_UNKNOWN;
	UINT channel_bytes = 0, width = 0;
	BYTE *mapped = nullptr;
	RasterBindings native;
	D3D12_GPU_DESCRIPTOR_HANDLE replacement;
	UINT table_parameter, cb_parameter;
	SkinRaster() = default;
	SkinRaster(const SkinRaster &) = delete;
	SkinRaster &operator=(const SkinRaster &) = delete;
public:
	~SkinRaster();
	// Reserve the complete VS table in the active heap and populate unrelated
	// descriptors. The reflected CB range must be copy-readable through the draws.
	// Each section needs room for its largest compatible selection, including
	// sections hidden at recording time that may become visible on replay.
	static std::unique_ptr<SkinRaster> Prepare(const SceneDevice &context,
		const VertexStream &positions, std::span<const UINT> run_limits, const DxilVertexFetch &fetch, RasterFormat format,
		ID3D12Resource *source, UINT bytes, const RasterTable &table, const RasterBindings &native, UINT64 &budget, const char **failure = nullptr);
	// Refresh before submission after prior GPU use retires. Missing or
	// incompatible poses select the native path for every associated guard.
	// Any dependent private scene must use the submitted selection and pose.
	struct SubmittedSection {
		UINT index, first, vertices;
	};
	bool BindHidden(SubmittedSection section);
	bool BindPose(ID3D12Device *device, const SkinnedMesh *pose, const SkinnedMesh *history,
		const RasterStreams &attributes = {}, std::optional<SubmittedSection> section = {});
	struct PixelTable {
		UINT parameter;
		D3D12_GPU_DESCRIPTOR_HANDLE original;
		std::vector<D3D12_GPU_DESCRIPTOR_HANDLE> replacements;
	};
	// Requires inactive predication. Split tables follow the submitted draw order.
	bool Record(ID3D12GraphicsCommandList *list, const SkinGuard &guard, UINT section,
		const PixelTable *material = nullptr) const;
};

struct HitTextureRange {
	UINT64 original;
	UINT start;
	TextureView source;
};

struct HitTable {
	ID3D12DescriptorHeap *heap;
	std::span<const HitTextureRange> textures;
	UINT count, coordinates, positions;
	std::optional<UINT> indices;
	std::optional<UINT> alternate_positions;
};

class HitSurface {
	friend class BottomLevel;
	VertexStream positions;
	std::shared_ptr<ID3D12Resource> indices;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> resources;
	HitSurface() = default;
public:
	UINT64 address;
	// Per-draw records expose the requested index format at address + index_offset.
	// Otherwise address points to the packed ReadRaySurface header.
	std::optional<UINT> index_offset;
	struct {
		UINT stride, offset, half_precision, count, position_stride;
	} layout;
};

struct TriangleMesh {
	ID3D12Resource *positions;
	D3D12_VERTEX_BUFFER_VIEW xyz;
	const Selection &selection;
	bool hit_attributes = false;
	std::span<const UINT> remapped;
};

class GeometrySnapshot {
	std::shared_ptr<GeometryCopyProgram> program;
	std::shared_ptr<ID3D12Resource> storage;
	std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometry;
	GeometrySnapshot() = default;
public:
	// The caller validates the source allocations and shader-readable ranges,
	// including the surrounding DWORDs of half-aligned R16 inputs.
	static std::unique_ptr<GeometrySnapshot> Capture(const SceneDevice &context, ID3D12GraphicsCommandList *list,
		std::span<const D3D12_RAYTRACING_GEOMETRY_DESC> original,
		std::span<const Triangle> triangles, UINT64 &budget);
	std::span<const D3D12_RAYTRACING_GEOMETRY_DESC> Geometry() const { return geometry; }
};

class BottomLevel;
class PrivateScene;

struct CapturedMesh {
	const BottomLevel &source;
	const VertexStream &positions;
	enum class Layout { Packed, PerDraw32, PerDraw16 };
	Layout layout = Layout::Packed;
};

struct Replacement {
	UINT slot;
	std::variant<TriangleMesh, Hidden, CapturedMesh> surface;
	D3D12_RAYTRACING_GEOMETRY_FLAGS flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
	std::shared_ptr<const HitMaterials> materials;
};

struct InstanceInput {
	ID3D12Resource *buffer;
	UINT64 offset;
	UINT count;
	std::shared_ptr<ID3D12Resource> snapshot;
};

std::shared_ptr<ID3D12Resource> CaptureInstances(const SceneDevice &context,
		ID3D12GraphicsCommandList *list, const InstanceInput &input, UINT64 &budget);

class AccelerationStructure {
protected:
	std::shared_ptr<ID3D12Resource> scratch;
	bool PrepareScratch(const SceneDevice &context, UINT64 &budget, UINT64 size, const AccelerationStructure *previous);
	void OrderBuild(ID3D12GraphicsCommandList4 *list, ID3D12Resource *result) const;
	~AccelerationStructure() = default;
};

struct BottomUpdate {
	CapturedMesh::Layout layout;
	D3D12_RAYTRACING_GEOMETRY_FLAGS flags;
	UINT vertices, stride;
	std::vector<std::shared_ptr<const IndexBlock>> runs;
	std::vector<D3D12_RAYTRACING_GEOMETRY_FLAGS> hidden_flags;
	std::shared_ptr<ID3D12Resource> result, packed;
	UINT64 packed_bytes = 0;
};

class BottomLevel : public AccelerationStructure {
	friend class PrivateScene;
	using Buffer = Microsoft::WRL::ComPtr<ID3D12Resource>;
	std::shared_ptr<ID3D12Resource> bottom, upload, update_source;
	std::shared_ptr<BottomUpdate> update;
	Buffer size;
	struct HitGeometry {
		UINT64 address;
		std::vector<std::shared_ptr<const IndexBlock>> runs;
		std::shared_ptr<const HitMaterials> materials;
		std::shared_ptr<ID3D12Resource> packed;
		VertexStream positions;
		struct Draw {
			UINT index, first_vertex, source_vertices;
		};
		std::optional<Draw> draw;
	};
	std::map<UINT, HitGeometry> hits;
	std::vector<UINT> appended_sources;
	std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometry;
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blas = {};
	BottomLevel() = default;
public:
	BottomLevel(const BottomLevel &) = delete;
	BottomLevel &operator=(const BottomLevel &) = delete;

	// The caller pins input buffers through execution. An empty original
	// requires a complete, dense list of replacements. Record any predecessor
	// first on the same list so its final UAV barrier orders scratch reuse.
	static std::unique_ptr<BottomLevel> Prepare(const SceneDevice &context,
		std::span<const D3D12_RAYTRACING_GEOMETRY_DESC> original,
		std::span<const Replacement> replacements, UINT64 &budget, const AccelerationStructure *predecessor = nullptr,
		const BottomUpdate *previous = nullptr);
	static std::unique_ptr<BottomLevel> Pack(const SceneDevice &context,
		std::span<const D3D12_RAYTRACING_GEOMETRY_DESC> original,
		std::span<const Replacement> replacements, UINT64 &budget, const BottomUpdate *previous = nullptr);
	bool Allocate(const SceneDevice &context, UINT64 &budget, const AccelerationStructure *predecessor = nullptr);
	std::shared_ptr<const BottomUpdate> UpdateSource() const { return update; }
	bool IsUpdate() const { return bool(update_source); }
	bool EnableSizeQuery(ID3D12Device5 *device, UINT64 &budget);
	void Record(ID3D12GraphicsCommandList4 *list, ID3D12Resource *readback = nullptr, UINT64 offset = 0) const;
	UINT64 Address() const { return blas.DestAccelerationStructureData; }
	UINT GeometryCount() const { return blas.Inputs.NumDescs; }
	D3D12_RAYTRACING_GEOMETRY_FLAGS Flags(UINT slot) const { return geometry.at(slot).Flags; }
	const HitMaterials *Materials(UINT slot) const;
	// Reserve disjoint ranges in heap order, verify shader compatibility and
	// resource states, and retain the surface through the last dispatch.
	std::optional<HitSurface> WriteHitSurface(ID3D12Device *device, UINT slot, UINT channel, const HitTable &table) const;
	UINT64 Capacity() const { return bottom->GetDesc().Width; }
};

struct InstancePatch {
	enum class Match { FullRow, UniqueActiveAddress, DistinctAddresses, LiveContribution };
	UINT row;
	D3D12_RAYTRACING_INSTANCE_DESC expected;
	const BottomLevel &replacement;
	Match match = Match::FullRow;
	// DispatchRays must use the matching extended hit table for remapped rows.
	std::optional<UINT> private_contribution;
};

class PrivateScene : public AccelerationStructure {
	friend class GuardedDispatch;
	using Buffer = Microsoft::WRL::ComPtr<ID3D12Resource>;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> patch;
	Buffer source;
	std::shared_ptr<ID3D12Resource> predicate, snapshot, rows, top, patches;
	std::unique_ptr<BottomLevel> combined;
	struct PatchedRow {
		UINT row, geometries;
		std::vector<UINT> appended_sources;
		std::shared_ptr<ID3D12Resource> bottom;
		UINT contribution;
		std::optional<UINT> private_contribution;
	};
	std::vector<PatchedRow> results;
	UINT patch_count, source_count, guard_offset;
	bool live_contribution, distinct_addresses;
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlas = {};
	UINT64 source_offset;

	PrivateScene() = default;
public:
	PrivateScene(const PrivateScene &) = delete;
	PrivateScene &operator=(const PrivateScene &) = delete;

	// Sort full-row patches by row. Distinct addresses and live contributions
	// use one patch per original BLAS. Keep all native BLAS versions alive.
	static std::unique_ptr<PrivateScene> Prepare(const SceneDevice &context, const InstanceInput &input,
		std::span<const InstancePatch> patches, UINT64 &budget, const SkinGuard *guard = nullptr,
		std::unique_ptr<BottomLevel> combined = {});
	const BottomLevel *Combined() const { return combined.get(); }

	// Source must be copy-readable. Rebind compute state before the next
	// consumer. Record the optional guard before each scene build. Serialize
	// replays and restore the instance buffer to COPY_DEST.
	void Record(ID3D12GraphicsCommandList4 *list) const;
	ID3D12Resource *Instances() const { return rows.get(); }
	UINT InstanceCount() const { return tlas.Inputs.NumDescs; }
	UINT64 Address() const { return tlas.DestAccelerationStructureData; }
};

class MaterialProbe {
public:
	struct Batch {
		UINT slot, channel, count;
		UINT64 source;
		bool integer;
	};
	struct Result {
		UINT status, primitive, x, y;
		std::array<UINT, 4> value;
	};
	static constexpr UINT capacity = 512;
	static constexpr UINT bytes = capacity * sizeof(Result);
	// Append after the scene build on the same list. Each batch reads one
	// original texture across all of its runs with one candidate UV channel.
	static std::unique_ptr<MaterialProbe> Record(ID3D12Device5 *device, ID3D12GraphicsCommandList4 *list,
		const PrivateScene &scene, ID3D12Resource *readback, UINT64 offset, UINT64 &budget);
	std::span<const Batch> Batches() const { return batches; }
private:
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> shaders[2];
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
	Microsoft::WRL::ComPtr<ID3D12Resource> output;
	std::vector<HitSurface> surfaces;
	std::vector<Batch> batches;
	MaterialProbe() = default;
};

struct LocalBinding {
	UINT offset; // Bytes from the start of the record, including the identifier.
	UINT64 value;
	bool operator==(const LocalBinding &) const = default;
};

struct ShaderRecord {
	std::span<const BYTE> expected;
	std::span<const LocalBinding> changes;
};

struct HitRecord {
	static constexpr UINT max_variants = 384;
	// A remapped hit can match one of several known prefixes. Any trailing
	// local arguments must remain valid for the replacement geometry.
	std::span<const ShaderRecord> variants;
};

struct HitInstance {
	UINT mask, contribution;
	// One entry per private geometry in BLAS order, including appended draws.
	// Empty entries require native bytes outside an isolated remap.
	std::span<const HitRecord> geometry;
	// Shared records may serve native rows only if the shader checks the resolved
	// BLAS address before reading any replacement-specific attributes.
	// NativeTable permits an unknown geometry count only for an unpatched
	// instance whose legal native lookups all stay in the unchanged prefix.
	enum class Access { RequireReplacement, ShaderChecksAddress, NativeTable };
	Access access = Access::RequireReplacement;
};

struct HitTrace {
	UINT mask, contribution, multiplier;
	// In TLAS order for full-row patches. For a unique-address remap, supply
	// only the target with mask 255 and RequireReplacement. Other instances
	// must use the native prefix exclusively.
	std::span<const HitInstance> instances;
};

struct DispatchInput {
	D3D12_DISPATCH_RAYS_DESC expected;
	const PrivateScene &scene;
	ID3D12Resource *raygen;
	ID3D12Resource *hits;
	ID3D12Resource *arguments = nullptr;
	UINT64 argument_offset = 0;
	D3D12_RESOURCE_STATES argument_state = D3D12_RESOURCE_STATE_COMMON;
};

class DispatchProgram {
	friend class GuardedDispatch;
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> check;
	Microsoft::WRL::ComPtr<ID3D12CommandSignature> command, bind_tables;
	DispatchProgram() = default;
public:
	static std::shared_ptr<DispatchProgram> Create(ID3D12Device5 *device);
};

class GuardedDispatch {
	using Buffer = Microsoft::WRL::ComPtr<ID3D12Resource>;
	std::shared_ptr<DispatchProgram> program;
	Buffer raygen, hits, arguments;
	std::shared_ptr<ID3D12Resource> plan, output, rows, table_command;
	UINT64 argument_offset, raygen_address, hit_address;
	bool transition_arguments;
	struct Layout {
		UINT argument_bytes, private_args_offset, raygen_bytes, first_patch, hit_stride, patch_count;
		UINT instance_offset, instance_count, guard_offset, required_count;
		UINT argument_prefix, native_bytes, table_bytes, live_prefix, contribution_offset;
	} layout;
	struct Plan;
	BYTE *submitted = nullptr;
	UINT submission_offset = 0;
	void SubmitLayout(const Layout &bindings, std::shared_ptr<ID3D12Resource> instances = {});
	GuardedDispatch() = default;
	void Check(ID3D12GraphicsCommandList4 *list) const;
	void Issue(ID3D12GraphicsCommandList4 *list, DecisionReadback decision) const;
public:
	~GuardedDispatch();
	// Reserve output before recording. Bind after Close on each serialized replay.
	// All live shader tables must remain shader-readable through dispatch.
	static std::unique_ptr<GuardedDispatch> PrepareIndirect(const SceneDevice &context, std::shared_ptr<DispatchProgram> program,
		ID3D12Resource *arguments, UINT64 offset, UINT64 &budget, UINT hit_capacity = 0,
		UINT plan_bytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
	void BindRaygen(const D3D12_DISPATCH_RAYS_DESC &desc, std::span<const BYTE, 40> prefix, UINT64 table);
	bool BindHits(const D3D12_DISPATCH_RAYS_DESC &desc, const PrivateScene &scene, ShaderRecord raygen,
		std::span<const HitTrace> traces);
	void Reset();

	// Cover all reachable TraceRay sites across submitted dimensions with the same
	// mask bounds and contributions. Pin descriptor and AS versions through replay.
	static std::unique_ptr<GuardedDispatch> Prepare(ID3D12Device5 *device, std::shared_ptr<DispatchProgram> program,
		const DispatchInput &input, ShaderRecord raygen, std::span<const HitTrace> traces, UINT64 &budget);

	// Keep tables shader-readable. Supply the actual argument state at
	// the call and serialize replays of the private output.
	template<class Restore>
	void Record(ID3D12GraphicsCommandList4 *list, Restore restore, DecisionReadback decision = {}) const
	{
		Check(list);
		restore();
		Issue(list, decision);
	}
};

}
