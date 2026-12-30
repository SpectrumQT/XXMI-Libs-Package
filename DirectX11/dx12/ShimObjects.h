#pragma once

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "Bridge.h"
#include "../vk/VkScope.h"
#include "PipelineRegistry.h"

// The D3D11 objects the engine holds on D3D12. They have to be real COM
// objects with the D3D11 vtables, as the engine calls GetDesc, GetType,
// GetResource and so on on them, but what backs them is D3D12.
//
// The engine passes them around as their D3D11 base interfaces, so finding
// our data behind an ID3D11Resource or ID3D11View must not depend on which
// derived class it is. Every class of a family therefore has the same layout
// up to and including that data: ShimChild<I>, which is the same for any I
// as all these interfaces are single inheritance chains, then the family's
// struct. See ShimResourceOf and friends.

class ShimPrivateData {
	struct Entry {
		GUID guid;
		IUnknown *unknown;
		std::vector<BYTE> data;
	};
	std::vector<Entry> mEntries;

	void Remove(REFGUID guid);
public:
	~ShimPrivateData();

	HRESULT Get(REFGUID guid, UINT *pDataSize, void *pData);
	HRESULT Set(REFGUID guid, UINT DataSize, const void *pData);
	HRESULT SetInterface(REFGUID guid, const IUnknown *pData);
};

void Dx12ShimGetDevice(ID3D11Device **ppDevice);
HRESULT ShimQueryInterface(IUnknown *object, const IID *const *iids, size_t count, REFIID riid, void **ppvObject);

#define SHIM_QUERY_INTERFACE(...) \
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppvObject) override \
	{ \
		static const IID *const iids[] = { &__uuidof(IUnknown), &__uuidof(ID3D11DeviceChild), __VA_ARGS__ }; \
		return ShimQueryInterface(this, iids, ARRAYSIZE(iids), riid, ppvObject); \
	}

template <class Interface>
class ShimChild : public Interface
{
public:
	volatile LONG mRef;
	// The engine attaches an object to a resource to learn of its
	// destruction, so interfaces set here are released with us
	ShimPrivateData mPrivate;

	ShimChild() : mRef(1) {}
	virtual ~ShimChild() {}

	ULONG STDMETHODCALLTYPE AddRef() override
	{
		return InterlockedIncrement(&mRef);
	}
	ULONG STDMETHODCALLTYPE Release() override
	{
		ULONG ref = InterlockedDecrement(&mRef);

		if (!ref && !dx12_unloading)
			delete this;
		return ref;
	}
	void STDMETHODCALLTYPE GetDevice(ID3D11Device **ppDevice) override
	{
		Dx12ShimGetDevice(ppDevice);
	}
	HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData) override
	{
		return mPrivate.Get(guid, pDataSize, pData);
	}
	HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT DataSize, const void *pData) override
	{
		return mPrivate.Set(guid, DataSize, pData);
	}
	HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown *pData) override
	{
		return mPrivate.SetInterface(guid, pData);
	}
};

// -----------------------------------------------------------------------------
// Resources

struct ShimView;

struct ShimResource {
	ID3D11Resource *owner;
	struct VkShimResourceState *vk = nullptr;
	bool read_only_file = false;
	D3D11_RESOURCE_DIMENSION dimension;

	// NULL for a buffer that only exists in shadow, and for a resource
	// of the game that is gone (see foreign)
	ID3D12Resource *resource;
	D3D12_RESOURCE_DESC desc;
	// What resource takes of the memory of the GPU, counted in dx12_memory
	UINT64 allocated;
	D3D12_RESOURCE_STATES state;
	std::vector<D3D12_RESOURCE_STATES> subresource_states;
	UINT plane_count = 0;
	// Every submission leaves the resources it used in the common state,
	// see Bridge.h. touched_epoch tells which those are.
	UINT touched_epoch;
	// state was reached in this submission by D3D12's implicit promotion
	// out of the common state alone, without a barrier of ours
	bool promoted = false;
	// For Dx12ShimEvictIdle: the time of the present before the last use,
	// the fence of the submission that use is in, whether it is evicted,
	// and where it is among the resources that may be
	ULONGLONG used_time;
	ULONGLONG previous_use = 0;
	ULONGLONG restored_time = 0;
	UINT64 used_fence;
	bool evicted;
	size_t residency_index;

