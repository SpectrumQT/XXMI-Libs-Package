#pragma once

#include <d3d11_1.h>
#include <atomic>
#include <functional>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <INITGUID.h>

#include "DrawCallInfo.h"
#include "lod/Observation.h"

#include "CommandList.h"

#include "HackerInputLayout.h"
#include "HackerDevice.h"
#include "Globals.h"
#include "DHash64Gpu.h"
#include "SlotCache.h"

// {A3046B1E-336B-4D90-9FD6-234BC09B8687}
DEFINE_GUID(IID_HackerContext,
0xa3046b1e, 0x336b, 0x4d90, 0x9f, 0xd6, 0x23, 0x4b, 0xc0, 0x9b, 0x86, 0x87);


// Self forward reference for the factory interface.
class HackerContext;
DEFINE_GUID(IID_LodStreamStride,
0xe1e1541f, 0xb137, 0x42bf, 0xab, 0xac, 0xe7, 0x65, 0x0e, 0xc6, 0x05, 0xad);

HackerContext* HackerContextFactory(ID3D11Device1 *pDevice1, ID3D11DeviceContext1 *pContext1);

// The interfaces of a context (of_context) or device that QueryInterface
// answers with a stand-in of BindingProxy.h: through them the game reaches a
// context without going through HackerContext. IUnknown is left out, as it is
// the COM identity of DirectX's object; a context reached from it is like the
// device a resource gives back (see HackerContext::mGameSrvs).
bool IsBindingProxyInterface(REFIID riid, bool of_context);
// Set once the game has one of them without a stand-in (none could be made):
// HackerContext::mGameSrvs and mGameVertexBuffers are no longer used then. See
// NoteUnwrappedContext() in BindingProxy.h.
extern std::atomic<bool> game_has_unwrapped_context;

// Forward declaration to allow circular reference between HackerContext and HackerDevice. 
// We need this to allow each to reference the other as needed.

class HackerDevice;

enum class FrameAnalysisOptions;
struct ShaderOverride;


struct DrawContext
{
	MarkingMode marking = MarkingMode::INVALID;
	ID3D11PixelShader *oldPixelShader;
	ID3D11VertexShader *oldVertexShader;
	CommandList *post_commands[5];
	DrawCallInfo call_info;
	std::optional<LodObservation> lod;
	std::shared_ptr<const struct LodDirect> lod_plan;
	const struct LodMesh *lod_mesh = nullptr;
	bool pending_skin = false;
	Microsoft::WRL::ComPtr<ID3D11Buffer> original_blend;

	DrawContext(DrawCall type,
			UINT VertexCount, UINT IndexCount, UINT InstanceCount,
			UINT FirstVertex, UINT FirstIndex, UINT FirstInstance,
			ID3D11Buffer **indirect_buffer, UINT args_offset) :
		oldVertexShader(NULL),
		oldPixelShader(NULL),
		call_info(type, VertexCount, IndexCount, InstanceCount, FirstVertex, FirstIndex, FirstInstance,
				indirect_buffer, args_offset)
	{
		memset(post_commands, 0, sizeof(post_commands));
	}
};

struct DispatchContext
{
	CommandList *post_commands;
	DrawCallInfo call_info;

	DispatchContext(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ) :
		post_commands(NULL),
		call_info(DrawCall::Dispatch, 0, 0, 0, 0, 0, 0, NULL, 0, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ)
	{}

	DispatchContext(ID3D11Buffer **indirect_buffer, UINT args_offset) :
		post_commands(NULL),
		call_info(DrawCall::DispatchIndirect, 0, 0, 0, 0, 0, 0, indirect_buffer, args_offset)
	{}
};



// These are per-context so we shouldn't need locks
struct MappedResourceInfo {
	D3D11_MAPPED_SUBRESOURCE map;

	bool mapped_writable;
	void *orig_pData;
	size_t size;
	UINT bind_flags;

	UINT subresource;
	D3D11_MAP map_type;
	bool tracks_texture_subresource;

	MappedResourceInfo() :
		orig_pData(NULL),
		size(0),
		mapped_writable(false),
		bind_flags(0),
		subresource(0),
		map_type(D3D11_MAP_READ),
		tracks_texture_subresource(false)
	{}
};


// 1-6-18:  Current approach will be to only create one level of wrapping,
// specifically HackerDevice and HackerContext, based on the ID3D11Device1,
// and ID3D11DeviceContext1.  ID3D11Device1/ID3D11DeviceContext1 is supported
// on Win7+platform_update, and thus is a superset of what we need.  By
// using the highest level object supported, we can kill off a lot of conditional
// code that just complicates things. 
//
// The ID3D11DeviceContext1 will be supported on all OS except Win7 minus the 
// platform_update.  In that scenario, we will save a reference to the 
// ID3D11DeviceContext object instead, but store it and wrap it in HackerContext.
// 
// Specifically decided to not name everything *1, because frankly that is 
// was an awful choice on Microsoft's part to begin with.  Meaningless number
// completely unrelated to version/revision or functionality.  Bad.
// We will use the *1 notation for object names that are specific types,
// like the mOrigContext1 to avoid misleading types.
//
// Any HackerDevice will be the superset object ID3D11DeviceContext1 in all cases
// except for Win7 missing the evil platform_update.

// Matches for a fixed pipeline slot during one draw.
struct CheckTextureOverrideResult {
	static const unsigned MAX_MATCHES = 4;

	TextureCheckSlot slot;
	unsigned count;
	TextureOverride *matches[MAX_MATCHES];
};

struct DeferredTextureWrite {
	Microsoft::WRL::ComPtr<ID3D11Resource> destination, source;
	std::function<void(ResourceHandleInfo&, const ResourceHandleInfo*)> apply;
};

// Hierarchy:
//  HackerContext <- ID3D11DeviceContext1 <- ID3D11DeviceContext <- ID3D11DeviceChild <- IUnknown

class HackerContext : public ID3D11DeviceContext1
{
private:
	ID3D11Device1 *mOrigDevice1;
	ID3D11DeviceContext1 *mOrigContext1;
	ID3D11DeviceContext1 *mRealOrigContext1;
	HackerDevice *mHackerDevice;

