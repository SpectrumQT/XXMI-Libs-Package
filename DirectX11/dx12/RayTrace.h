#pragma once

#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "Dx12Common.h"
#include "RayScene.h"
#include "RasterDiagnostics.h"
#include "../DrawCallInfo.h"

class Dx12GraphicsCommandList;
class Dx12Device;
struct Dx12RaySamples;
struct Dx12RayTexture;
struct Dx12DescriptorSlot;
struct DxilSkinCache;
struct TextureOverride;

extern std::atomic<bool> dx12_sample_rays;
extern std::atomic<bool> dx12_track_scene;
extern std::atomic<bool> dx12_track_ray_materials;
extern std::atomic<bool> dx12_track_ray_commands;
extern std::atomic<bool> dx12_track_rays;
extern std::atomic<bool> dx12_track_ray_meshes;
extern std::atomic<UINT> dx12_ray_session;
struct Dx12RayOptions {
	bool automatic;
	bool trace, trace_meshes;
	bool visibility, materials, registration, raster;
	bool diagnostics, capture;
};
void Dx12ConfigureRayTrace(const Dx12RayOptions &options);
void Dx12TraceRasterSection(const TextureOverride &source, const std::wstring &path, UINT hash, const struct PaletteDeclaration &range);
class Dx12RasterPin;
class Dx12RayCall;
void Dx12RayFramePresented(Dx12Device *device);
void Dx12RaySubmitted();
void Dx12ApplySkinDetections(Dx12Device *device);
void Dx12TraceFence(ID3D12CommandQueue *queue, ID3D12Fence *fence, UINT64 value, UINT64 order, bool signal);
void Dx12TraceStateObject(Dx12Device *device, const D3D12_STATE_OBJECT_DESC *desc, ID3D12StateObject *parent, void **created);

struct Dx12SkinDetections {
	struct Match {
		UINT generation, frame;
		UINT64 record;
		Dx12Ray::Location draw;
		std::shared_ptr<const Dx12Ray::SkinIndexCheck> indices;
		Dx12Device *device;
	};
	std::map<UINT, Match> owners;
	void Submit(Dx12Device *device);
};

struct Dx12SkinBatch;

struct Dx12RayRecording {
	// A list begun while dormant lacks the writes preceding a possible DXR call.
	UINT session = dx12_ray_session.load();
	bool has_dxr = false;
	void RecordDXR();
	bool Active() const { return session && session == dx12_ray_session; }
	bool TracksCommands() const { return Active() && dx12_track_ray_commands; }
	bool TracksScene() const { return Active() && dx12_track_scene; }
	bool TracksMaterials() const { return Active() && dx12_track_ray_materials; }