	// Belongs to the game, like a back buffer. Not referenced: whoever
	// made the wrapper clears resource when the game lets go of it.
	bool foreign;
	ID3D12CommandQueue *present_queue = nullptr;
	// Where a constant buffer of the game is, if that is memory a list of
	// ours can read whatever the game is doing with it. Dx12ShimBufferAddress
	// returns it.
	UINT64 foreign_va;
	// Where a vertex or index buffer of the game a draw had bound is. A copy
	// from it made on our list, which is executed before the game's lists,
	// finds what the game left there the frame before, see copy_buffer.
	UINT64 game_va;

	// Buffers whose contents come from the CPU and are only used where
	// D3D12 takes an address (vertex, index and constant buffers) have no
	// resource of their own. The contents live in shadow and are copied to
	// upload memory when a draw needs them, which keeps a constant buffer
	// rewritten between draws correct whatever order command lists are
	// executed in.
	bool cpu_only;
	// The D3D11 ByteWidth of a buffer of ours. 0 when not known: textures,
	// buffers of the game.
	UINT byte_width;
	// Contents as last written through Map or UpdateSubresource. Always
	// there for cpu_only buffers, otherwise only for what the engine may
	// map: subresource 0 with tightly packed rows.
	std::vector<BYTE> shadow;
	// Where the shadow of a cpu_only buffer was last uploaded, see
	// Dx12ShimBufferAddress
	UINT64 upload_va;
	UINT64 upload_version;
	UINT upload_epoch;
	UINT64 upload_offset, upload_size;
	// Counts the writes: of the shadow of a cpu_only buffer, and the times
	// a list of ours was to write a resource (Dx12ShimTransition)
	UINT64 version;
	// The version at which the shadow of a buffer with a resource was all
	// of its contents. At another, something wrote the resource that the
	// shadow knows nothing of.
	UINT64 shadow_version;
	// vk/VkDrawPath has a Vulkan buffer with the contents, and is told
	// when this goes
	bool mirrored;
	// The shadow of a constant buffer of a Vulkan game is yet to be read
	// from where the game has the contents, see ShimReadShadow
	bool shadow_pending;
	// And the resource is yet to be given what the shadow then holds, see
	// ShimUploadShadow
	bool upload_pending;
	// The same for use by the game's lists, where the upload has to
	// outlive our submissions. Referenced.
	ID3D12Resource *game_upload;
	UINT64 game_upload_va;
	UINT64 game_upload_version;
	// Whether Unmap has anything to do
	bool mapped_for_write;
	// Textures: the shadow has been written since it was last copied to
	// the resource. Left until something is about to use the resource
	// (ShimFlushWrite): IniParams is written for many draws that read none
	// of it, and each copy uploads all of it.
	bool write_pending;
	// Writes made while the resource was evicted and could not be made
	// resident again, for Dx12ShimTransition to make once it can: offset
	// for a buffer, subresource and row pitch for a texture
	struct DeferredWrite {
		UINT subresource;
		UINT64 offset;
		UINT row_pitch;
		std::vector<BYTE> data;
	};
	std::vector<DeferredWrite> deferred_writes;
	// What the device says of how subresource 0 lies in an upload, asked
	// once (ShimFootprint): it is wanted every time a texture is mapped
	// or written
	bool footprint_known = false;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
	UINT footprint_rows;
	UINT64 footprint_row_size, footprint_total;

	// Staging buffers: what was copied into them from the GPU lands in
	// this readback buffer, and reaches shadow when the engine maps them
	ID3D12Resource *readback;
	UINT64 readback_fence;
	bool readback_pending;
	// A copy into it was in a submission that failed to close: until a
	// copy fills all of it again, what it holds is not what was copied
	bool readback_lost = false;