	// These are per-context, moved from globals.h:
	uint32_t mCurrentVertexBuffers[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
	uint32_t mCurrentIndexBuffer; // Only valid while hunting=1
	struct VertexBufferBinding {
		ID3D11Buffer* buffer;
		UINT offset;
		UINT stride;
	} mCurrentVertexBuffersBindings[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
	struct IndexBufferBinding {
		ID3D11Buffer* buffer;
		UINT offset;
		DXGI_FORMAT format;
		bool is_explicit;
	} mCurrentIndexBufferBinding;
	std::vector<ID3D11Resource *> mCurrentRenderTargets;
	ID3D11Resource *mCurrentDepthTarget;
	UINT mCurrentPSUAVStartSlot;
	UINT mCurrentPSNumUAVs;

	Microsoft::WRL::ComPtr<HackerInputLayout> mCurrentInputLayout;
	Microsoft::WRL::ComPtr<HackerInputLayout> mOriginalInputLayout;
	Microsoft::WRL::ComPtr<HackerInputLayout> mOverrideInputLayout;
	bool mInputLayoutOverridden = false;

	void ResetTrackedPipelineState();

	InitialTexturesSnapshot mInitialTexturesSnapshot;

	struct NoOverwriteMapping {
		ID3D11Resource *resource;
		ResourceHandleInfo *info;
		void *driver;
		std::unique_ptr<BufferMapShadow> shadow;
	};
	std::vector<NoOverwriteMapping> mNoOverwriteMaps;
	bool FinishNoOverwrite(ID3D11Resource *resource);
	bool mImmediateContext;
	LodBatch mDeferredLod;
	std::vector<DeferredTextureWrite> mDeferredTextureWrites;
	void ApplyTextureWrites(std::span<const DeferredTextureWrite> writes);
	template<typename Action>
	void TrackTextureWrite(ID3D11Resource *destination, ID3D11Resource *source, Action action);
	void TrackTextureUpload(ID3D11Resource *resource, UINT subresource, const D3D11_BOX *box, bool discard);
	void DiscardTexture(ID3D11Resource *resource);
	void DiscardTextureView(ID3D11Resource *resource, ID3D11View *view);
	void UpdateTextureResourceStateFromCopy(ID3D11Resource* dstResource, ID3D11Resource* srcResource);
	void UpdateTextureGenerateMipsState(ID3D11ShaderResourceView* pShaderResourceView);
	void UpdateTextureSubresourceStateFromResolve(ID3D11Resource* pDstResource, UINT DstSubresource, ID3D11Resource* pSrcResource, UINT SrcSubresource);
	void UpdateTextureSubresourceStateFromCopy(
		ID3D11Resource* pDstResource,
		UINT DstSubresource,
		UINT DstX,
		UINT DstY,
		UINT DstZ,
		ID3D11Resource* pSrcResource,
		UINT SrcSubresource,
		const D3D11_BOX* pSrcBox,
		UINT CopyFlags = 0);
	std::vector<Microsoft::WRL::ComPtr<ID3D11Resource>> mDeferredBufferWrites;
	std::unordered_set<ID3D11Resource*> mDeferredWriteSet;
	struct DeferredBufferData {
		std::unique_ptr<ResourceHandleInfo> info;
		bool valid = false;
	};
	std::unordered_map<ID3D11Resource*, DeferredBufferData> mDeferredBufferData;
	bool mUntrackedDeferredWrites = false;
	void InvalidateBufferWrite(ID3D11Resource *resource);
	void InvalidateLodBuffer(ID3D11Resource *resource);
	void InvalidateLodUavs(UINT count, ID3D11UnorderedAccessView *const *views);
	void UpdateBufferCache(ID3D11Resource *dst, const D3D11_BOX *box, const void *src, UINT flags);
	void CopyBufferCache(ID3D11Resource *src, ID3D11Resource *dst, UINT offset, const D3D11_BOX *box, UINT flags);
	ID3D11Resource *mLastNoOverwriteResource = nullptr;
	ResourceHandleInfo *mLastNoOverwriteInfo = nullptr;
	uint64_t mLastNoOverwriteGeneration = 0;
	void TrackNoOverwrite(ID3D11Resource *resource, D3D11_MAPPED_SUBRESOURCE *mapped);

	// Used for deny_cpu_read, track_texture_updates and constant buffer matching
	// What this context has mapped and tracks, which is rarely more than
	// one resource at a time and comes and goes with every constant buffer
	// a game writes: side by side arrays searched in order, which unlike a
	// map allocate nothing once they have grown:
	std::vector<ID3D11Resource*> mMappedResources;
	std::vector<MappedResourceInfo> mMappedResourceInfos;
	size_t FindMappedResource(ID3D11Resource *resource, UINT subresource) const
	{
		for (size_t i = 0; i < mMappedResources.size(); i++) {
			if (mMappedResources[i] == resource && mMappedResourceInfos[i].subresource == subresource)
				return i;
		}
		return mMappedResources.size();
	}

	// The memory a small mapping was diverted to, kept for the next one of
	// the same size: one block a size, for sizes that are multiples of 16
	// (as those of constant buffers are):
	static const size_t DIVERT_REUSE_MAX = 4096;
	void *mDivertSpares[DIVERT_REUSE_MAX / 16 + 1];
	void* AllocDiverted(size_t size);
	void FreeDiverted(void *data, size_t size);
	DHash64Gpu mDHasher;

	unsigned draw_number;
	unsigned dispatch_number;

	// Whether the shader the game bound to each stage may still be waiting
	// for deferred ShaderRegex analysis. This is worked out from the lookup
	// SetShader() does anyway, so that draw and dispatch calls only take the
	// lock for the rare shader that still needs analysing instead of for
	// every bound shader on every call. When G->deferred_shader_generation
	// moves on all stages are rechecked, since shaders that are still bound
	// may have become candidates again:
	bool mVertexShaderDeferredPending;
	bool mHullShaderDeferredPending;
	bool mDomainShaderDeferredPending;
	bool mGeometryShaderDeferredPending;
	bool mPixelShaderDeferredPending;
	bool mComputeShaderDeferredPending;
	unsigned mDeferredShaderGeneration;

	// Direct mapped cache in front of G->mShaderOverrideMap for the lookups
	// every draw call does for each of its bound shaders. Entries (misses
	// included) are only valid while G->shader_override_generation matches:
	static const unsigned SHADER_OVERRIDE_CACHE_BITS = 10;
	struct ShaderOverrideCacheEntry {
		UINT64 hash;
		struct ShaderOverride *shader_override;
		unsigned generation;
	} mShaderOverrideCache[1 << SHADER_OVERRIDE_CACHE_BITS];

	// What mShaders and mReloadedShaders have for a shader the game binds,
	// which it does about as often as it draws. Entries are only valid
	// while G->shader_handle_generation matches, and reload_info points
	// into mReloadedShaders, so what it says of the shader is read as it
	// is now:
	static const unsigned SHADER_HANDLE_CACHE_BITS = 11;
	struct ShaderHandleCacheEntry {
		ID3D11DeviceChild *shader;
		UINT64 hash;
		struct OriginalShaderInfo *reload_info;
		unsigned generation;
		bool hash_found;
		// Filled in by GuardShaderResources() when it first needs them, of the
		// shader that really runs in place of this one, which reloading changes:
		ID3D11DeviceChild *buffer_srv_slots_shader;
		UINT64 buffer_srv_slots[2];
		// mShaderBindingsCache for hash, filled in by BoundShaderInfo() when
		// it first finds it. Its entries are never replaced or taken out:
		const struct ShaderBindings *bindings;
	} mShaderHandleCache[1 << SHADER_HANDLE_CACHE_BITS];
	const ShaderHandleCacheEntry* LookupShaderHandle(ID3D11DeviceChild *shader);

	// Checks of the same fixed slot share matches, including misses, from the
	// start of BeforeDraw() to the end of AfterDraw(), for command lists
	// run with the DrawCallInfo of that draw call. Running a command that
	// might change the bindings forgets the results for the slots it may
	// have bound to, which is all of them unless the command is known to
	// keep to certain slots. Results that do not fit in here (too many of
	// them, or too many matches in one) are just looked up again:
	static const unsigned MAX_CHECK_TEXTURE_OVERRIDE_RESULTS = 32;
	CheckTextureOverrideResult mCheckTextureOverrideResults[MAX_CHECK_TEXTURE_OVERRIDE_RESULTS];
	unsigned mCheckTextureOverrideResultCount;
	DrawContext *mLodDraw = nullptr;
	struct SkinOutput {
		Microsoft::WRL::ComPtr<ID3D11Buffer> original, replacement;
		const LodMesh *mesh = nullptr;
		uint32_t frame, position, uv, blend, count;
		LodIndex primary{};
		bool bound;
	};
	std::unordered_map<ID3D11Buffer *, SkinOutput> lod_outputs;
	struct SkinReadback {
		Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
		uint32_t position, blend, count, stride;
		bool separate_uv;
	};
	SkinReadback lod_readback{};
	void FinishLodReadback();
	uint64_t lod_generation = 0;
	uint32_t lod_output_bytes = 0;
	uint32_t lod_frame = 0;
	ID3D11Buffer *lod_target = nullptr;
	void SkinLod(UINT count);
	const LodMesh *FindLodSkin(const DrawCallInfo &call);
	bool BindLodSkin(const LodMesh &mesh);
	std::array<CheckTextureOverrideCommand *, 3> lod_checks;
	std::vector<std::pair<CheckTextureOverrideCommand *, UINT>> lod_posts;
	bool PrepareLodMesh(const LodMesh &mesh);
	bool PrepareLodBuffers(const LodMesh &mesh, ID3D11Buffer **buffers = nullptr);
	struct {
		ID3D11Buffer *streams[3], *index;
		UINT strides[3], offsets[3], index_offset;
		DXGI_FORMAT format;
		bool previous_skin, split_blend;
	} mLodBindings;
	// Where the search for a result starts: a command list asks for them
	// in the order it noted them, so that is the one after the last found:
	mutable unsigned mCheckTextureOverrideResultHint;
	const DrawCallInfo *mCheckTextureOverrideResultsDraw;

	// Views that command lists created to bind a resource by reference to a
	// t slot, so that binding the same resource again need not create
	// another. An operation remembers the view it used last by itself, but
	// that is no help to one that binds a different resource every time it
	// runs, such as those putting back the textures the game had bound
	// after each modded draw call: every run would destroy the view of the
	// previous one and create its own. A few entries per bucket, the bucket
	// chosen by resource. Each view keeps its resource alive, so those that
	// go unused for a whole frame are dropped:
	static const unsigned SHADER_RESOURCE_VIEW_CACHE_BUCKET_BITS = 8;
	static const unsigned SHADER_RESOURCE_VIEW_CACHE_WAYS = 4;
	struct ShaderResourceViewCacheEntry {
		ID3D11View *view;
		ID3D11Resource *resource;
		// What the view was created from besides the resource:
		UINT stride, offset, buf_size;
		DXGI_FORMAT format;
		ResourceCopyOptions options;
		unsigned frame_no;
	} mShaderResourceViewCache[SHADER_RESOURCE_VIEW_CACHE_WAYS << SHADER_RESOURCE_VIEW_CACHE_BUCKET_BITS];
	unsigned mShaderResourceViewCacheCount;
	unsigned mShaderResourceViewCacheFrame;
	ShaderResourceViewCacheEntry* ShaderResourceViewCacheBucket(ID3D11Resource *resource);
	void ExpireShaderResourceViews();

	FlatHashMap<UINT, ID3D11Buffer*> mReadbackBuffers = FlatHashMap<UINT, ID3D11Buffer*>(64);

	// These private methods are utility routines for HackerContext.
	void BeforeDraw(DrawContext &data, bool hunting_only = false);
	void AfterDraw(DrawContext &data);
	bool BeforeDispatch(DispatchContext *context);
	void AfterDispatch(DispatchContext *context);
	template <class ID3D11Shader,
		void (__stdcall ID3D11DeviceContext::*GetShaderVS2013BUGWORKAROUND)(ID3D11Shader**, ID3D11ClassInstance**, UINT*),
		void (__stdcall ID3D11DeviceContext::*SetShaderVS2013BUGWORKAROUND)(ID3D11Shader*, ID3D11ClassInstance*const*, UINT)
	>
	bool DeferredShaderReplacement(ID3D11DeviceChild *shader, UINT64 hash, const wchar_t *shader_type);
	void UpdateDeferredShaderGeneration();
	void DeferredShaderReplacementBeforeDraw();
	void DeferredShaderReplacementBeforeDispatch();
	bool ExpandRegionCopy(ID3D11Resource *pDstResource, UINT DstX,
		UINT DstY, ID3D11Resource *pSrcResource, const D3D11_BOX *pSrcBox,
		UINT *replaceDstX, D3D11_BOX *replaceBox);
	bool MapDenyCPURead(ID3D11Resource *pResource, UINT Subresource,
			D3D11_MAP MapType, UINT MapFlags,
			D3D11_MAPPED_SUBRESOURCE *pMappedResource);
	void TrackAndDivertMap(HRESULT map_hr, ID3D11Resource *pResource,
		UINT Subresource, D3D11_MAP MapType, UINT MapFlags,
		D3D11_MAPPED_SUBRESOURCE *pMappedResource);
	void TrackAndDivertUnmap(ID3D11Resource *pResource, UINT Subresource);
	void ProcessShaderOverride(ShaderOverride *shaderOverride, bool isPixelShader, DrawContext *data);
	ID3D11PixelShader* SwitchPSShader(ID3D11PixelShader *shader);
	ID3D11VertexShader* SwitchVSShader(ID3D11VertexShader *shader);
	void RecordDepthStencil(ID3D11DepthStencilView *target);
	template <void (__stdcall ID3D11DeviceContext::*GetShaderResources)(THIS_
		UINT StartSlot,
		UINT NumViews,
		ID3D11ShaderResourceView **ppShaderResourceViews)>
	void RecordShaderResourceUsage(std::map<UINT64, ShaderInfoData> &ShaderInfo, UINT64 currentShader);
	void _RecordShaderResourceUsage(ShaderInfoData *shader_info,
			ID3D11ShaderResourceView *views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT]);
	void RecordGraphicsShaderStats();
	void RecordComputeShaderStats();
	void RecordPeerShaders(std::set<UINT64> *PeerShaders, UINT64 this_shader_hash);
	void RecordRenderTargetInfo(ID3D11RenderTargetView *target, UINT view_num);
	ID3D11Resource* RecordResourceViewStats(ID3D11View *view, std::set<uint32_t> *resource_info);

	// Templates to reduce duplicated code:
	template <class ID3D11Shader,
		 void (__stdcall ID3D11DeviceContext::*OrigSetShader)(THIS_
				 ID3D11Shader *pShader,
				 ID3D11ClassInstance *const *ppClassInstances,
				 UINT NumClassInstances)
		 >
	STDMETHODIMP_(void) SetShader(THIS_
		/* [annotation] */
		__in_opt ID3D11Shader *pShader,
		/* [annotation] */
		__in_ecount_opt(NumClassInstances) ID3D11ClassInstance *const *ppClassInstances,
		UINT NumClassInstances,
		std::set<UINT64> *visitedShaders,
		UINT64 selectedShader,
		UINT64 *currentShaderHash,
		Microsoft::WRL::ComPtr<ID3D11Shader> &currentShaderHandle,
		bool *deferredPending);
	template <void (__stdcall ID3D11DeviceContext::*OrigSetShaderResources)(THIS_
			UINT StartSlot,
			UINT NumViews,
			ID3D11ShaderResourceView *const *ppShaderResourceViews)>
	void BindResources();
	template <void (__stdcall ID3D11DeviceContext::*OrigSetShaderResources)(THIS_
			UINT StartSlot,
			UINT NumViews,
			ID3D11ShaderResourceView *const *ppShaderResourceViews)>
	void SetShaderResources(int stage, UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView *const *ppShaderResourceViews);

protected:
	// Allow FrameAnalysisContext access to these as an interim measure
	// until it has been further decoupled from HackerContext. Be wary of
	// relying on these - they will be zero in release mode with no
	// ShaderOverrides / ShaderRegex:
	UINT64 mCurrentVertexShader;
	UINT64 mCurrentHullShader;
	UINT64 mCurrentDomainShader;
	UINT64 mCurrentGeometryShader;
	UINT64 mCurrentPixelShader;
	UINT64 mCurrentComputeShader;

	// A live reloaded or ShaderRegex replacement runs in place of the handle
	// the game bound:
	ID3D11DeviceChild* RunningShader(ID3D11DeviceChild *handle);

public:
	// On D3D12 there are no Draw* and Dispatch methods of ours for the
	// game to call: dx12/DrawPath.cpp tells us of the game's calls with
	// these, along with the shaders the Set*Shader methods would have seen
	void Dx12BeforeDraw(DrawContext &data, const UINT64 *shader_hashes, bool hunting_only = false);
	void Dx12AfterDraw(DrawContext &data);
	std::vector<std::pair<const CommandList*, PixelSlotMap>> material_restores;
	struct MaterialMatch {
		const CommandList *list;
		UINT inherited;
		std::optional<PixelSlotMap> slots;
	};
	std::vector<MaterialMatch> material_matches;
	struct MaterialSlot {
		UINT slot;
		uint8_t role;
		UINT param_index = UINT_MAX;
		float activation;
		Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> previous, replacement;
		bool inherited;
		bool command_bound;
	};
	std::vector<MaterialSlot> material_slots, effect_slots, color_slots;
	std::vector<DirectX::XMFLOAT4> material_params;
	DirectX::XMFLOAT4 &MaterialParam(UINT index);
	struct EmissionState {
		DirectX::XMFLOAT4 color{};
		Microsoft::WRL::ComPtr<ID3D11Buffer> staging;
		UINT queued_frame = UINT_MAX;
		UINT captured_frame = UINT_MAX;
		UINT pending_offset = UINT_MAX;
	};
	std::vector<EmissionState> emission_states;
	uint64_t emission_generation = 0;
	struct {
		const struct TextureLayout *layout;
		const struct ShaderBindings *shader;
		float pass;
	} material_selection{};
	void RestoreMaterial(CommandListState *state = nullptr, MaterialPart part = MaterialPart::All);
	void UpdateMaterialBindings(CommandListState *state, UINT first, UINT count, ID3D11ShaderResourceView *const *views);
	bool FlushIniParams();
	// Has the input layout of the pipeline of the game's draw set as the
	// current one, which D3D12 has no call for
	void Dx12PublishInputLayout();
	bool Dx12BeforeDispatch(DispatchContext *context, UINT64 shader_hash);
	void Dx12AfterDispatch(DispatchContext *context);
	// The shader of the type ('v', 'p', ...) in the game's draw or dispatch
	// that is being handled, which has no D3D11 object to look up. 0 if
	// there is none or this is not D3D12.
	UINT64 Dx12CurrentShader(wchar_t shader_type);
	struct ShaderOverride* LookupShaderOverride(UINT64 hash);
	// What that shader declares at its registers, where that is known
	// without a D3D11 object: for a draw of a Vulkan game. NULL otherwise.
	const struct ShaderBindings* Dx12CurrentShaderBindings(wchar_t shader_type);
	// What G->mShaderOverrideMap and G->mShaderBindingsCache have for the
	// hash of a shader the game created, looked up through the caches of
	// this context. False if the shader has no hash. Either output may be
	// NULL when not needed.
	bool BoundShaderInfo(ID3D11DeviceChild *shader, struct ShaderOverride **shader_override,
			const struct ShaderBindings **bindings);
	// The context over the D3D12 shim, whose game textures have no
	// D3D11 resource to read
	bool IsDx12ShimContext() const;

	HackerContext(ID3D11Device1 *pDevice1, ID3D11DeviceContext1 *pContext1);
	~HackerContext();

	void SetHackerDevice(HackerDevice *pDevice);
	HackerDevice* GetHackerDevice();
	void Bind3DMigotoResources();
	void InitIniParams();
	ID3D11DeviceContext1* GetPossiblyHookedOrigContext1();
	ID3D11DeviceContext1* GetPassThroughOrigContext1();
	void GetShaderHashes(UINT64 hashes[5]);

	// public to allow CommandList access
	virtual void FrameAnalysisLog(const char *fmt, ...);
	virtual void FrameAnalysisTrigger(FrameAnalysisOptions new_options);
	virtual void FrameAnalysisDump(ID3D11Resource *resource, FrameAnalysisOptions options,
		const wchar_t *target, DXGI_FORMAT format, UINT stride, UINT offset);

	unsigned GetDrawNumber() const { return draw_number; };
	unsigned GetDispatchNumber() const { return dispatch_number; };
	unsigned GetCallNumber() const { return draw_number + dispatch_number; };
	// The snapshot is keyed by call number, which starts over each frame
	void ResetCallCounters() { draw_number = 0; dispatch_number = 0; mInitialTexturesSnapshot.Clear(); };

	// public to allow CommandList access, see mCheckTextureOverrideResults:
	void NoteCheckTextureOverrideResult(TextureCheckSlot slot, const DrawCallInfo *call_info, const TextureOverrideMatches &matches)
	{
		if (!call_info || call_info != mCheckTextureOverrideResultsDraw)
			return;
		if (mCheckTextureOverrideResultCount >= MAX_CHECK_TEXTURE_OVERRIDE_RESULTS
		 || matches.size() > CheckTextureOverrideResult::MAX_MATCHES)
			return;

		CheckTextureOverrideResult &result = mCheckTextureOverrideResults[mCheckTextureOverrideResultCount++];
		result.slot = slot;
		result.count = (unsigned)matches.size();
		for (unsigned i = 0; i < result.count; i++)
			result.matches[i] = matches[i];
	}
	// Whether command lists run with call_info belong to the draw call in
	// progress, from the start of BeforeDraw() to the end of AfterDraw():
	bool InDrawCommandLists(const DrawCallInfo *call_info) const
	{
		return call_info && call_info == mCheckTextureOverrideResultsDraw;
	}
	const LodDirect *LodBlend(const DrawCallInfo *call_info) const
	{
		return mLodDraw && &mLodDraw->call_info == call_info ? mLodDraw->lod_plan.get() : nullptr;
	}
	bool PrepareLodBlend();
	void CheckLodSkin(const DrawCallInfo *call, UINT slot);
	bool RunLodMeshCheck(CheckTextureOverrideCommand &check, CommandListState *state, ResourceCopyTarget &target);
	const LodMesh *ReplacementMesh(const DrawCallInfo *call) const
	{
		return mLodDraw && &mLodDraw->call_info == call ? mLodDraw->lod_mesh : nullptr;
	}
	// The output views bound while the command lists of the draw call in
	// progress run, as the output filters (o0, od) first read them. Held
	// without references, as they stay bound until something binds others:
	// whatever binds output views on this context forgets them, and so
	// does the start and end of each draw call.
	ID3D11RenderTargetView *mDrawOutputRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
	ID3D11DepthStencilView *mDrawOutputDsv;
	bool mDrawOutputRtvsKnown, mDrawOutputDsvKnown;
	void ForgetDrawOutputViews() { mDrawOutputRtvsKnown = mDrawOutputDsvKnown = false; }

	// Copy matches before running commands that may invalidate the slot.
	const CheckTextureOverrideResult* FindCheckTextureOverrideResult(TextureCheckSlot slot, const DrawCallInfo *call_info) const
	{
		if (!InDrawCommandLists(call_info))
			return NULL;
		unsigned hint = mCheckTextureOverrideResultHint;
		if (hint < mCheckTextureOverrideResultCount && mCheckTextureOverrideResults[hint].slot == slot) {
			mCheckTextureOverrideResultHint = hint + 1;
			return &mCheckTextureOverrideResults[hint];
		}
		for (unsigned i = 0; i < mCheckTextureOverrideResultCount; i++) {
			if (mCheckTextureOverrideResults[i].slot == slot) {
				mCheckTextureOverrideResultHint = i + 1;
				return &mCheckTextureOverrideResults[i];
			}
		}
		return NULL;
	}
	unsigned CountCachedTextureMisses(const std::vector<CheckTextureOverrideBatch::Check> &checks, const DrawCallInfo *call_info) const
	{
		if (!mCheckTextureOverrideResultCount || !InDrawCommandLists(call_info))
			return 0;
		// Slot writes can reorder the survivors. Stop at the first slot
		// that needs a lookup or could run a command and change bindings.
		unsigned first = mCheckTextureOverrideResultHint;
		if (first + checks.size() > mCheckTextureOverrideResultCount)
			first = 0;
		unsigned skipped = 0;
		while (skipped < checks.size() && first + skipped < mCheckTextureOverrideResultCount) {
			const auto &result = mCheckTextureOverrideResults[first + skipped];
			if (result.count || result.slot != checks[skipped].slot)
				break;
			++skipped;
		}
		mCheckTextureOverrideResultHint = first + skipped;
		return skipped;
	}
	unsigned CheckTextureOverrideResultCount() const { return mCheckTextureOverrideResultCount; }
	void ForgetCheckTextureOverrideResults() { mCheckTextureOverrideResultCount = 0; };
	// As above, for a command known to have bound to these slots only, see
	// CommandListCommand::binds_known_slots:
	void ForgetCheckTextureOverrideResults(ResourceCopyTargetType type, wchar_t shader_type, unsigned first_slot, unsigned slot_count)
	{
		for (unsigned i = 0; i < mCheckTextureOverrideResultCount; ) {
			const TextureCheckSlot &target = mCheckTextureOverrideResults[i].slot;
			bool bound = target.type == static_cast<uint32_t>(type);

			// There is only the one ib, and vb slots belong to no stage:
			if (bound && type != ResourceCopyTargetType::INDEX_BUFFER) {
				bound = target.slot >= first_slot && target.slot - first_slot < slot_count;
				if (type != ResourceCopyTargetType::VERTEX_BUFFER)
					bound = bound && target.shader_type == shader_type;
			}

			if (bound)
				mCheckTextureOverrideResults[i] = mCheckTextureOverrideResults[--mCheckTextureOverrideResultCount];
			else
				i++;
		}
	}

	// public to allow CommandList access, see mShaderResourceViewCache. A
	// view is only recalled for the exact parameters one was noted with, and
	// is the caller's to release. NULL if there is none:
	ID3D11View* RecallShaderResourceView(ID3D11Resource *resource, UINT stride, UINT offset,
			DXGI_FORMAT format, UINT buf_size, ResourceCopyOptions options);
	void NoteShaderResourceView(ID3D11View *view, ID3D11Resource *resource, UINT stride, UINT offset,
			DXGI_FORMAT format, UINT buf_size, ResourceCopyOptions options);

	ID3D11Buffer* GetReadbackBuffer(UINT size);

	void DeferInputLayoutOverride(HackerInputLayout* pInputLayout);
	void OverrideInputLayout();
	void RestoreInputLayout();

	// t slots a command list bound a view to and the game has not bound since,
	// one bit a slot for each stage (vs, hs, ds, gs, ps, cs). The driver reads a
	// texture in a slot the shader declares as a structured or raw buffer as
	// memory from the texture's address on, with no bounds check, which faults
	// the GPU if that address is not mapped. These slots get checked before a
	// draw or dispatch.
	UINT64 mCommandListSrvSlots[6][2] = {};
	// While a custom shader runs: what its shaders of the stages it replaces
	// declare (CustomShader::buffer_srv_slots), which the current handles do not say.
	const UINT64 *mCustomShaderSrvSlots[6] = {};
	void NoteCommandListSrv(wchar_t shader_type, UINT slot, bool bound);
	bool IsCommandListSrv(wchar_t shader_type, UINT slot) const;
	bool GuardShaderResources(bool compute);
	void ForgetCommandListSrvs(int stage, UINT first, UINT count)
	{
		UINT64 *slots = mCommandListSrvSlots[stage];
		if (!(slots[0] | slots[1]))
			return;
		for (UINT i = first; i < first + count && i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; i++)
			slots[i >> 6] &= ~(1ull << (i & 63));
	}
	// The views and vertex buffers bound through the methods of this context
	// or its stand-in (GetBindingProxy()), held without references, for the
	// slots whose bit is set. They are only
	// used to skip a slot whose resource is known to match no TextureOverride
	// (see CheckTextureOverrideBatch::run): what DirectX may have unbound since
	// (a resource bound for output, ClearState) is null, which matches nothing
	// either. Forgotten wherever 3DMigoto binds to these slots itself. Not used
	// once the game could bind past both, see game_has_unwrapped_context. A
	// context the game reaches through the device of a resource or view
	// (GetDevice), or through an IUnknown, is DirectX's own and goes unnoticed.
	static const unsigned GAME_BINDING_SLOTS = 32;
	ID3D11ShaderResourceView *mGameSrvs[6][GAME_BINDING_SLOTS];
	uint32_t mGameSrvsKnown[6] = {};
	ID3D11Buffer *mGameVertexBuffers[GAME_BINDING_SLOTS];
	uint32_t mGameVertexBuffersKnown = 0;
	// The stand-in (BindingProxy.h) of this context for the interfaces it does
	// not implement, made when the game first asks for one:
	IUnknown *mBindingProxy = nullptr;
	IUnknown* GetBindingProxy();
	// Below feature level 10.1 there are 16 vertex buffer slots:
	UINT mVertexInputSlots = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
	// A call DirectX may have refused (slots out of range, no array) makes the
	// slots unknown instead:
	void NoteGameSrvs(int stage, UINT first, UINT count, ID3D11ShaderResourceView *const *views)
	{
		const bool valid = views && first <= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT
			&& count <= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - first;
		for (UINT i = 0; i < count && first + i < GAME_BINDING_SLOTS; i++) {
			if (valid) {
				mGameSrvs[stage][first + i] = views[i];
				mGameSrvsKnown[stage] |= 1u << (first + i);
			} else {
				mGameSrvsKnown[stage] &= ~(1u << (first + i));
			}
		}
	}
	void NoteGameVertexBuffers(UINT first, UINT count, ID3D11Buffer *const *buffers, const UINT *strides, const UINT *offsets)
	{
		const bool valid = buffers && strides && offsets && first <= mVertexInputSlots
			&& count <= mVertexInputSlots - first;
		for (UINT i = 0; i < count && first + i < GAME_BINDING_SLOTS; i++) {
			if (valid) {
				mGameVertexBuffers[first + i] = buffers[i];
				mGameVertexBuffersKnown |= 1u << (first + i);
			} else {
				mGameVertexBuffersKnown &= ~(1u << (first + i));
			}
		}
	}
	void ForgetGameBindings()
	{
		memset(mGameSrvsKnown, 0, sizeof(mGameSrvsKnown));
		mGameVertexBuffersKnown = 0;
	}
	void RecordCommandListBufferWrite(ID3D11Resource *resource);
	ResourceHandleInfo *GetDeferredBufferData(ID3D11Resource *resource) const;
	bool DeferredResourceWritten(ID3D11Resource *resource) const;
	void InvalidateViewWrite(ID3D11View *view, bool discard = false);
	void ApplyCommandListWrites(ID3D11CommandList *list);
	bool IsImmediateContext() const { return mImmediateContext; }
	void ForgetGameBindings(ResourceCopyTargetType type, wchar_t shader_type, unsigned first, unsigned count);
	InitialTexturesSnapshot& GetInitialTexturesSnapshot() { return mInitialTexturesSnapshot; }

	// Public to allow CommandList access:
	SlotCache mSlotCache;

	HRESULT ComputeTextureHashes(std::span<DHash64Gpu::Job> jobs);

	// These are the shaders the game has set, which may be different from
	// the ones we have bound to the pipeline:
	Microsoft::WRL::ComPtr<ID3D11VertexShader> mCurrentVertexShaderHandle;
	Microsoft::WRL::ComPtr<ID3D11PixelShader> mCurrentPixelShaderHandle;
	Microsoft::WRL::ComPtr<ID3D11ComputeShader> mCurrentComputeShaderHandle;
	Microsoft::WRL::ComPtr<ID3D11GeometryShader> mCurrentGeometryShaderHandle;
	Microsoft::WRL::ComPtr<ID3D11DomainShader> mCurrentDomainShaderHandle;
	Microsoft::WRL::ComPtr<ID3D11HullShader> mCurrentHullShaderHandle;

	/*** IUnknown methods ***/

	HRESULT STDMETHODCALLTYPE QueryInterface(
		/* [in] */ REFIID riid,
		/* [iid_is][out] */ _COM_Outptr_ void __RPC_FAR *__RPC_FAR *ppvObject);

	ULONG STDMETHODCALLTYPE AddRef(void);

	ULONG STDMETHODCALLTYPE Release(void);


	/** ID3D11DeviceChild **/

	void STDMETHODCALLTYPE GetDevice(
		/* [annotation] */
		_Out_  ID3D11Device **ppDevice);

	HRESULT STDMETHODCALLTYPE GetPrivateData(
		/* [annotation] */
		_In_  REFGUID guid,
		/* [annotation] */
		_Inout_  UINT *pDataSize,
		/* [annotation] */
		_Out_writes_bytes_opt_(*pDataSize)  void *pData);

	HRESULT STDMETHODCALLTYPE SetPrivateData(
		/* [annotation] */
		_In_  REFGUID guid,
		/* [annotation] */
		_In_  UINT DataSize,
		/* [annotation] */
		_In_reads_bytes_opt_(DataSize)  const void *pData);

	HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(
		/* [annotation] */
		_In_  REFGUID guid,
		/* [annotation] */
		_In_opt_  const IUnknown *pData);


	/** ID3D11DeviceContext **/

	void STDMETHODCALLTYPE VSSetConstantBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers);