	struct Deformation {
		UINT64 scope, fence;
		const Dx12Ray::VertexStream *stream = nullptr;
	};
	struct VolatileUav {
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		const Dx12DescriptorSlot *slot;
		UINT version;
		UINT64 resource;
	};
	struct VolatileRange {
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		std::span<const Dx12DescriptorSlot> slots;
		UINT64 table;
		UINT ordinal, param, base, space, offset;
	};
	struct CacheDispatch {
		enum Role { Output, Palette, Blends, Positions, Extra, VectorInput, VectorOutput, ViewCount };
		struct View {
			const Dx12DescriptorSlot *slot;
			UINT64 resource, first;
			UINT elements, format, kind;
		};
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		UINT ordinal;
		std::array<View, ViewCount> views;
		std::shared_ptr<const DxilSkinCache> layout;
		struct Constants {
			UINT64 address, resource, offset;
			UINT words;
		};
		Constants constants;
		UINT groups;
		UINT64 palette_address, extra_base;
		Dx12Ray::Range source, output;
		UINT hash_vb, hash_vb_srv;
		bool unique_output;
		std::optional<Deformation> deformation;
		struct Slice {
			UINT64 offset, bytes;
		};
		using Window = std::array<Slice, ViewCount>;
		std::optional<Window> Resolve() const;
		bool ViewsUnchanged() const;
	};
	static std::optional<CacheDispatch> SkinCacheSource(Dx12GraphicsCommandList *list, UINT groups);
	struct Projection {
		const TextureOverride *source;
		std::shared_ptr<const ProjectedDraws> selection;
	};
	struct CacheBuild {
		UINT ordinal, recorded_frame, hash, owner;
		UINT64 index_resource;
		D3D12_INDEX_BUFFER_VIEW indices;
		std::vector<Dx12Ray::SkinPlan::Section> sections;
		std::vector<Dx12Ray::SkinWindow> windows;
		std::vector<UINT> index_reads;
		std::vector<UINT> writers;
		std::map<UINT, Projection> projections;
		std::shared_ptr<const Dx12ProjectedSkin> skin;
		std::optional<UINT64> readback;
		std::weak_ptr<const Dx12Ray::RasterPose> pose;
		const char *failure = nullptr;
		UINT64 pose_budget = 0;
	};
	struct VertexFetch {
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		UINT ordinal, recorded_frame, recorded_present;
		std::shared_ptr<const DxilVertexFetch> layout;
		const Dx12DescriptorSlot *xyz = nullptr, *pair = nullptr, *channels = nullptr, *masked = nullptr;
		UINT64 address = 0, resource = 0, offset = 0;
		UINT cb_bytes = 0;
		std::vector<UINT> constants;
		bool native_geometry = false;
		const char *raster_fallback = "draw_scope";
		struct Request {
			UINT hash, owner, first, groups;
			Projection projection;
		};
		std::vector<Request> requests;
		Dx12Ray::Range previous{};
		UINT vertices = 0, native_vertices = 0;
		UINT table_parameter = UINT_MAX, cb_parameter = UINT_MAX;
		Dx12RasterPin *raster = nullptr;
		ID3D12Resource *inherited_indices = nullptr;
		bool indices_readable = true;
		static bool CanReadIndices(LONG state)
		{
			return state == D3D12_RESOURCE_STATE_COMMON || (state > 0 && (state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
		}
		std::unique_ptr<Dx12RasterLog::Draw> diagnostic;
	};
	struct VisibilityTable {
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		UINT64 source, expected, replacement;
		D3D12_CPU_DESCRIPTOR_HANDLE destination;
		UINT ordinal, count, slot;
		bool Matches() const;
		bool Resolve(UINT64 address) const;
	};
	struct Visibility {
		enum Kind { Native, Private, VerifyDescriptor, ResolveScene } kind = Native;
		UINT64 address = 0;
	};
	enum class DrawKind { Original, Native, ProcessedNative, Mod, Auxiliary, Unsupported };
	UINT64 id = 0;
	UINT ordinal = 0;
	UINT barrier_events = 0;
	UINT dropped = 0;
	bool writes_changed = false;
	bool Complete() const { return !dropped && !writes_changed; }
	bool published = false;
	bool predicated = false;
	UINT64 graphics_tables = 0, graphics_view_tables = 0, compute_tables = 0;
	ID3D12StateObject *pipeline = nullptr;
	D3D12_VERTEX_BUFFER_VIEW vb = {};
	D3D12_INDEX_BUFFER_VIEW ib = {};
	UINT64 skin = 0;
	struct Texture {
		Dx12Ray::MaterialTexture binding;
		UINT mip, mips, slice, slices;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> generated;
	};
	struct RasterPass {
		struct Source {
			const Dx12DescriptorSlot *descriptor;
			UINT64 resource;
			UINT slot;
			Dx12Ray::TextureView view;
		};
		Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
		UINT ordinal;
		size_t surface;
		std::shared_ptr<const Dx12Ray::HitMaterials> materials;
		std::vector<Source> sources;
	};
	std::vector<RasterPass> raster_passes;
	struct Stream {
		UINT slot, offset, bytes;
		UINT64 id, version;
		D3D12_VERTEX_BUFFER_VIEW view;
		Microsoft::WRL::ComPtr<ID3D12Resource> resource;
	};
	std::vector<Texture> textures;
	std::map<UINT64, std::shared_ptr<Dx12RayTexture>> texture_copies;
	UINT64 submissions = 0;
	std::optional<Dx12Ray::HitCoordinates> color_coordinates;
	std::vector<std::vector<Dx12Ray::MaterialTexture>> material_runs;
	std::vector<Stream> streams;
	std::map<Dx12Ray::IndexKey, Dx12Ray::IndexBlock::Result> blocks;
	struct MeshBuild {
		UINT64 skin;
		Dx12Ray::Selection selection;
		std::shared_ptr<Dx12Ray::SceneStorage> pin;
	};
	std::vector<MeshBuild> built;
	UINT first_frame = 0;
	LARGE_INTEGER closed = {};
	std::string events;
	std::vector<UINT64> table_uploads;
	std::vector<VolatileUav> volatile_uavs;
	std::vector<VolatileRange> volatile_srvs;
	std::vector<CacheDispatch> cache_dispatches;
	std::map<Dx12Ray::BufferSpan, Deformation> written_deltas;
	std::vector<Dx12Ray::SkinPlan::Writer> position_writes;
	std::map<Dx12Ray::Range, std::vector<UINT>> cache_outputs;
	std::vector<CacheBuild> cache_builds;
	std::vector<VertexFetch> vertex_fetches;
	std::unique_ptr<Dx12RasterLog::Draw> pending_unmatched;
	std::vector<Dx12RasterLog::Draw> native_unmatched;
	std::optional<VisibilityTable> late_visibility;
	Dx12RayCall *ray_call = nullptr;
	std::shared_ptr<Dx12RaySamples> samples;
	Dx12Ray::Recording meshes;
	std::map<Dx12Ray::Range, UINT64> skin_writes;
	UINT geometry_generation = 0;
	std::vector<Dx12Ray::GeometryHistory::Change> geometry_changes;
	void TrackGeometry(Dx12Ray::GeometryHistory::Change change);
	bool Captured() const { return published || !events.empty(); }

	void ResetOverrides();
	struct PixelPatch {
		ID3D12PipelineState *pipeline;
		const struct Dx12ShaderInfo *shader;
	};
	bool DrawRaster(Dx12GraphicsCommandList *list, UINT count, UINT start, PixelPatch patch = {});
	void BindTexture(Dx12GraphicsCommandList *list, UINT slot, UINT parameter, UINT offset, const struct ShimView &view);
	void Draw(Dx12GraphicsCommandList *list, DrawKind kind, UINT count, UINT instances, UINT start, INT base, UINT first,
		class ShimBuffer *buffer = nullptr, const struct Dx12ShaderInfo *pixel = nullptr);
	void Skipped(Dx12GraphicsCommandList *list);
	void RejectedIndices(Dx12GraphicsCommandList *list, const D3D12_INDEX_BUFFER_VIEW &view, UINT start, UINT count);
	void BuildMesh(Dx12GraphicsCommandList *list, ID3D12Resource *positions, UINT64 skin_write, UINT count, UINT stride);
	void Dispatch(Dx12GraphicsCommandList *list, UINT x, UINT y, UINT z, bool overrides = false);
	void Graphics(Dx12GraphicsCommandList *list);
	UINT64 Skin(Dx12GraphicsCommandList *list, UINT64 native, ID3D12Resource *replacement, UINT count, UINT stride);
	void Build(Dx12GraphicsCommandList *list, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC &desc);
	void Trace(Dx12GraphicsCommandList *list, const D3D12_DISPATCH_RAYS_DESC &desc);
	bool Indirect(Dx12GraphicsCommandList *list, const struct Dx12IndirectSignature &sig, ID3D12CommandSignature *signature, UINT maximum,
		ID3D12Resource *args, UINT64 offset, ID3D12Resource *count, UINT64 count_offset);
	void CopyAS(Dx12GraphicsCommandList *list, UINT64 dst, UINT64 src, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode);
	void Clear(Dx12GraphicsCommandList *list, ID3D12Resource *resource, UINT64 offset, UINT64 bytes);
	void Copy(Dx12GraphicsCommandList *list, ID3D12Resource *dst, ID3D12Resource *src,
		UINT64 dst_offset = 0, UINT64 src_offset = 0, UINT64 bytes = 0);
	void Barrier(Dx12GraphicsCommandList *list, const D3D12_RESOURCE_BARRIER &barrier);
	void IndexRead(Dx12GraphicsCommandList *list, ID3D12Resource *resource);
	void Unsupported(Dx12GraphicsCommandList *list, const char *reason);
	void PrepareReplay();
	static void SelectSkins(Dx12Device *device, std::span<Dx12RayRecording*> records);
	void ResolveSkinCache(Dx12Ray::Location submission, Dx12SkinBatch &skins);
	struct SceneCommands {
		ID3D12CommandList *scene = nullptr, *masks = nullptr;
	};
	SceneCommands ResolveTables(ID3D12CommandQueue *queue, UINT64 order, UINT index, bool prefix,
		std::vector<IUnknown*> &pins);
	void ResolveRaster(Dx12Device *device, Dx12Ray::Location location, Dx12SkinDetections &detections, Dx12SkinBatch &skins) const;
	void Submit(Dx12GraphicsCommandList *list, ID3D12CommandQueue *queue, UINT64 order, UINT index, INT64 submitted);
private:
	std::vector<UINT64> dispatch_writes;
	template<class Issue>
	Visibility DispatchVisibility(Dx12GraphicsCommandList *list, bool indirect, Issue issue);
};

struct Dx12SkinBatch {
	struct Palette;
	struct Section {
		std::optional<float> scale;
		bool requires_deltas, hidden;
	};
	struct Job {
		std::shared_ptr<const Dx12ProjectedSkin> skin;
		std::shared_ptr<Dx12RaySamples> samples;
		std::vector<Dx12RayRecording::CacheBuild*> builds;
		std::vector<UINT> palette;
		std::vector<Section> sections;
		std::vector<Dx12Ray::PaletteWindow> windows;
		std::shared_ptr<const Palette> retained;
		const Dx12Ray::VertexStream *deltas = nullptr;
	};
	std::vector<IUnknown*> &pins;
	std::vector<Job> jobs;
	std::vector<ID3D12CommandList*> updates;
	ID3D12CommandList *Prepare(Dx12Device *device, ID3D12CommandQueue *queue);
	std::shared_ptr<const Dx12Ray::RasterPose> Refresh(ID3D12CommandQueue *queue, const Dx12Ray::RasterHistory::Part &entry,
		const Dx12RayRecording::Projection &projection);
};