	// Address of the game's buffer that DrawPath skinned a mod's vertices for.
	UINT64 skin_va;
	// One plus the frame in which a game command list wrote this resource.
	UINT64 game_write_frame = 0;
	// One plane mask per D3D11 subresource, allocated on the first failed write.
	std::unique_ptr<BYTE[]> incomplete_planes;
	UINT incomplete_count = 0;
	void set_texture_incomplete(bool failed);

	// The views made of the resource, for ShimRenameResource to make them
	// again. Not referenced: a view goes before its resource.
	std::vector<ShimView*> views;
	// The D3D12 resources the game's lists were left with by
	// ShimRenameResource, kept for the next renaming once those lists
	// are done with them, oldest first, with when each was left
	// (GetTickCount64). Referenced. spare_index is where the resource is
	// among those that have spares, see ShimTrimSpares.
	struct Spare {
		ID3D12Resource *resource;
		ULONGLONG stashed;
	};
	std::vector<Spare> spares;
	size_t spare_index;
};

// Not to be used for now, though it may be later: evicted and not made
// resident again, or resident without all the writes it was given meanwhile.
// What finds Dx12ShimTransition failing for it is to be tried again.
static inline bool ShimNotReady(const ShimResource *resource)
{
	return resource->evicted || resource->write_pending || !resource->deferred_writes.empty();
}

void ShimDestroyResource(ShimResource *resource);

template <class Interface>
class ShimResourceObject : public ShimChild<Interface>
{
public:
	ShimResource r;

	ShimResourceObject() : r() { r.owner = this; }
	~ShimResourceObject()
	{
		ShimDestroyResource(&r);
	}

	void STDMETHODCALLTYPE GetType(D3D11_RESOURCE_DIMENSION *pResourceDimension) override
	{
		*pResourceDimension = r.dimension;
	}
	void STDMETHODCALLTYPE SetEvictionPriority(UINT EvictionPriority) override {}
	UINT STDMETHODCALLTYPE GetEvictionPriority() override
	{
		return 0;
	}
};

static inline ShimResource* ShimResourceOf(ID3D11Resource *resource)
{
	return resource ? &static_cast<ShimResourceObject<ID3D11Resource>*>(resource)->r : NULL;
}

// Before that much of the shadow of a buffer is read
inline void ShimReadShadow(ShimResource *resource, UINT64 offset = 0, UINT64 size = UINT64_MAX)
{
	if (resource->shadow_pending)
		VkScopeFillShadow(resource, offset, size);
}

class ShimBuffer final : public ShimResourceObject<ID3D11Buffer>
{
public:
	D3D11_BUFFER_DESC mDesc;
	struct {
		UINT64 serial, offset;
	} game_identity = {};
	UINT64 id = 0;
	struct {
		UINT64 source, source_version, version, fence;
	} copied = {};

	bool HasCopyOf(const ShimBuffer *source, size_t writes = 0) const
	{
		return copied.source && copied.source == source->id && copied.source_version == source->r.version
			&& copied.version + writes == r.version && !ShimNotReady(&source->r) && !ShimNotReady(&r)
			&& !Dx12ShimSubmissionDiscarded(copied.fence);
	}

	SHIM_QUERY_INTERFACE(&__uuidof(ID3D11Resource), &__uuidof(ID3D11Buffer))
	void STDMETHODCALLTYPE GetDesc(D3D11_BUFFER_DESC *pDesc) override
	{
		*pDesc = mDesc;
	}
};

class ShimTexture1D final : public ShimResourceObject<ID3D11Texture1D>
{
public:
	D3D11_TEXTURE1D_DESC mDesc;

	SHIM_QUERY_INTERFACE(&__uuidof(ID3D11Resource), &__uuidof(ID3D11Texture1D))
	void STDMETHODCALLTYPE GetDesc(D3D11_TEXTURE1D_DESC *pDesc) override
	{
		*pDesc = mDesc;
	}
};

class ShimTexture2D final : public ShimResourceObject<ID3D11Texture2D>
{
public:
	D3D11_TEXTURE2D_DESC mDesc;
	UINT64 ray_id = 0;
	UINT64 ray_version = 0;
	std::weak_ptr<struct Dx12RayTexture> ray_texture;
	ID3D12Resource *dhash_source = nullptr;
	UINT64 dhash_serial = 0;
	bool dhash_placed = false;
	std::shared_ptr<struct Dx12TextureDHashCache> dhash_cache;