	void STDMETHODCALLTYPE PSSetShaderResources(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
		/* [annotation] */
		_In_reads_opt_(NumViews)  ID3D11ShaderResourceView *const *ppShaderResourceViews);

	void STDMETHODCALLTYPE PSSetShader(
		/* [annotation] */
		_In_opt_  ID3D11PixelShader *pPixelShader,
		/* [annotation] */
		_In_reads_opt_(NumClassInstances)  ID3D11ClassInstance *const *ppClassInstances,
		UINT NumClassInstances);

	void STDMETHODCALLTYPE PSSetSamplers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
		/* [annotation] */
		_In_reads_opt_(NumSamplers)  ID3D11SamplerState *const *ppSamplers);

	void STDMETHODCALLTYPE VSSetShader(
		/* [annotation] */
		_In_opt_  ID3D11VertexShader *pVertexShader,
		/* [annotation] */
		_In_reads_opt_(NumClassInstances)  ID3D11ClassInstance *const *ppClassInstances,
		UINT NumClassInstances);

	void STDMETHODCALLTYPE DrawIndexed(
		/* [annotation] */
		_In_  UINT IndexCount,
		/* [annotation] */
		_In_  UINT StartIndexLocation,
		/* [annotation] */
		_In_  INT BaseVertexLocation);

	void STDMETHODCALLTYPE Draw(
		/* [annotation] */
		_In_  UINT VertexCount,
		/* [annotation] */
		_In_  UINT StartVertexLocation);

	HRESULT STDMETHODCALLTYPE Map(
		/* [annotation] */
		_In_  ID3D11Resource *pResource,
		/* [annotation] */
		_In_  UINT Subresource,
		/* [annotation] */
		_In_  D3D11_MAP MapType,
		/* [annotation] */
		_In_  UINT MapFlags,
		/* [annotation] */
		_Out_  D3D11_MAPPED_SUBRESOURCE *pMappedResource);

	void STDMETHODCALLTYPE Unmap(
		/* [annotation] */
		_In_  ID3D11Resource *pResource,
		/* [annotation] */
		_In_  UINT Subresource);

	void STDMETHODCALLTYPE PSSetConstantBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers);

	void STDMETHODCALLTYPE IASetInputLayout(
		/* [annotation] */
		_In_opt_  ID3D11InputLayout *pInputLayout);

	void STDMETHODCALLTYPE IASetVertexBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppVertexBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pStrides,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pOffsets);

	void STDMETHODCALLTYPE IASetIndexBuffer(
		/* [annotation] */
		_In_opt_  ID3D11Buffer *pIndexBuffer,
		/* [annotation] */
		_In_  DXGI_FORMAT Format,
		/* [annotation] */
		_In_  UINT Offset);

	void STDMETHODCALLTYPE DrawIndexedInstanced(
		/* [annotation] */
		_In_  UINT IndexCountPerInstance,
		/* [annotation] */
		_In_  UINT InstanceCount,
		/* [annotation] */
		_In_  UINT StartIndexLocation,
		/* [annotation] */
		_In_  INT BaseVertexLocation,
		/* [annotation] */
		_In_  UINT StartInstanceLocation);

	void STDMETHODCALLTYPE DrawInstanced(
		/* [annotation] */
		_In_  UINT VertexCountPerInstance,
		/* [annotation] */
		_In_  UINT InstanceCount,
		/* [annotation] */
		_In_  UINT StartVertexLocation,
		/* [annotation] */
		_In_  UINT StartInstanceLocation);

	void STDMETHODCALLTYPE GSSetConstantBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers);

	void STDMETHODCALLTYPE GSSetShader(
		/* [annotation] */
		_In_opt_  ID3D11GeometryShader *pShader,
		/* [annotation] */
		_In_reads_opt_(NumClassInstances)  ID3D11ClassInstance *const *ppClassInstances,
		UINT NumClassInstances);

	void STDMETHODCALLTYPE IASetPrimitiveTopology(
		/* [annotation] */
		_In_  D3D11_PRIMITIVE_TOPOLOGY Topology);

	void STDMETHODCALLTYPE VSSetShaderResources(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
		/* [annotation] */
		_In_reads_opt_(NumViews)  ID3D11ShaderResourceView *const *ppShaderResourceViews);

	void STDMETHODCALLTYPE VSSetSamplers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
		/* [annotation] */
		_In_reads_opt_(NumSamplers)  ID3D11SamplerState *const *ppSamplers);

	void STDMETHODCALLTYPE Begin(
		/* [annotation] */
		_In_  ID3D11Asynchronous *pAsync);

	void STDMETHODCALLTYPE End(
		/* [annotation] */
		_In_  ID3D11Asynchronous *pAsync);

	HRESULT STDMETHODCALLTYPE GetData(
		/* [annotation] */
		_In_  ID3D11Asynchronous *pAsync,
		/* [annotation] */
		_Out_writes_bytes_opt_(DataSize)  void *pData,
		/* [annotation] */
		_In_  UINT DataSize,
		/* [annotation] */
		_In_  UINT GetDataFlags);

	void STDMETHODCALLTYPE SetPredication(
		/* [annotation] */
		_In_opt_  ID3D11Predicate *pPredicate,
		/* [annotation] */
		_In_  BOOL PredicateValue);

	void STDMETHODCALLTYPE GSSetShaderResources(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
		/* [annotation] */
		_In_reads_opt_(NumViews)  ID3D11ShaderResourceView *const *ppShaderResourceViews);

	void STDMETHODCALLTYPE GSSetSamplers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
		/* [annotation] */
		_In_reads_opt_(NumSamplers)  ID3D11SamplerState *const *ppSamplers);

	void STDMETHODCALLTYPE OMSetRenderTargets(
		/* [annotation] */
		_In_range_(0, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)  UINT NumViews,
		/* [annotation] */
		_In_reads_opt_(NumViews)  ID3D11RenderTargetView *const *ppRenderTargetViews,
		/* [annotation] */
		_In_opt_  ID3D11DepthStencilView *pDepthStencilView);

	void STDMETHODCALLTYPE OMSetRenderTargetsAndUnorderedAccessViews(
		/* [annotation] */
		_In_  UINT NumRTVs,
		/* [annotation] */
		_In_reads_opt_(NumRTVs)  ID3D11RenderTargetView *const *ppRenderTargetViews,
		/* [annotation] */
		_In_opt_  ID3D11DepthStencilView *pDepthStencilView,
		/* [annotation] */
		_In_range_(0, D3D11_1_UAV_SLOT_COUNT - 1)  UINT UAVStartSlot,
		/* [annotation] */
		_In_  UINT NumUAVs,
		/* [annotation] */
		_In_reads_opt_(NumUAVs)  ID3D11UnorderedAccessView *const *ppUnorderedAccessViews,
		/* [annotation] */
		_In_reads_opt_(NumUAVs)  const UINT *pUAVInitialCounts);

	void STDMETHODCALLTYPE OMSetBlendState(
		/* [annotation] */
		_In_opt_  ID3D11BlendState *pBlendState,
		/* [annotation] */
		_In_opt_  const FLOAT BlendFactor[4],
		/* [annotation] */
		_In_  UINT SampleMask);

	void STDMETHODCALLTYPE OMSetDepthStencilState(
		/* [annotation] */
		_In_opt_  ID3D11DepthStencilState *pDepthStencilState,
		/* [annotation] */
		_In_  UINT StencilRef);

	void STDMETHODCALLTYPE SOSetTargets(
		/* [annotation] */
		_In_range_(0, D3D11_SO_BUFFER_SLOT_COUNT)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppSOTargets,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pOffsets);

	void STDMETHODCALLTYPE DrawAuto(void);

	void STDMETHODCALLTYPE DrawIndexedInstancedIndirect(
		/* [annotation] */
		_In_  ID3D11Buffer *pBufferForArgs,
		/* [annotation] */
		_In_  UINT AlignedByteOffsetForArgs);

	void STDMETHODCALLTYPE DrawInstancedIndirect(
		/* [annotation] */
		_In_  ID3D11Buffer *pBufferForArgs,
		/* [annotation] */
		_In_  UINT AlignedByteOffsetForArgs);

	void STDMETHODCALLTYPE Dispatch(
		/* [annotation] */
		_In_  UINT ThreadGroupCountX,
		/* [annotation] */
		_In_  UINT ThreadGroupCountY,
		/* [annotation] */
		_In_  UINT ThreadGroupCountZ);

	void STDMETHODCALLTYPE DispatchIndirect(
		/* [annotation] */
		_In_  ID3D11Buffer *pBufferForArgs,
		/* [annotation] */
		_In_  UINT AlignedByteOffsetForArgs);

	void STDMETHODCALLTYPE RSSetState(
		/* [annotation] */
		_In_opt_  ID3D11RasterizerState *pRasterizerState);

	void STDMETHODCALLTYPE RSSetViewports(
		/* [annotation] */
		_In_range_(0, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)  UINT NumViewports,
		/* [annotation] */
		_In_reads_opt_(NumViewports)  const D3D11_VIEWPORT *pViewports);

	void STDMETHODCALLTYPE RSSetScissorRects(
		/* [annotation] */
		_In_range_(0, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)  UINT NumRects,
		/* [annotation] */
		_In_reads_opt_(NumRects)  const D3D11_RECT *pRects);

	void STDMETHODCALLTYPE CopySubresourceRegion(
		/* [annotation] */
		_In_  ID3D11Resource *pDstResource,
		/* [annotation] */
		_In_  UINT DstSubresource,
		/* [annotation] */
		_In_  UINT DstX,
		/* [annotation] */
		_In_  UINT DstY,
		/* [annotation] */
		_In_  UINT DstZ,
		/* [annotation] */
		_In_  ID3D11Resource *pSrcResource,
		/* [annotation] */
		_In_  UINT SrcSubresource,
		/* [annotation] */
		_In_opt_  const D3D11_BOX *pSrcBox);

	void STDMETHODCALLTYPE CopyResource(
		/* [annotation] */
		_In_  ID3D11Resource *pDstResource,
		/* [annotation] */
		_In_  ID3D11Resource *pSrcResource);

	void STDMETHODCALLTYPE UpdateSubresource(
		/* [annotation] */
		_In_  ID3D11Resource *pDstResource,
		/* [annotation] */
		_In_  UINT DstSubresource,
		/* [annotation] */
		_In_opt_  const D3D11_BOX *pDstBox,
		/* [annotation] */
		_In_  const void *pSrcData,
		/* [annotation] */
		_In_  UINT SrcRowPitch,
		/* [annotation] */
		_In_  UINT SrcDepthPitch);

	void STDMETHODCALLTYPE CopyStructureCount(
		/* [annotation] */
		_In_  ID3D11Buffer *pDstBuffer,
		/* [annotation] */
		_In_  UINT DstAlignedByteOffset,
		/* [annotation] */
		_In_  ID3D11UnorderedAccessView *pSrcView);

	void STDMETHODCALLTYPE ClearRenderTargetView(
		/* [annotation] */
		_In_  ID3D11RenderTargetView *pRenderTargetView,
		/* [annotation] */
		_In_  const FLOAT ColorRGBA[4]);

	void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(
		/* [annotation] */
		_In_  ID3D11UnorderedAccessView *pUnorderedAccessView,
		/* [annotation] */
		_In_  const UINT Values[4]);

	void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(
		/* [annotation] */
		_In_  ID3D11UnorderedAccessView *pUnorderedAccessView,
		/* [annotation] */
		_In_  const FLOAT Values[4]);

	void STDMETHODCALLTYPE ClearDepthStencilView(
		/* [annotation] */
		_In_  ID3D11DepthStencilView *pDepthStencilView,
		/* [annotation] */
		_In_  UINT ClearFlags,
		/* [annotation] */
		_In_  FLOAT Depth,
		/* [annotation] */
		_In_  UINT8 Stencil);

	void STDMETHODCALLTYPE GenerateMips(
		/* [annotation] */
		_In_  ID3D11ShaderResourceView *pShaderResourceView);

	void STDMETHODCALLTYPE SetResourceMinLOD(
		/* [annotation] */
		_In_  ID3D11Resource *pResource,
		FLOAT MinLOD);

	FLOAT STDMETHODCALLTYPE GetResourceMinLOD(
		/* [annotation] */
		_In_  ID3D11Resource *pResource);

	void STDMETHODCALLTYPE ResolveSubresource(
		/* [annotation] */
		_In_  ID3D11Resource *pDstResource,
		/* [annotation] */
		_In_  UINT DstSubresource,
		/* [annotation] */
		_In_  ID3D11Resource *pSrcResource,
		/* [annotation] */
		_In_  UINT SrcSubresource,
		/* [annotation] */
		_In_  DXGI_FORMAT Format);

	void STDMETHODCALLTYPE ExecuteCommandList(
		/* [annotation] */
		_In_  ID3D11CommandList *pCommandList,
		BOOL RestoreContextState);

	void STDMETHODCALLTYPE HSSetShaderResources(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
		/* [annotation] */
		_In_reads_opt_(NumViews)  ID3D11ShaderResourceView *const *ppShaderResourceViews);

	void STDMETHODCALLTYPE HSSetShader(
		/* [annotation] */
		_In_opt_  ID3D11HullShader *pHullShader,
		/* [annotation] */
		_In_reads_opt_(NumClassInstances)  ID3D11ClassInstance *const *ppClassInstances,
		UINT NumClassInstances);

	void STDMETHODCALLTYPE HSSetSamplers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
		/* [annotation] */
		_In_reads_opt_(NumSamplers)  ID3D11SamplerState *const *ppSamplers);

	void STDMETHODCALLTYPE HSSetConstantBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers);

	void STDMETHODCALLTYPE DSSetShaderResources(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
		/* [annotation] */
		_In_reads_opt_(NumViews)  ID3D11ShaderResourceView *const *ppShaderResourceViews);

	void STDMETHODCALLTYPE DSSetShader(
		/* [annotation] */
		_In_opt_  ID3D11DomainShader *pDomainShader,
		/* [annotation] */
		_In_reads_opt_(NumClassInstances)  ID3D11ClassInstance *const *ppClassInstances,
		UINT NumClassInstances);

	void STDMETHODCALLTYPE DSSetSamplers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
		/* [annotation] */
		_In_reads_opt_(NumSamplers)  ID3D11SamplerState *const *ppSamplers);

	void STDMETHODCALLTYPE DSSetConstantBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers);

	void STDMETHODCALLTYPE CSSetShaderResources(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
		/* [annotation] */
		_In_reads_opt_(NumViews)  ID3D11ShaderResourceView *const *ppShaderResourceViews);

	void STDMETHODCALLTYPE CSSetUnorderedAccessViews(
		/* [annotation] */
		_In_range_(0, D3D11_1_UAV_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_1_UAV_SLOT_COUNT - StartSlot)  UINT NumUAVs,
		/* [annotation] */
		_In_reads_opt_(NumUAVs)  ID3D11UnorderedAccessView *const *ppUnorderedAccessViews,
		/* [annotation] */
		_In_reads_opt_(NumUAVs)  const UINT *pUAVInitialCounts);

	void STDMETHODCALLTYPE CSSetShader(
		/* [annotation] */
		_In_opt_  ID3D11ComputeShader *pComputeShader,
		/* [annotation] */
		_In_reads_opt_(NumClassInstances)  ID3D11ClassInstance *const *ppClassInstances,
		UINT NumClassInstances);

	void STDMETHODCALLTYPE CSSetSamplers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
		/* [annotation] */
		_In_reads_opt_(NumSamplers)  ID3D11SamplerState *const *ppSamplers);

	void STDMETHODCALLTYPE CSSetConstantBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers);

	void STDMETHODCALLTYPE VSGetConstantBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers);

	void STDMETHODCALLTYPE PSGetShaderResources(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
		/* [annotation] */
		_Out_writes_opt_(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews);

	void STDMETHODCALLTYPE PSGetShader(
		/* [annotation] */
		_Out_  ID3D11PixelShader **ppPixelShader,
		/* [annotation] */
		_Out_writes_opt_(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
		/* [annotation] */
		_Inout_opt_  UINT *pNumClassInstances);

	void STDMETHODCALLTYPE PSGetSamplers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
		/* [annotation] */
		_Out_writes_opt_(NumSamplers)  ID3D11SamplerState **ppSamplers);

	void STDMETHODCALLTYPE VSGetShader(
		/* [annotation] */
		_Out_  ID3D11VertexShader **ppVertexShader,
		/* [annotation] */
		_Out_writes_opt_(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
		/* [annotation] */
		_Inout_opt_  UINT *pNumClassInstances);

	void STDMETHODCALLTYPE PSGetConstantBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers);

	void STDMETHODCALLTYPE IAGetInputLayout(
		/* [annotation] */
		_Out_  ID3D11InputLayout **ppInputLayout);

	void STDMETHODCALLTYPE IAGetVertexBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppVertexBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pStrides,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pOffsets);

	void STDMETHODCALLTYPE IAGetIndexBuffer(
		/* [annotation] */
		_Out_opt_  ID3D11Buffer **pIndexBuffer,
		/* [annotation] */
		_Out_opt_  DXGI_FORMAT *Format,
		/* [annotation] */
		_Out_opt_  UINT *Offset);

	void STDMETHODCALLTYPE GSGetConstantBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers);

	void STDMETHODCALLTYPE GSGetShader(
		/* [annotation] */
		_Out_  ID3D11GeometryShader **ppGeometryShader,
		/* [annotation] */
		_Out_writes_opt_(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
		/* [annotation] */
		_Inout_opt_  UINT *pNumClassInstances);

	void STDMETHODCALLTYPE IAGetPrimitiveTopology(
		/* [annotation] */
		_Out_  D3D11_PRIMITIVE_TOPOLOGY *pTopology);

	void STDMETHODCALLTYPE VSGetShaderResources(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
		/* [annotation] */
		_Out_writes_opt_(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews);

	void STDMETHODCALLTYPE VSGetSamplers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
		/* [annotation] */
		_Out_writes_opt_(NumSamplers)  ID3D11SamplerState **ppSamplers);

	void STDMETHODCALLTYPE GetPredication(
		/* [annotation] */
		_Out_opt_  ID3D11Predicate **ppPredicate,
		/* [annotation] */
		_Out_opt_  BOOL *pPredicateValue);

	void STDMETHODCALLTYPE GSGetShaderResources(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
		/* [annotation] */
		_Out_writes_opt_(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews);

	void STDMETHODCALLTYPE GSGetSamplers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
		/* [annotation] */
		_Out_writes_opt_(NumSamplers)  ID3D11SamplerState **ppSamplers);

	void STDMETHODCALLTYPE OMGetRenderTargets(
		/* [annotation] */
		_In_range_(0, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)  UINT NumViews,
		/* [annotation] */
		_Out_writes_opt_(NumViews)  ID3D11RenderTargetView **ppRenderTargetViews,
		/* [annotation] */
		_Out_opt_  ID3D11DepthStencilView **ppDepthStencilView);

	void STDMETHODCALLTYPE OMGetRenderTargetsAndUnorderedAccessViews(
		/* [annotation] */
		_In_range_(0, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)  UINT NumRTVs,
		/* [annotation] */
		_Out_writes_opt_(NumRTVs)  ID3D11RenderTargetView **ppRenderTargetViews,
		/* [annotation] */
		_Out_opt_  ID3D11DepthStencilView **ppDepthStencilView,
		/* [annotation] */
		_In_range_(0, D3D11_PS_CS_UAV_REGISTER_COUNT - 1)  UINT UAVStartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_PS_CS_UAV_REGISTER_COUNT - UAVStartSlot)  UINT NumUAVs,
		/* [annotation] */
		_Out_writes_opt_(NumUAVs)  ID3D11UnorderedAccessView **ppUnorderedAccessViews);

	void STDMETHODCALLTYPE OMGetBlendState(
		/* [annotation] */
		_Out_opt_  ID3D11BlendState **ppBlendState,
		/* [annotation] */
		_Out_opt_  FLOAT BlendFactor[4],
		/* [annotation] */
		_Out_opt_  UINT *pSampleMask);

	void STDMETHODCALLTYPE OMGetDepthStencilState(
		/* [annotation] */
		_Out_opt_  ID3D11DepthStencilState **ppDepthStencilState,
		/* [annotation] */
		_Out_opt_  UINT *pStencilRef);

	void STDMETHODCALLTYPE SOGetTargets(
		/* [annotation] */
		_In_range_(0, D3D11_SO_BUFFER_SLOT_COUNT)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppSOTargets);

	void STDMETHODCALLTYPE RSGetState(
		/* [annotation] */
		_Out_  ID3D11RasterizerState **ppRasterizerState);

	void STDMETHODCALLTYPE RSGetViewports(
		/* [annotation] */
		_Inout_ /*_range(0, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE )*/   UINT *pNumViewports,
		/* [annotation] */
		_Out_writes_opt_(*pNumViewports)  D3D11_VIEWPORT *pViewports);

	void STDMETHODCALLTYPE RSGetScissorRects(
		/* [annotation] */
		_Inout_ /*_range(0, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE )*/   UINT *pNumRects,
		/* [annotation] */
		_Out_writes_opt_(*pNumRects)  D3D11_RECT *pRects);

	void STDMETHODCALLTYPE HSGetShaderResources(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
		/* [annotation] */
		_Out_writes_opt_(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews);

	void STDMETHODCALLTYPE HSGetShader(
		/* [annotation] */
		_Out_  ID3D11HullShader **ppHullShader,
		/* [annotation] */
		_Out_writes_opt_(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
		/* [annotation] */
		_Inout_opt_  UINT *pNumClassInstances);

	void STDMETHODCALLTYPE HSGetSamplers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
		/* [annotation] */
		_Out_writes_opt_(NumSamplers)  ID3D11SamplerState **ppSamplers);

	void STDMETHODCALLTYPE HSGetConstantBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers);

	void STDMETHODCALLTYPE DSGetShaderResources(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
		/* [annotation] */
		_Out_writes_opt_(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews);

	void STDMETHODCALLTYPE DSGetShader(
		/* [annotation] */
		_Out_  ID3D11DomainShader **ppDomainShader,
		/* [annotation] */
		_Out_writes_opt_(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
		/* [annotation] */
		_Inout_opt_  UINT *pNumClassInstances);

	void STDMETHODCALLTYPE DSGetSamplers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
		/* [annotation] */
		_Out_writes_opt_(NumSamplers)  ID3D11SamplerState **ppSamplers);

	void STDMETHODCALLTYPE DSGetConstantBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers);

	void STDMETHODCALLTYPE CSGetShaderResources(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
		/* [annotation] */
		_Out_writes_opt_(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews);

	void STDMETHODCALLTYPE CSGetUnorderedAccessViews(
		/* [annotation] */
		_In_range_(0, D3D11_PS_CS_UAV_REGISTER_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_PS_CS_UAV_REGISTER_COUNT - StartSlot)  UINT NumUAVs,
		/* [annotation] */
		_Out_writes_opt_(NumUAVs)  ID3D11UnorderedAccessView **ppUnorderedAccessViews);

	void STDMETHODCALLTYPE CSGetShader(
		/* [annotation] */
		_Out_  ID3D11ComputeShader **ppComputeShader,
		/* [annotation] */
		_Out_writes_opt_(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
		/* [annotation] */
		_Inout_opt_  UINT *pNumClassInstances);

	void STDMETHODCALLTYPE CSGetSamplers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
		/* [annotation] */
		_Out_writes_opt_(NumSamplers)  ID3D11SamplerState **ppSamplers);

	void STDMETHODCALLTYPE CSGetConstantBuffers(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers);

	void STDMETHODCALLTYPE ClearState(void);

	void STDMETHODCALLTYPE Flush(void);

	D3D11_DEVICE_CONTEXT_TYPE STDMETHODCALLTYPE GetType(void);

	UINT STDMETHODCALLTYPE GetContextFlags(void);

	HRESULT STDMETHODCALLTYPE FinishCommandList(
		BOOL RestoreDeferredContextState,
		/* [annotation] */
		_Out_opt_  ID3D11CommandList **ppCommandList);


	/** ID3D11DeviceContext1 **/

	void STDMETHODCALLTYPE CopySubresourceRegion1(
		/* [annotation] */
		_In_  ID3D11Resource *pDstResource,
		/* [annotation] */
		_In_  UINT DstSubresource,
		/* [annotation] */
		_In_  UINT DstX,
		/* [annotation] */
		_In_  UINT DstY,
		/* [annotation] */
		_In_  UINT DstZ,
		/* [annotation] */
		_In_  ID3D11Resource *pSrcResource,
		/* [annotation] */
		_In_  UINT SrcSubresource,
		/* [annotation] */
		_In_opt_  const D3D11_BOX *pSrcBox,
		/* [annotation] */
		_In_  UINT CopyFlags);

	void STDMETHODCALLTYPE UpdateSubresource1(
		/* [annotation] */
		_In_  ID3D11Resource *pDstResource,
		/* [annotation] */
		_In_  UINT DstSubresource,
		/* [annotation] */
		_In_opt_  const D3D11_BOX *pDstBox,
		/* [annotation] */
		_In_  const void *pSrcData,
		/* [annotation] */
		_In_  UINT SrcRowPitch,
		/* [annotation] */
		_In_  UINT SrcDepthPitch,
		/* [annotation] */
		_In_  UINT CopyFlags);

	void STDMETHODCALLTYPE DiscardResource(
		/* [annotation] */
		_In_  ID3D11Resource *pResource);

	void STDMETHODCALLTYPE DiscardView(
		/* [annotation] */
		_In_  ID3D11View *pResourceView);

	void STDMETHODCALLTYPE VSSetConstantBuffers1(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pNumConstants);

	void STDMETHODCALLTYPE HSSetConstantBuffers1(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pNumConstants);

	void STDMETHODCALLTYPE DSSetConstantBuffers1(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pNumConstants);

	void STDMETHODCALLTYPE GSSetConstantBuffers1(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pNumConstants);

	void STDMETHODCALLTYPE PSSetConstantBuffers1(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pNumConstants);

	void STDMETHODCALLTYPE CSSetConstantBuffers1(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
		/* [annotation] */
		_In_reads_opt_(NumBuffers)  const UINT *pNumConstants);

	void STDMETHODCALLTYPE VSGetConstantBuffers1(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pNumConstants);

	void STDMETHODCALLTYPE HSGetConstantBuffers1(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pNumConstants);

	void STDMETHODCALLTYPE DSGetConstantBuffers1(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pNumConstants);

	void STDMETHODCALLTYPE GSGetConstantBuffers1(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pNumConstants);

	void STDMETHODCALLTYPE PSGetConstantBuffers1(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pNumConstants);

	void STDMETHODCALLTYPE CSGetConstantBuffers1(
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
		/* [annotation] */
		_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
		/* [annotation] */
		_Out_writes_opt_(NumBuffers)  UINT *pNumConstants);

	void STDMETHODCALLTYPE SwapDeviceContextState(
		/* [annotation] */
		_In_  ID3DDeviceContextState *pState,
		/* [annotation] */
		_Out_opt_  ID3DDeviceContextState **ppPreviousState);

	void STDMETHODCALLTYPE ClearView(
		/* [annotation] */
		_In_  ID3D11View *pView,
		/* [annotation] */
		_In_  const FLOAT Color[4],
		/* [annotation] */
		_In_reads_opt_(NumRects)  const D3D11_RECT *pRect,
		UINT NumRects);

	void STDMETHODCALLTYPE DiscardView1(
		/* [annotation] */
		_In_  ID3D11View *pResourceView,
		/* [annotation] */
		_In_reads_opt_(NumRects)  const D3D11_RECT *pRects,
		UINT NumRects);
};