	SHIM_QUERY_INTERFACE(&__uuidof(ID3D11Resource), &__uuidof(ID3D11Texture2D))
	void STDMETHODCALLTYPE GetDesc(D3D11_TEXTURE2D_DESC *pDesc) override
	{
		*pDesc = mDesc;
	}
};

class ShimTexture3D final : public ShimResourceObject<ID3D11Texture3D>
{
public:
	D3D11_TEXTURE3D_DESC mDesc;

	SHIM_QUERY_INTERFACE(&__uuidof(ID3D11Resource), &__uuidof(ID3D11Texture3D))
	void STDMETHODCALLTYPE GetDesc(D3D11_TEXTURE3D_DESC *pDesc) override
	{
		*pDesc = mDesc;
	}
};

// The D3D11 description of a resource, whichever kind it is
struct ShimResourceDesc {
	D3D11_USAGE usage;
	UINT bind_flags;
	UINT cpu_access;
	UINT misc_flags;
	// Buffers
	UINT byte_width;
	UINT stride;
	// Textures
	DXGI_FORMAT format;
	UINT mips;
	UINT array_size;
	UINT samples;
};
void ShimGetResourceDesc(ID3D11Resource *resource, ShimResourceDesc *desc);

// A texture of the game, for the engine to make views of. state is what the
// commands we record find it in and have to leave it in.
ShimTexture2D* ShimWrapTexture2D(ID3D12Resource *resource, D3D12_RESOURCE_STATES state);

// The address a draw can use for the buffer's current contents at offset,
// uploading them first if the buffer has no resource. Only offset to
// offset + size is uploaded, starting 256-byte aligned for a constant buffer
// view. 0 if there is nothing to use. Vertex and index buffers ask for all of
// it and add their own offsets: theirs need not be 256-byte apart, so ranges
// of one could not share an upload.
UINT64 Dx12ShimBufferAddress(ID3D11Buffer *buffer, D3D12_RESOURCE_STATES state,
		UINT64 offset = 0, UINT64 size = UINT64_MAX);

// -----------------------------------------------------------------------------
// Views

struct ShimView {
	struct VkShimViewState *vk = nullptr;
	D3D12_DESCRIPTOR_HEAP_TYPE heap_type;
	D3D12_CPU_DESCRIPTOR_HANDLE handle;
	D3D12_GPU_DESCRIPTOR_HANDLE compute_uav_table;
	UINT64 compute_uav_heap_generation;
	// Referenced
	ID3D11Resource *resource11;
	ShimResource *resource;
	DXGI_FORMAT format;
	struct Range {
		UINT mip = 0, mips = 1, slice = 0, slices = 1, planes = 1;
	} range;
	UINT read_only_planes = 0;
	// What the descriptor was made with, to make it again on another
	// D3D12 resource (ShimRecreateView)
	enum Kind { SRV, UAV, RTV, DSV } kind;
	union {
		D3D12_SHADER_RESOURCE_VIEW_DESC srv;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav;
		D3D12_RENDER_TARGET_VIEW_DESC rtv;
		D3D12_DEPTH_STENCIL_VIEW_DESC dsv;
	} desc12;
	bool incomplete(UINT planes = UINT_MAX) const;
	void set_incomplete(bool failed, UINT planes = UINT_MAX) const;
	bool raw_words(UINT64 &first, UINT &count) const;
};

void ShimSetViewRange(ShimView *view);
bool ShimViewsOverlap(const ShimView *a, const ShimView *b, UINT planes);
UINT ShimTextureArraySize(const D3D12_RESOURCE_DESC &desc);
UINT ShimPlaneCount(ShimResource *resource);

void ShimDestroyView(ShimView *view);
// Writes the descriptor again, for the D3D12 resource the view's resource
// has now
void ShimRecreateView(ShimView *view);

template <class Interface>
class ShimViewObject : public ShimChild<Interface>
{
public:
	ShimView v;

	ShimViewObject() : v() {}
	~ShimViewObject()
	{
		ShimDestroyView(&v);
	}

	void STDMETHODCALLTYPE GetResource(ID3D11Resource **ppResource) override
	{
		v.resource11->AddRef();
		*ppResource = v.resource11;
	}
};

static inline ShimView* ShimViewOf(ID3D11View *view)
{
	return view ? &static_cast<ShimViewObject<ID3D11View>*>(view)->v : NULL;
}

class ShimShaderResourceView final : public ShimViewObject<ID3D11ShaderResourceView>
{
public:
	D3D11_SHADER_RESOURCE_VIEW_DESC mDesc;
	UINT skin_slot = UINT_MAX;
	UINT dhash_component_mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	UINT dhash_min_mip = 0;
	std::weak_ptr<struct VkDHashView> dhash_view;

	UINT Texture2DMipCount(UINT levels) const
	{
		const auto &range = mDesc.Texture2D;
		return range.MostDetailedMip < levels ? (std::min)(range.MipLevels, levels - range.MostDetailedMip) : 0;
	}

	SHIM_QUERY_INTERFACE(&__uuidof(ID3D11View), &__uuidof(ID3D11ShaderResourceView))
	void STDMETHODCALLTYPE GetDesc(D3D11_SHADER_RESOURCE_VIEW_DESC *pDesc) override
	{
		*pDesc = mDesc;
	}
};

class ShimUnorderedAccessView final : public ShimViewObject<ID3D11UnorderedAccessView>
{
public:
	D3D11_UNORDERED_ACCESS_VIEW_DESC mDesc;

	SHIM_QUERY_INTERFACE(&__uuidof(ID3D11View), &__uuidof(ID3D11UnorderedAccessView))
	void STDMETHODCALLTYPE GetDesc(D3D11_UNORDERED_ACCESS_VIEW_DESC *pDesc) override
	{
		*pDesc = mDesc;
	}
};

class ShimRenderTargetView final : public ShimViewObject<ID3D11RenderTargetView>
{
public:
	D3D11_RENDER_TARGET_VIEW_DESC mDesc;

	SHIM_QUERY_INTERFACE(&__uuidof(ID3D11View), &__uuidof(ID3D11RenderTargetView))
	void STDMETHODCALLTYPE GetDesc(D3D11_RENDER_TARGET_VIEW_DESC *pDesc) override
	{
		*pDesc = mDesc;
	}
};

class ShimDepthStencilView final : public ShimViewObject<ID3D11DepthStencilView>
{
public:
	D3D11_DEPTH_STENCIL_VIEW_DESC mDesc;

	SHIM_QUERY_INTERFACE(&__uuidof(ID3D11View), &__uuidof(ID3D11DepthStencilView))
	void STDMETHODCALLTYPE GetDesc(D3D11_DEPTH_STENCIL_VIEW_DESC *pDesc) override
	{
		*pDesc = mDesc;
	}
};

// -----------------------------------------------------------------------------
// Shaders

const UINT SHIM_CBV_SLOTS = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
const UINT SHIM_SRV_SLOTS = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
const UINT SHIM_SAMPLER_SLOTS = D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT;
const UINT SHIM_UAV_SLOTS = D3D11_1_UAV_SLOT_COUNT;

struct ShimShader {
	struct VkShimShaderState *vk = nullptr;
	Dx12ShaderStage stage;
	// Identifies the shader in pipeline keys. An address would not do,
	// as it can pass on to another shader.
	UINT64 id;
	// Of the bytecode, for the keys of the game's pipelines made again with
	// the shader (DrawPath), which outlive it: an id could be taken again
	UINT64 hash;
	std::vector<BYTE> bytecode;

	bool reflected;
	bool dxil;
	bool unsupported_srv_range;
	bool uses_acceleration_structure;
	// The same shader compiled to DXIL (Dx12DxcCompile), for the pipelines
	// of the game whose own shaders are: a pipeline state does not take
	// DXBC and DXIL together. Shared between instances of the same compilation.
	std::shared_ptr<ShimShader> dxil_form;
	// How many render targets a pixel shader writes
	UINT targets;
	UINT target_mask = 0xff;
	UINT cbv_count;
	// Number of set bits in srv_used, for reserving the packed table.
	UINT srv_count;
	UINT sampler_count;
	UINT uav_count;
	UINT cbv_used;
	UINT64 srv_used[2];
	UINT sampler_used;
	UINT64 uav_used;
	BYTE srv_dimension[SHIM_SRV_SLOTS];
	BYTE uav_dimension[SHIM_UAV_SLOTS];
	UINT16 srv_buffer[SHIM_SRV_SLOTS];
	UINT16 uav_buffer[SHIM_UAV_SLOTS];
};

void ShimDestroyShader(ShimShader *shader);
// What the bytecode of a shader with its stage and bytecode set binds. Needs no
// lock for DXBC.
void ShimReflectShader(ShimShader *shader);

template <class Interface>
class ShimShaderObject : public ShimChild<Interface>
{
public:
	ShimShader s;

	ShimShaderObject() : s() {}
	~ShimShaderObject()
	{
		ShimDestroyShader(&s);
	}

	SHIM_QUERY_INTERFACE(&__uuidof(Interface))
};

static inline ShimShader* ShimShaderOf(ID3D11DeviceChild *shader)
{
	return shader ? &static_cast<ShimShaderObject<ID3D11DeviceChild>*>(shader)->s : NULL;
}

// -----------------------------------------------------------------------------
// State objects

class ShimBlendState final : public ShimChild<ID3D11BlendState>
{
public:
	D3D11_BLEND_DESC mDesc;
	// A shim merge can resolve outer CustomShaders immediately, but the game's
	// remaining fields come from the native pipeline selected for each draw.
	D3D11_BLEND_DESC mInherit{};
	UINT mInheritFactors = 0;
	bool mInheritSamples = false;

	SHIM_QUERY_INTERFACE(&__uuidof(ID3D11BlendState))
	void STDMETHODCALLTYPE GetDesc(D3D11_BLEND_DESC *pDesc) override
	{
		*pDesc = mDesc;
	}
};

class ShimDepthStencilState final : public ShimChild<ID3D11DepthStencilState>
{
public:
	D3D11_DEPTH_STENCIL_DESC mDesc;
	std::optional<D3D11_DEPTH_STENCIL_DESC> mInherit;
	bool mInheritRef = false;

	SHIM_QUERY_INTERFACE(&__uuidof(ID3D11DepthStencilState))
	void STDMETHODCALLTYPE GetDesc(D3D11_DEPTH_STENCIL_DESC *pDesc) override
	{
		*pDesc = mDesc;
	}
};

class ShimRasterizerState final : public ShimChild<ID3D11RasterizerState>
{
public:
	D3D11_RASTERIZER_DESC mDesc;

	SHIM_QUERY_INTERFACE(&__uuidof(ID3D11RasterizerState))
	void STDMETHODCALLTYPE GetDesc(D3D11_RASTERIZER_DESC *pDesc) override
	{
		*pDesc = mDesc;
	}
};

class ShimSamplerState final : public ShimChild<ID3D11SamplerState>
{
public:
	struct VkShimSampler *vk = nullptr;
	D3D11_SAMPLER_DESC mDesc;
	D3D12_CPU_DESCRIPTOR_HANDLE mHandle;

	~ShimSamplerState();

	SHIM_QUERY_INTERFACE(&__uuidof(ID3D11SamplerState))
	void STDMETHODCALLTYPE GetDesc(D3D11_SAMPLER_DESC *pDesc) override
	{
		*pDesc = mDesc;
	}
};

class ShimInputLayout final : public ShimChild<ID3D11InputLayout>
{
public:
	// As for ShimShader
	UINT64 mId;
	std::vector<D3D12_INPUT_ELEMENT_DESC> mElements;
	// What the SemanticName of the elements points at
	std::vector<std::string> mSemantics;

	~ShimInputLayout();

	SHIM_QUERY_INTERFACE(&__uuidof(ID3D11InputLayout))
};

UINT64 ShimNextId();
