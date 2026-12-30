#include "../ShaderRecords.h"
#include "DrawPath.h"
#include "../desktop/RenderDiagnostics.h"
#include "../ShaderStats.h"
#include "../RenderTrace.h"
#include "../lod/Program.h"

#include <d3dcompiler.h>
#include <immintrin.h>

#include <algorithm>
#include <bit>
#include <deque>
#include <map>
#include <mutex>
#include <ranges>
#include <span>
#include <string_view>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Bridge.h"
#include "BufferHash.h"
#include "Dxc.h"
#include "Dx12Device.h"
#include "DxilPatch.h"
#include "FrameDump.h"
#include "HashDump.h"
#include "IndexBuffer.h"
#include "PresentPass.h"
#include "ReadbackRing.h"
#include "ShimContext.h"
#include "ShimDevice.h"
#include "ShimObjects.h"
#include "TextureHash.h"
#include "util.h"

#include "../globals.h"
#include "../HackerContext.h"
#include "../Hunting.h"
#include "../ModAudio.h"
#include "../FrameCapture.h"
#include "../desktop/Commands.h"
#include "../Overlay.h"
#include "../profiling.h"
#include "../ResourceHash.h"
#include "../vk/VkScope.h"

volatile bool dx12_draw_path_active;
std::atomic<UINT> dx12_draw_generation{1};
bool dx12_mods_disabled;
static bool mods_faulted;
static std::atomic<bool> has_skin_cache_skips;
static std::unordered_set<UINT> standalone_skin_skips;

// What the engine did with the game's draws since the last report
static struct {
	unsigned draws, skipped, mod_draws, mod_dispatches;
	unsigned vertex_buffers_matched, constant_buffers_matched;
	unsigned reaches_known, reaches_failed;
	unsigned buffers_remembered, buffers_looked_up;
	unsigned lookups_missing, lookups_unsettled, lookups_unstamped, lookups_new;
	// Buffers whose hash a mod matched before or after it was worked out
	// again, and how many of those the report has no line for
	unsigned republished, republished_unnoted;
	unsigned skin_dispatches, skin_unconfirmed, skin_replaced, skin_swapped, skin_failed;
	unsigned bone_reads, bone_conversions, bone_failures;
	// Tables copied for what mods replace: in the game's reserve, and in
	// the side heap for a mod's changes and for the game's own tables
	unsigned table_copies, side_copies, side_base_copies, table_descriptors, side_switches;
	unsigned table_unbounded, table_no_room;
	unsigned skin_filter_misses;
	unsigned buffers_unpacked, skin_stood_in, skin_aliased;
	// Draws of mods given a buffer the mods wrote in place of the game's
	unsigned written_swapped;
	// Draws of mods with shaders of their own: made with those, and made
	// with the game's for want of a pipeline with them
	unsigned custom_draws, custom_failed;
	// Of those made with them, how many with the game's root signature
	// extended for registers it has nothing for
	unsigned custom_extended;
	// Only counted with dx12_dump_hashes, in QueryPerformanceCounter ticks
	UINT64 wait_ticks, before_ticks, buffer_ticks, draw_ticks, after_ticks;
} stats;

static UINT64 ticks()
{
	LARGE_INTEGER now;

	QueryPerformanceCounter(&now);
	return now.QuadPart;
}

// -----------------------------------------------------------------------------
// Which draws to look at

// The hashes of overrides and patched shaders, for the threads recording to
// look up without the lock of Bridge.h. Replaced as a whole when the
// configuration changes, which waits for whoever is looking at the old one.
typedef std::unordered_set<UINT64> HashSet;
static HashSet *wanted_hashes;
static SRWLOCK wanted_lock = SRWLOCK_INIT;
static unsigned seen_override_generation;
// With hunting enabled every draw is the engine's business
static volatile bool want_all;

bool Dx12DrawPipelineWanted(Dx12GraphicsCommandList *list)
{
	ID3D12PipelineState *state = list->mState.pipeline;
	UINT generation = dx12_draw_generation;
	Dx12GraphicsCommandList::PipelineMemo *memo;
	const Dx12PipelineInfo *pipeline;
	bool wanted = false;

	pipeline = Dx12ListPipeline(list);
	memo = list->MemoOf(state);
	if (memo->pipeline == state && memo->wanted_generation == generation) {
		wanted = memo->wanted;
	} else if (pipeline) {
		if (want_all) {
			wanted = true;
		} else {
			AcquireSRWLockShared(&wanted_lock);
			if (wanted_hashes) {
				for (const Dx12ShaderInfo *shader : pipeline->shaders)
					wanted |= shader && wanted_hashes->count(shader->hash);
			}
			ReleaseSRWLockShared(&wanted_lock);
			const auto *cs = pipeline->shaders[DX12_STAGE_CS];
			wanted |= cs && cs->skin_cache && has_skin_cache_skips;
		}
	}

	// Nothing of the mods goes on a list whose queue cannot be made to wait
	// for it, see Dx12ShimQueueWaits. Nor on a bundle: it inherits root
	// arguments the proxy does not see, and may not set heaps of its own.
	if (wanted && (list->mBundle || Dx12ShimQueueUnordered(list->mQueue)))
		wanted = false;

	if (memo->pipeline == state) {
		memo->wanted_generation = generation;
		memo->wanted = wanted;
	}
	list->mWantedPipeline = state;
	list->mWantedGeneration = generation;
	list->mWanted = wanted;
	return wanted;
}

// -----------------------------------------------------------------------------
// The game's resources as the engine sees them

enum PublishedKind {
	PUBLISHED_RESOURCE,
	PUBLISHED_VERTEX_BUFFER,
	PUBLISHED_INDEX_BUFFER,
	// A vertex buffer as a dispatch that skins it reads it, see SkinDispatch.
	// Apart from the same buffer bound for a draw, which has an index
	// buffer to say how much of it counts.
	PUBLISHED_SKIN_BUFFER,
	PUBLISHED_WRITTEN_RANGE,
};

struct PublishedKey {
	ID3D12Resource *resource;
	UINT64 offset;
	UINT kind;
	UINT width = 0;

	bool operator==(const PublishedKey &) const = default;
};

struct PublishedKeyHash {
	size_t operator()(const PublishedKey &key) const
	{
		return (size_t)(((UINT64)(uintptr_t)key.resource ^ (key.offset * 0x9e3779b97f4a7c15ull) ^ key.kind ^
			(UINT64(key.width) << 32)) * 0xff51afd7ed558ccdull >> 17);
	}
};

// One per resource of the game the engine asked about, or per range of one
// for the buffers a game carves its vertex and index buffers out of. Kept, so
// that the engine sees the same object for the same resource every time: it
// remembers by address which ones matched nothing.
struct Published {
	// Referenced. The views have a reference on the resource themselves.
	ID3D11Resource *resource;
	ID3D11ShaderResourceView *srv;
	ID3D11UnorderedAccessView *uav;
	Microsoft::WRL::ComPtr<ID3D11View> target;

	// What the object and its hash were made from, to notice when the
	// address has passed on to something else
	D3D12_RESOURCE_DESC desc;
	UINT64 serial;
	UINT64 bytes;
	bool has_data_hash;
	bool default_target;
	uint32_t data_hash;
	// Textures: see Dx12ResourceInfo
	bool hash_pending;
	// Vertex buffers: the part its index buffer reaches, see VertexReach
	UINT64 reach_bytes;
	uint32_t reach_hash;
	UINT config;
	// Buffers: counts the times any of the above changed, and the hash and
	// dx12_frame of the last of those, for the report. The hash is the one
	// the resource has, which alias_skin_vertices may have replaced.
	UINT version;
	uint32_t hash;
	uint32_t unaliased_hash;
	UINT version_frame;

	// Referenced. A buffer of ours that the compute shaders of mods write
	// in place of this one, see "Buffers of the game that mods write".
	ID3D11Buffer *standin;
	ID3D11UnorderedAccessView *standin_uav;
	UINT standin_frame;
	bool standin_drawn;
	// Holds what the mods wrote for what the game has in its buffer now,
	// and the scope a dispatch of a mod last wrote it in
	bool standin_valid;
	UINT64 standin_scope;
	// Dx12ResourceInfo::serial of the buffer of the game it was written for
	UINT64 standin_serial;

	UINT frame;
};

static std::unordered_map<PublishedKey, Published, PublishedKeyHash> published;
// Only successfully written, disjoint native intervals are eligible for a draw.
static std::unordered_map<ID3D12Resource*, std::map<UINT64, Published*>> written_ranges;
static volatile LONG64 written_filter[64];
static UINT skin_filter_bit(UINT64 va);
// Counts configurations, as which of the hashes a resource could have had
// under D3D11 is the one to use depends on what the mods ask for
// Read by the threads recording without the lock, see draw_is_boring
static volatile UINT config_generation = 1;

static void set_resource_hash(ID3D11Resource *resource, D3D11_RESOURCE_DIMENSION type, uint32_t hash, uint32_t data_hash,
		const D3D11_TEXTURE2D_DESC *desc)
{
	EnterCriticalSectionPretty(&G->mResourcesLock);
	ResourceHandleInfo *info = &G->mResources[resource];
	info->type = type;
	info->hash = hash;
	info->orig_hash = hash;
	info->data_hash = data_hash;
	info->texture_override_candidates_valid = false;
	if (desc)
		info->desc2D = *desc;
	LeaveCriticalSection(&G->mResourcesLock);

	ForgetTextureOverrideMiss(resource);
}

volatile UINT dx12_standins_live;
volatile LONG dx12_tracked_skins_live;
static uint64_t skin_config_generation;

static void release_standin(Published *entry)
{
	if (entry->standin_uav)
		entry->standin_uav->Release();
	if (entry->standin) {
		entry->standin->Release();
		dx12_standins_live--;
	}
	entry->standin_uav = NULL;
	entry->standin = NULL;
	entry->standin_valid = false;
}

static void release_published(Published *entry)
{
	release_standin(entry);
	entry->target.Reset();
	if (entry->srv)
		entry->srv->Release();
	if (entry->uav)
		entry->uav->Release();
	if (entry->resource)
		entry->resource->Release();
	entry->srv = NULL;
	entry->uav = NULL;
	entry->resource = NULL;
}

template <class Object>
static Object* new_game_resource(D3D11_RESOURCE_DIMENSION dimension, const D3D12_RESOURCE_DESC *desc)
{
	Object *object = new Object();

	// No resource: the game's may be gone at any time
	object->r.dimension = dimension;
	object->r.desc = *desc;
	object->r.foreign = true;
	// Has the engine's record of the object removed along with it
	new ResourceReleaseTracker(object);
	return object;
}

static UINT bind_flags(const D3D12_RESOURCE_DESC *desc)
{
	UINT flags = 0;

	if (!(desc->Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
		flags |= D3D11_BIND_SHADER_RESOURCE;
	if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
		flags |= D3D11_BIND_RENDER_TARGET;
	if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
		flags |= D3D11_BIND_DEPTH_STENCIL;
	if (desc->Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
		flags |= D3D11_BIND_UNORDERED_ACCESS;
	return flags;
}

static ID3D11Resource* new_game_buffer(const D3D12_RESOURCE_DESC *desc, UINT64 bytes, UINT flags)
{
	ShimBuffer *buffer = new_game_resource<ShimBuffer>(D3D11_RESOURCE_DIMENSION_BUFFER, desc);

	buffer->mDesc = {};
	buffer->mDesc.ByteWidth = (UINT)min(bytes, (UINT64)UINT_MAX);
	buffer->mDesc.BindFlags = flags;
	return buffer;
}

static ID3D11Resource* new_game_texture(const Dx12ResourceInfo *info, D3D11_TEXTURE2D_DESC *desc2d)
{
	const D3D12_RESOURCE_DESC *desc = &info->desc;

	*desc2d = {};
	switch (desc->Dimension) {
	case D3D12_RESOURCE_DIMENSION_BUFFER:
		return new_game_buffer(desc, desc->Width, bind_flags(desc));
	case D3D12_RESOURCE_DIMENSION_TEXTURE1D: {
		ShimTexture1D *texture = new_game_resource<ShimTexture1D>(D3D11_RESOURCE_DIMENSION_TEXTURE1D, desc);
		texture->mDesc = {};
		texture->mDesc.Width = (UINT)desc->Width;
		texture->mDesc.MipLevels = desc->MipLevels;
		texture->mDesc.ArraySize = desc->DepthOrArraySize;
		texture->mDesc.Format = desc->Format;
		texture->mDesc.BindFlags = bind_flags(desc);
		return texture;
	}
	case D3D12_RESOURCE_DIMENSION_TEXTURE3D: {
		ShimTexture3D *texture = new_game_resource<ShimTexture3D>(D3D11_RESOURCE_DIMENSION_TEXTURE3D, desc);
		texture->mDesc = {};
		texture->mDesc.Width = (UINT)desc->Width;
		texture->mDesc.Height = desc->Height;
		texture->mDesc.Depth = desc->DepthOrArraySize;
		texture->mDesc.MipLevels = desc->MipLevels;
		texture->mDesc.Format = desc->Format;
		texture->mDesc.BindFlags = bind_flags(desc);
		return texture;
	}
	default: {
		ShimTexture2D *texture = new_game_resource<ShimTexture2D>(D3D11_RESOURCE_DIMENSION_TEXTURE2D, desc);
		desc2d->Width = (UINT)desc->Width;
		desc2d->Height = desc->Height;
		desc2d->MipLevels = desc->MipLevels;
		desc2d->ArraySize = desc->DepthOrArraySize;
		desc2d->Format = desc->Format;
		desc2d->SampleDesc = desc->SampleDesc;
		desc2d->BindFlags = bind_flags(desc);
		desc2d->MiscFlags = info->cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;
		texture->mDesc = *desc2d;
		return texture;
	}
	}
}

// D3D12 does not record everything that went into the hash of a D3D11
// resource, so there are a few it could have been. The one a mod asks for is
// the one the game's D3D11 renderer would have produced. Failing that, with
// match_lower_mip_textures, that of the texture this is a copy of without its
// top mip levels, which a copy has the data hash of (propagate_hash).
uint32_t Dx12PickTextureHash(const Dx12ResourceInfo *info, const PaletteDeclaration *range)
{
	auto matches = [&](uint32_t hash) {
		return range ? range->registration->textures.contains(hash) : G->mTextureOverrideMap.contains(hash);
	};
	D3D11_TEXTURE2D_DESC desc, origins[LOWER_MIP_TEXTURE_ORIGINS];
	uint32_t hash, first = 0;
	UINT levels, count, o;
	int rule;

	for (rule = 0; rule < DX12_FORMAT_RULE_COUNT; rule++) {
		hash = Dx12TextureHash(info, (Dx12FormatRule)rule);
		if (matches(hash))
			return hash;
		if (!rule)
			first = hash;
	}

	if (!G->match_lower_mip_textures || !info->has_data_hash || G->mTextureOverrideMap.empty())
		return first;
	for (levels = 1; levels <= LOWER_MIP_TEXTURE_LEVELS; levels++) {
		for (rule = 0; rule < DX12_FORMAT_RULE_COUNT; rule++) {
			Dx12TextureDesc(info, (Dx12FormatRule)rule, &desc);
			count = LowerMipTextureOrigins(&desc, levels, origins);
			for (o = 0; o < count; o++) {
				hash = CalcTexture2DDescHash(info->data_hash, &origins[o]);
				if (matches(hash))
					return hash;
			}
		}
	}
	return first;
}

// A buffer the game's compute shaders write is created without contents under
// D3D11, which leaves the description to be hashed, as for constant buffers
static uint32_t pick_written_buffer_hash(UINT64 bytes)
{
	static const UINT flags[] = {
		D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
		D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
		D3D11_BIND_UNORDERED_ACCESS,
	};
	D3D11_BUFFER_DESC desc = {};
	uint32_t hash, first = 0;
	size_t i;

	desc.ByteWidth = (UINT)bytes;
	desc.Usage = D3D11_USAGE_DEFAULT;
	for (i = 0; i < ARRAYSIZE(flags); i++) {
		desc.BindFlags = flags[i];
		hash = crc32c_hw(0, &desc, sizeof(desc));
		if (G->mTextureOverrideMap.count(hash))
			return hash;
		if (!i)
			first = hash;
	}
	return first;
}

// reach is the vertex buffer cut down to what its index buffer uses, if that
// is known
static uint32_t pick_buffer_hash(const Dx12BufferHash *data, const Dx12BufferHash *reach, UINT kind)
{
	static const UINT vertex_flags[] = { D3D11_BIND_VERTEX_BUFFER, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE };
	static const UINT index_flags[] = { D3D11_BIND_INDEX_BUFFER, D3D11_BIND_INDEX_BUFFER | D3D11_BIND_SHADER_RESOURCE };
	const UINT *flags = kind == PUBLISHED_INDEX_BUFFER ? index_flags : vertex_flags;
	uint32_t hash, first = 0;
	size_t i;

	for (i = 0; i < ARRAYSIZE(vertex_flags); i++) {
		hash = Dx12BufferDescHash(data, flags[i]);
		if (G->mTextureOverrideMap.count(hash))
			return hash;
		if (!i)
			first = hash;
	}
	for (i = 0; reach && i < ARRAYSIZE(vertex_flags); i++) {
		hash = Dx12BufferDescHash(reach, flags[i]);
		if (G->mTextureOverrideMap.count(hash))
			return hash;
	}
	return first;
}

// -----------------------------------------------------------------------------
// A D3D12 renderer may upload more than the vertices of one mesh in a go, or
// bind more than it uploaded, where its D3D11 counterpart created a buffer of
// just those vertices. What tells where a mesh ends is its index buffer: the
// D3D11 buffer was the vertices up to the last one an index refers to.
//
// Finding that takes the contents of both buffers, which are only on the GPU
// by the time a draw pairs them up. They are copied to where they can be read
// the first time the engine asks about the vertex buffer, and until that has
// happened, a few frames later, the buffer goes by the hash of all of it.

struct ReachKey {
	ID3D12Resource *vb;
	UINT64 vb_offset;
	ID3D12Resource *ib;
	UINT64 ib_offset;
	UINT ib_bytes;
	UINT index_bytes;
	UINT stride;
	UINT skin;

	bool operator<(const ReachKey &other) const
	{
		return memcmp(this, &other, sizeof(*this)) < 0;
	}
};

enum ReachState {
	REACH_PENDING,
	REACH_KNOWN,
	REACH_FAILED,
};

struct VertexReach {
	ReachState state;
	uint64_t generation;
	const LodMesh *mesh;
	// What was uploaded to the two ranges when this was worked out
	uint32_t vb_upload, ib_upload;
	UINT frame;

	// Pending: the index buffer followed by vb_bytes of the vertex buffer,
	// in readback or at readback_offset of the ring
	ID3D12Resource *readback;
	UINT64 readback_offset;
	bool in_ring;
	UINT64 vb_bytes;
	UINT64 fence;

	Dx12BufferHash hash;
};

static std::map<ReachKey, VertexReach> reaches;
// A cached buffer borrows both its Published and its VertexReach from the
// same vertex resource. Retire both pointers before erasing either record.
static UINT &buffer_cache_generation(ID3D12Resource *resource)
{
	static UINT generations[4096];
	return generations[((UINT64)(uintptr_t)resource * 0x9e3779b97f4a7c15ull) >> 52];
}

struct PendingReach {
	ReachKey key;
	bool in_ring;
};
static std::vector<PendingReach> pending_reaches;
static UINT reach_frame;
static UINT64 reach_frame_bytes;

// Upload age and the copy budget advance at Present. Pending readbacks
// can finish separately, under the shim lock in update_reaches.
static std::atomic<UINT> reach_revision{1};

static UINT64 reach_window()
{
	return (UINT64(reach_revision.load(std::memory_order_relaxed)) << 32) | dx12_frame;
}

const UINT64 REACH_MAX_BYTES = 64 << 20;
// Per frame, so that a scene coming into view does not copy all its meshes
// at once
const UINT64 REACH_FRAME_BYTES = 32 << 20;
const size_t REACH_MAX_PENDING = 32;
// Per frame as well: what was copied is gone through at present, with the
// lock held
const UINT64 REACH_FINISH_BYTES = 8 << 20;
// An upload recorded this recently may not have been executed yet
const UINT REACH_UPLOAD_AGE = 3;
// Known reaches not looked at for a while are only erased beyond this many. A
// mesh drawn again later, such as a character switched back in, would
// otherwise be drawn as the game's until its reach was worked out again,
// behind every other mesh that needs one. Failed ones always go, so that the
// next time the mesh is drawn the reach is tried again.
const size_t REACH_KEPT = 16384;

// The buffers the copies were read from, kept for the next meshes while there
// are any: a scene coming into view has hundreds of them looked at
static std::vector<ID3D12Resource*> spare_readbacks;
const UINT64 REACH_READBACK_STEP = 1 << 16;
const UINT64 REACH_SPARE_BYTES = 4 << 20;
const size_t REACH_SPARES = 4;

// Making and releasing a buffer for each copy held the draw up for 10-40 ms at
// a time while the game was loading, with the lock held. Reaches are done with
// in the order they were started (the fence only goes up, and update_reaches
// only ever drops pending ones from the front), which a ring needs. A copy
// that does not fit has a buffer of its own as before.
static Dx12ReadbackRing reach_ring;
static bool reach_ring_failed;
const UINT64 REACH_RING_BYTES = 8 << 20;

static bool reach_ring_alloc(UINT64 bytes, UINT64 *offset)
{
	if (!reach_ring.resource && !reach_ring_failed && !reach_ring.Create(dx12_shim->device, REACH_RING_BYTES)) {
		reach_ring_failed = true;
		Dx12LogInfo("*** Failed to create the readback buffer for index reaches, each gets one of its own\n");
	}
	return reach_ring.Alloc(bytes, offset);
}

// For the oldest copy in the ring, once what it read is gone through
static void reach_ring_free()
{
	reach_ring.FreeOldest();
}

// Whether a list of ours can copy from a buffer of the game, which it does
// without a barrier: the buffer is in COMMON for our lists (see decays in
// ResourceTracker.cpp), which the copy promotes from, or in upload memory,
// which is always in a state to be read. False for readback memory, a state
// not known, or a buffer the game has evicted.
static bool reach_readable(ID3D12Resource *resource)
{
	Dx12ResourceInfo info;

	if (!Dx12GetResourceInfo(resource, &info) || info.state == DX12_STATE_UNKNOWN)
		return false;
	if (info.state && !(info.state & D3D12_RESOURCE_STATE_COPY_SOURCE))
		return false;
	return Dx12ShimReadGameResource(resource);
}

static bool start_reach(const ReachKey *key, VertexReach *reach, UINT64 vb_bytes)
{
	D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_READBACK };
	D3D12_RESOURCE_DESC desc = {};
	ID3D12GraphicsCommandList *list;
	ID3D12Resource *destination;
	Profiling::Spike::Scope spike(Profiling::Spike::DX12_REACH, L"start, bytes", vb_bytes);
	UINT i;

	if (!reach_readable(key->vb) || (key->ib != key->vb && !reach_readable(key->ib)))
		return false;

	reach->in_ring = reach_ring_alloc(key->ib_bytes + vb_bytes, &reach->readback_offset);
	if (reach->in_ring) {
		destination = reach_ring.resource;
	} else {
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		// In steps, for one that finish_reach kept to do for another mesh
		desc.Width = (key->ib_bytes + vb_bytes + REACH_READBACK_STEP - 1) & ~(REACH_READBACK_STEP - 1);
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		for (i = 0; i < spare_readbacks.size(); i++) {
			if (spare_readbacks[i]->GetDesc().Width < desc.Width)
				continue;
			reach->readback = spare_readbacks[i];
			spare_readbacks.erase(spare_readbacks.begin() + i);
			break;
		}
		if (!reach->readback && FAILED(dx12_shim->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&reach->readback))))
			return false;
		destination = reach->readback;
		reach->readback_offset = 0;
	}

	list = Dx12ShimList();
	list->CopyBufferRegion(destination, reach->readback_offset, key->ib, key->ib_offset, key->ib_bytes);
	list->CopyBufferRegion(destination, reach->readback_offset + key->ib_bytes, key->vb, key->vb_offset, vb_bytes);
	// The game may be rid of its buffers before our list is executed, if
	// it drops the list that draws with them
	Dx12ShimDeferRelease(key->ib);
	Dx12ShimDeferRelease(key->vb);

	reach->vb_bytes = vb_bytes;
	reach->fence = Dx12ShimPendingFence();
	return true;
}

// What vertex_reach went by besides its arguments
struct ReachLookup {
	// The answer is the same the next time, unless one of the buffers
	// changes or the entry of reaches is erased
	bool settled;
	VertexReach *reach;
	// How far it got with the index buffer
	bool ib_asked, ib_found, ib_hashed;
	// The list's own copies decided ib_hashed, see Dx12FindListBufferHash
	bool ib_own;
	ID3D12Resource *ib;
	UINT64 ib_offset;
	Dx12BufferHash ib_upload;
};

// What the list of the open scope copied to buffers so far, or NULL
static const Dx12ListBufferWrites* scope_writes();

// What is known about a vertex buffer drawn with the index buffer of the view,
// or NULL. Sets off finding out if it is not known.
static const Dx12BufferHash* vertex_reach(ID3D12Resource *vb, UINT64 vb_offset, UINT64 vb_bytes, UINT stride,
		const Dx12BufferHash *vb_upload, const D3D12_INDEX_BUFFER_VIEW *view, ReachLookup *lookup)
{
	Dx12BufferHash &ib_upload = lookup->ib_upload;
	ReachKey key = {};

	*lookup = {};
	lookup->settled = true;
	if (!stride || !view->BufferLocation || !view->SizeInBytes || vb_bytes < stride)
		return NULL;
	if (view->Format != DXGI_FORMAT_R16_UINT && view->Format != DXGI_FORMAT_R32_UINT)
		return NULL;
	// Only for what was uploaded once and left alone: anything else is
	// not a mesh a mod could have a hash for
	lookup->ib_asked = true;
	if (!Dx12FindBuffer(view->BufferLocation, &key.ib, &key.ib_offset))
		return NULL;
	lookup->ib_found = true;
	lookup->ib = key.ib;
	lookup->ib_offset = key.ib_offset;
	if (!Dx12FindListBufferHash(scope_writes(), key.ib, key.ib_offset, &ib_upload, &lookup->ib_own))
		return NULL;
	lookup->ib_hashed = true;

	key.vb = vb;
	key.vb_offset = vb_offset;
	key.ib_bytes = (UINT)min((UINT64)view->SizeInBytes, ib_upload.bytes);
	key.index_bytes = view->Format == DXGI_FORMAT_R16_UINT ? 2 : 4;
	key.stride = stride;

	auto found = reaches.find(key);
	if (found != reaches.end()) {
		VertexReach *reach = &found->second;

		reach->frame = dx12_frame;
		if (reach->state == REACH_PENDING) {
			lookup->settled = false;
			return NULL;
		}
		if (reach->vb_upload == vb_upload->data_hash && reach->ib_upload == ib_upload.data_hash) {
			lookup->reach = reach;
			return reach->state == REACH_KNOWN ? &reach->hash : NULL;
		}
		++buffer_cache_generation(key.vb);
		reaches.erase(found);
	}

	// From here on it depends on when it is asked
	lookup->settled = false;
	if (dx12_frame - vb_upload->frame < REACH_UPLOAD_AGE || dx12_frame - ib_upload.frame < REACH_UPLOAD_AGE)
		return NULL;
	vb_bytes = min(vb_bytes, vb_upload->bytes);
	if (key.ib_bytes + vb_bytes > REACH_MAX_BYTES)
		return NULL;
	if (reach_frame != dx12_frame) {
		reach_frame = dx12_frame;
		reach_frame_bytes = 0;
	}
	if (pending_reaches.size() >= REACH_MAX_PENDING)
		return NULL;
	// The first of a frame goes ahead whatever its size, or a mesh larger
	// than the budget would never be looked at
	if (reach_frame_bytes && reach_frame_bytes + key.ib_bytes + vb_bytes > REACH_FRAME_BYTES)
		return NULL;
	reach_frame_bytes += key.ib_bytes + vb_bytes;

	VertexReach *reach = &reaches[key];
	*reach = {};
	reach->vb_upload = vb_upload->data_hash;
	reach->ib_upload = ib_upload.data_hash;
	reach->frame = dx12_frame;
	if (start_reach(&key, reach, vb_bytes)) {
		reach->state = REACH_PENDING;
		pending_reaches.push_back({ key, reach->in_ring });
	} else {
		reach->state = REACH_FAILED;
		stats.reaches_failed++;
	}
	return NULL;
}

// Where the sections of a mesh end that the mods name: a mod made for the
// D3D11 game expects the vertex buffer to end with the vertices of its last
// section, and a D3D12 build of the mesh may have more sections than that.
// In ascending order, each once.
static std::vector<UINT> section_ends;
static UINT section_ends_config;

static void collect_section_ends()
{
	if (section_ends_config == config_generation)
		return;
	section_ends_config = config_generation;

	section_ends.clear();
	for (const auto &entry : G->mTextureOverrideMap) {
		for (const TextureOverride &texture_override : entry.second) {
			if (texture_override.match_first_index.op == FuzzyMatchOp::EQUAL
			    && texture_override.match_index_count.op == FuzzyMatchOp::EQUAL)
				section_ends.push_back(texture_override.match_first_index.val + texture_override.match_index_count.val);
		}
	}
	std::sort(section_ends.begin(), section_ends.end());
	section_ends.erase(std::unique(section_ends.begin(), section_ends.end()), section_ends.end());
}

static bool reach_matches(const Dx12BufferHash *hash)
{
	return G->mTextureOverrideMap.count(Dx12BufferDescHash(hash, D3D11_BIND_VERTEX_BUFFER))
		|| G->mTextureOverrideMap.count(Dx12BufferDescHash(hash, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE));
}

// For working out offline what a mod's hash was made of
static void dump_reach(const ReachKey *key, const BYTE *data, UINT64 bytes)
{
	wchar_t path[MAX_PATH], name[64];
	FILE *file = NULL;

	if (!GetModuleFileName(migoto_handle, path, MAX_PATH))
		return;
	wcsrchr(path, L'\\')[1] = 0;
	if (wcscat_s(path, L"dx12_reach"))
		return;
	CreateDirectoryW(path, NULL);
	swprintf_s(name, L"\\%llu_%u_%u_%u_%llu.bin", key->vb_offset, key->ib_bytes, key->index_bytes, key->stride, bytes);
	if (wcscat_s(path, name))
		return;

	_wfopen_s(&file, path, L"wb");
	if (!file)
		return;
	fwrite(data, 1, (size_t)bytes, file);
	fclose(file);
}

// The half Unity makes of a float: the nearest, and the one further from zero
// of two that are as near
static UINT16 unity_half(UINT32 value)
{
	UINT16 sign = (UINT16)(value >> 16 & 0x8000);
	UINT32 mantissa = value & 0x7fffff, shift;
	int exponent = (int)(value >> 23 & 0xff) - 127;

	if (exponent > 15)
		return sign | 0x7c00;
	if (exponent >= -14)
		return (UINT16)(sign | (((UINT32)(exponent + 15) << 10 | mantissa >> 13) + (mantissa >> 12 & 1)));
	if (exponent < -25)
		return sign;
	shift = (UINT32)(-1 - exponent);
	mantissa |= 0x800000;
	return (UINT16)(sign | ((mantissa >> shift) + (mantissa >> (shift - 1) & 1)));
}

// Unity keeps the positions of a mesh with compressed vertices as four halves
// under D3D11 and as three floats under D3D12. The mods have the hash of the
// former, 4 bytes shorter a vertex, which is what this makes of the latter.
// False where that is not to be tried.
static bool pack_positions(const BYTE *vertices, UINT64 count, UINT stride, std::vector<BYTE> *packed)
{
	static int unity;
	UINT16 halves[4] = { 0, 0, 0, 0x3c00 };
	const UINT32 *position;
	BYTE *out;
	UINT64 i;

	if (!unity)
		unity = GetModuleHandleW(L"UnityPlayer.dll") ? 1 : -1;
	if (unity < 0 || stride <= 12 || !count)
		return false;

	packed->resize((size_t)(count * (stride - 4)));
	out = packed->data();
	for (i = 0; i < count; i++, vertices += stride, out += stride - 4) {
		position = (const UINT32*)vertices;
		halves[0] = unity_half(position[0]);
		halves[1] = unity_half(position[1]);
		halves[2] = unity_half(position[2]);
		memcpy(out, halves, 8);
		memcpy(out + 8, vertices + 12, stride - 12);
	}
	return true;
}

template <typename Index>
static Index max_reach_index(const BYTE *data, UINT count, Index last)
{
	constexpr Index strip_restart = Index(-1);
	for (UINT i = 0; i < count; i++, data += sizeof(Index)) {
		Index index;
		memcpy(&index, data, sizeof(index));
		if (index != strip_restart)
			last = max(last, index);
	}
	return last;
}

template <typename Index>
static __declspec(noinline) Index max_reach_index_avx2(const BYTE *data, UINT count, Index last)
{
	constexpr UINT lanes = 32 / sizeof(Index);
	const __m256i strip_restart = _mm256_set1_epi32(-1);
	__m256i maxima = _mm256_setzero_si256();
	while (count >= lanes) {
		const __m256i values = _mm256_loadu_si256((const __m256i*)data);
		if (sizeof(Index) == sizeof(UINT16)) {
			const __m256i valid = _mm256_andnot_si256(_mm256_cmpeq_epi16(values, strip_restart), values);
			maxima = _mm256_max_epu16(maxima, valid);
		} else {
			const __m256i valid = _mm256_andnot_si256(_mm256_cmpeq_epi32(values, strip_restart), values);
			maxima = _mm256_max_epu32(maxima, valid);
		}
		data += 32;
		count -= lanes;
	}

	alignas(32) Index values[lanes];
	_mm256_store_si256((__m256i*)values, maxima);
	_mm256_zeroupper();
	for (Index value : values)
		last = max(last, value);
	return max_reach_index(data, count, last);
}

template <typename Index>
static void scan_reach_indices(const BYTE *data, UINT bytes, const std::vector<UINT> &section_ends, bool avx2,
		std::vector<UINT64> &ends)
{
	constexpr UINT min_avx2_indices = 128;
	const UINT count = bytes / sizeof(Index);
	UINT first = 0;
	Index last = 0;
	auto append_end = [&](UINT end) {
		const UINT length = end - first;
		const BYTE *start = data + first * sizeof(Index);
		if (avx2 && length >= min_avx2_indices)
			last = max_reach_index_avx2(start, length, last);
		else
			last = max_reach_index(start, length, last);
		const UINT64 vertices = (UINT64)last + 1;
		if (ends.empty() || ends.back() != vertices)
			ends.push_back(vertices);
		first = end;
	};

	for (UINT end : section_ends) {
		if (end >= count)
			break;
		if (end != 0)
			append_end(end);
	}
	append_end(count);
}

static void finish_reach(const ReachKey *key, VertexReach *reach)
{
	D3D12_RANGE range = { 0, (SIZE_T)(key->ib_bytes + reach->vb_bytes) }, nothing = {};
	const UINT64 limit = reach->vb_bytes / key->stride;
	Profiling::Spike::Scope spike(Profiling::Spike::DX12_REACH, L"finish, bytes", reach->vb_bytes);
	// Vertices used up to the end of each section, which never go down
	std::vector<UINT64> ends;
	Dx12BufferHash hash = {}, matched = {}, packed_hash = {};
	std::vector<BYTE> packed;
	BYTE *data = NULL;

	reach->state = REACH_FAILED;
	stats.reaches_failed++;
	if (Dx12ShimSubmissionDiscarded(reach->fence))
		data = NULL;
	else if (reach->in_ring)
		data = reach_ring.data + reach->readback_offset;
	else if (FAILED(reach->readback->Map(0, &range, (void**)&data)))
		data = NULL;
	if (data && key->skin) {
		if (G->lod_program && reach->generation == G->lod_program->generation &&
		    crc32c_hw(0, data, key->ib_bytes) == reach->ib_upload &&
		    crc32c_hw(0, data + key->ib_bytes, reach->vb_bytes) == reach->vb_upload) {
			reach->mesh = G->lod_program->skin_mesh(reach->vb_upload, reach->ib_upload, key->ib_bytes / 32,
				key->stride, {data + key->ib_bytes, size_t(reach->vb_bytes)}, {data, key->ib_bytes}).value_or(nullptr);
			reach->state = REACH_KNOWN;
			stats.reaches_failed--;
			stats.reaches_known++;
		}
		if (!reach->in_ring)
			reach->readback->Unmap(0, &nothing);
	} else if (data) {
		collect_section_ends();

		const bool avx2 = Dx12HasAvx2();
		if (key->index_bytes == 2)
			scan_reach_indices<UINT16>(data, key->ib_bytes, section_ends, avx2, ends);
		else
			scan_reach_indices<UINT32>(data, key->ib_bytes, section_ends, avx2, ends);

		for (UINT64 vertices : ends) {
			vertices = min(vertices, limit);
			hash.data_hash = crc32c_hw(hash.data_hash, data + key->ib_bytes + hash.bytes, (size_t)(vertices * key->stride - hash.bytes));
			hash.bytes = vertices * key->stride;
			if (!matched.bytes && reach_matches(&hash))
				matched = hash;
		}
		if (!matched.bytes && pack_positions(data + key->ib_bytes, min(ends.back(), limit), key->stride, &packed)) {
			for (UINT64 vertices : ends) {
				vertices = min(vertices, limit) * (key->stride - 4);
				packed_hash.data_hash = crc32c_hw(packed_hash.data_hash, packed.data() + packed_hash.bytes, (size_t)(vertices - packed_hash.bytes));
				packed_hash.bytes = vertices;
				if (!matched.bytes && reach_matches(&packed_hash))
					matched = packed_hash;
			}
		}

		reach->hash = matched.bytes ? matched : hash;
		reach->hash.frame = dx12_frame;
		reach->state = REACH_KNOWN;
		stats.reaches_failed--;
		stats.reaches_known++;

		if (G->dx12_dump_hashes) {
			Dx12DumpNote("Vertex buffer %p+%llu: stride %u, %u indices of %u bytes use %llu of %llu bytes, %Iu section ends tried. "
				"D3D11 would have hashed that as %08x or %08x%s\n",
				key->vb, key->vb_offset, key->stride, key->ib_bytes / key->index_bytes, key->index_bytes,
				reach->hash.bytes, reach->vb_bytes, ends.size(),
				Dx12BufferDescHash(&reach->hash, D3D11_BIND_VERTEX_BUFFER),
				Dx12BufferDescHash(&reach->hash, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE),
				matched.bytes ? ", which a mod asks for" : "");
			if (packed_hash.bytes) {
				Dx12DumpNote("  With its positions as halves, %llu bytes: %08x or %08x\n", packed_hash.bytes,
					Dx12BufferDescHash(&packed_hash, D3D11_BIND_VERTEX_BUFFER),
					Dx12BufferDescHash(&packed_hash, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE));
			}
			if (!matched.bytes && key->ib_bytes + reach->vb_bytes >= 65536)
				dump_reach(key, data, key->ib_bytes + reach->vb_bytes);
		}
		if (!reach->in_ring)
			reach->readback->Unmap(0, &nothing);
	}

	// update_reaches gives the space in the ring back
	if (reach->in_ring)
		return;
	if (spare_readbacks.size() < REACH_SPARES && reach->readback->GetDesc().Width <= REACH_SPARE_BYTES)
		spare_readbacks.push_back(reach->readback);
	else
		reach->readback->Release();
	reach->readback = NULL;
}

static void update_reaches()
{
	UINT64 finished = 0, bytes;
	size_t done;
	bool kept;

	if (!pending_reaches.empty())
		++reach_revision;
	for (done = 0; done < pending_reaches.size(); done++) {
		auto found = reaches.find(pending_reaches[done].key);

		if (found != reaches.end()) {
			// Strictly in order: the fence can move on while this goes
			// through the list, and finishing a later one first would
			// give the ring space of this one back before it is read
			if (!Dx12ShimFenceReached(found->second.fence))
				break;
			// The rest waits for the next frame. Until then their
			// buffers go by the hash of all of them, as before.
			bytes = found->first.ib_bytes + found->second.vb_bytes;
			if (finished && finished + bytes > REACH_FINISH_BYTES)
				break;
			finished += bytes;
			finish_reach(&found->first, &found->second);
		}
		if (pending_reaches[done].in_ring)
			reach_ring_free();
	}
	pending_reaches.erase(pending_reaches.begin(), pending_reaches.begin() + done);

	if (G->frame_no & 255)
		return;
	if (pending_reaches.empty()) {
		for (ID3D12Resource *readback : spare_readbacks)
			readback->Release();
		spare_readbacks.clear();
	}
	kept = reaches.size() <= REACH_KEPT;
	for (auto j = reaches.begin(); j != reaches.end();) {
		if (j->second.state != REACH_PENDING && !(kept && j->second.state == REACH_KNOWN)
		    && dx12_frame - j->second.frame > 600) {
			++buffer_cache_generation(j->first.vb);
			j = reaches.erase(j);
		} else
			++j;
	}
}

// What publish_resource and remember_texture came to for a resource, which a
// mod's draw asks for every texture it has: good while the stamp of what is
// known of the resource is the one taken before asking. Erasure drops the memo.
struct PublishedMemo {
	ID3D12Resource *resource;
	UINT64 stamp;
	UINT config;
	Published *entry;
	// remember_texture left its word in one of the two here, or found no
	// use for one with boring NULL
	bool remembered;
	volatile LONG64 *boring;
	LONG64 boring_word;
};
static PublishedMemo published_memos[4096];

static PublishedMemo* published_memo(ID3D12Resource *resource)
{
	return &published_memos[((UINT64)(uintptr_t)resource * 0x9e3779b97f4a7c15ull) >> 52];
}

static bool published_memo_holds(const PublishedMemo *memo, ID3D12Resource *resource, UINT64 stamp)
{
	return memo->resource == resource && memo->stamp == stamp && memo->config == config_generation;
}

static Published* publish_resource(ID3D12Resource *resource)
{
	PublishedMemo *memo = published_memo(resource);
	UINT64 stamp = Dx12TextureStamp(resource);
	Published *entry;
	Dx12ResourceInfo info;
	D3D11_TEXTURE2D_DESC desc2d;
	D3D11_RESOURCE_DIMENSION dimension;

	if (published_memo_holds(memo, resource, stamp)) {
		memo->entry->frame = dx12_frame;
		return memo->entry;
	}

	if (!Dx12GetResourceInfo(resource, &info))
		return NULL;

	entry = &published[{ resource, 0, PUBLISHED_RESOURCE }];
	entry->frame = dx12_frame;

	memo->resource = resource;
	memo->stamp = stamp;
	memo->config = config_generation;
	memo->entry = entry;
	memo->remembered = false;

	if (entry->resource && entry->serial == info.serial && !memcmp(&entry->desc, &info.desc, sizeof(info.desc))) {
		if (entry->has_data_hash == info.has_data_hash && entry->data_hash == info.data_hash
		    && entry->hash_pending == info.hash_pending && entry->config == config_generation)
			return entry;
	} else {
		release_published(entry);
		entry->resource = new_game_texture(&info, &desc2d);
		entry->serial = info.serial;
		if (info.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
			auto *texture = static_cast<ShimTexture2D*>(entry->resource);
			texture->dhash_source = resource;
			texture->dhash_serial = info.serial;
			texture->dhash_placed = info.placed || info.reserved;
		}
		entry->desc = info.desc;
	}

	entry->has_data_hash = info.has_data_hash;
	entry->data_hash = info.data_hash;
	entry->hash_pending = info.hash_pending;
	entry->config = config_generation;

	entry->resource->GetType(&dimension);
	if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
		static_cast<ShimTexture2D*>(entry->resource)->GetDesc(&desc2d);
		// Until the hash of the upload or copy it waits for comes, a
		// texture would go by that of its description alone, as if it had
		// been made empty.
		// Hash 0 matches no [TextureOverride] by hash.
		set_resource_hash(entry->resource, dimension,
			info.hash_pending && !info.has_data_hash ? 0 : Dx12PickTextureHash(&info),
			info.has_data_hash ? info.data_hash : 0, &desc2d);
	} else if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER && (info.desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
	    && info.desc.Width <= UINT_MAX) {
		set_resource_hash(entry->resource, dimension, pick_written_buffer_hash(info.desc.Width), 0, NULL);
	}
	return entry;
}

// Nearly every draw has its vertex buffer asked about, mostly the same buffers
// frame after frame, and the answer takes several lookups under locks shared
// with the threads recording. So what publish_buffer worked out is remembered
// along with the stamps of its lookups, which tell whether it would come to
// the same again.
struct BufferCacheEntry {
	// What was asked. The index buffer is 0 where there is none.
	UINT64 va, bytes, ib_va;
	UINT kind, stride, ib_bytes, ib_format;

	UINT generation, config;
	UINT64 stamp;
	UINT64 unsettled_window; // Zero is reserved for settled lookups.
	// No TextureOverride section can match the buffer
	bool boring;
	bool ib_asked, ib_found;
	bool has_hash, ib_hashed;
	// What the stamp is of
	ID3D12Resource *resource, *ib;
	UINT64 offset, span, ib_offset, ib_span;

	// Up to here is what a thread recording reads of a buffer whose stamp
	// has not changed, see buffer_is_boring: kept together for the memory
	// that has to be fetched for it
	Published *entry;
	UINT entry_version;
	VertexReach *reach;
	// What the lookups the stamp is of came to, for when it has changed:
	// the counters it is made of are shared, and the game writes
	// hundreds of other ranges every frame
	Dx12BufferHash data, ib_data;
	UINT64 serial;
};

// Written with the lock held. The threads recording read it without, to tell
// whether a draw is worth stopping for, and may put a newer stamp to it: seq is
// odd while data is being written, which whoever made it so does, and has
// changed if it was written since.
struct alignas(64) BufferCacheSlot {
	volatile LONG seq;
	// Only the first slot's cursor is used, under the draw lock.
	BYTE next_way;
	BufferCacheEntry data;
};
// In buckets of this many: with one slot each, the few percent of a frame's
// buffers that share theirs with another would be looked up for every draw
const UINT BUFFER_CACHE_WAYS = 4;
static BufferCacheSlot buffer_cache[32768];
// A word per slot made of what the slot was asked, never 0: the slots of a
// bucket that are for something else are told by these, a bucket of them to
// the cache line, without fetching the slots. Written before the slot is.
static volatile UINT64 buffer_cache_tags[ARRAYSIZE(buffer_cache)];

static UINT64 index_view_hash(UINT64 va, UINT bytes, UINT format)
{
	return va * 0x9e3779b97f4a7c15ull ^ (bytes | (UINT64(format) << 32)) * 0xff51afd7ed558ccdull;
}

// The first slot of the bucket
static BufferCacheSlot* buffer_cache_slot(BufferCacheEntry *asked, UINT64 va, UINT64 bytes, UINT kind, UINT stride,
		const D3D12_INDEX_BUFFER_VIEW *indices, UINT64 *tag)
{
	UINT64 mixed;

	asked->va = va;
	asked->bytes = bytes;
	asked->kind = kind;
	asked->stride = stride;
	if (indices) {
		asked->ib_va = indices->BufferLocation;
		asked->ib_bytes = indices->SizeInBytes;
		asked->ib_format = indices->Format;
	}
	// Views ending at the same address can have identical va ^ bytes at many offsets.
	const UINT64 shape = (bytes ^ (UINT64(stride) << 32)) * 0x9e3779b97f4a7c15ull;
	mixed = (va ^ shape ^ index_view_hash(asked->ib_va, asked->ib_bytes, asked->ib_format) ^ (UINT64(kind) << 60))
		* 0xff51afd7ed558ccdull;
	*tag = mixed | 1;
	return &buffer_cache[(mixed >> 49) & ~(UINT64)(BUFFER_CACHE_WAYS - 1)];
}

static bool same_buffer_asked(const BufferCacheEntry *a, const BufferCacheEntry *b)
{
	return a->va == b->va && a->bytes == b->bytes && a->ib_va == b->ib_va && a->kind == b->kind
		&& a->stride == b->stride && a->ib_bytes == b->ib_bytes && a->ib_format == b->ib_format;
}

// The slot of the bucket that is for what is asked, or to put it in
static BufferCacheSlot* buffer_cache_way(BufferCacheSlot *bucket, const BufferCacheEntry *asked, UINT64 tag, bool store)
{
	const volatile UINT64 *tags = &buffer_cache_tags[bucket - buffer_cache];
	UINT way;

	for (way = 0; way < BUFFER_CACHE_WAYS; way++) {
		if (tags[way] == tag && same_buffer_asked(&bucket[way].data, asked))
			return &bucket[way];
	}
	if (!store)
		return NULL;
	for (way = 0; way < BUFFER_CACHE_WAYS; way++) {
		const auto &entry = bucket[way].data;
		if (!entry.generation || entry.config != asked->config)
			break;
	}
	if (way == BUFFER_CACHE_WAYS) {
		// Interleaved inserts into several buckets must not keep replacing the same way.
		way = bucket->next_way;
		bucket->next_way = (way + 1) % BUFFER_CACHE_WAYS;
	}
	return &bucket[way];
}

static UINT64 buffer_cache_stamp(const BufferCacheEntry *cached)
{
	UINT64 stamp = Dx12FindBufferStamp(cached->va)
		+ Dx12BufferHashStamp(cached->resource, cached->offset, cached->span);
	if (cached->ib_asked) {
		stamp += Dx12FindBufferStamp(cached->ib_va);
		if (cached->ib_found)
			stamp += Dx12BufferHashStamp(cached->ib, cached->ib_offset, cached->ib_span);
	}
	return stamp;
}

// What an entry says is not for a list that copied to the buffers it went by:
// it goes by what was recorded and executed so far by all of them
static bool list_wrote(const Dx12ListBufferWrites *writes, const BufferCacheEntry *cached)
{
	return Dx12ListWroteBuffer(writes, cached->resource, cached->offset, cached->span)
	    || (cached->ib_asked && cached->ib_found && Dx12ListWroteBuffer(writes, cached->ib, cached->ib_offset, cached->ib_span));
}

static bool same_buffer_hash(bool found, const Dx12BufferHash *hash, ID3D12Resource *resource, UINT64 offset)
{
	Dx12BufferHash now = {};

	if (Dx12FindBufferHash(resource, offset, &now) != found)
		return false;
	return !found || (now.bytes == hash->bytes && now.data_hash == hash->data_hash && now.frame == hash->frame);
}

// A buffer whose contents were never hashed (written by the GPU, or too often
// to keep up with) can only match a TextureOverride section by its size and
// kind. The game makes such buffers anew every frame at addresses the cache
// above has never seen, so the sizes and kinds that matched nothing are kept
// as well: kind, size and configuration in a word.
static volatile LONG64 boring_unhashed[4096];

static volatile LONG64* boring_unhashed_slot(UINT kind, UINT64 bytes, LONG64 *word)
{
	UINT64 shape = (bytes & 0xffffffffffull) | (UINT64)kind << 40;

	*word = (LONG64)(shape | (UINT64)(config_generation & 0xfffff) << 44);
	return &boring_unhashed[(shape * 0x9e3779b97f4a7c15ull) >> 52];
}

// Without the lock
static bool uncached_buffer_is_boring(const Dx12ListBufferWrites *writes, UINT64 va, UINT64 bytes, UINT kind, bool reach_only)
{
	ID3D12Resource *resource;
	Dx12BufferHash hash;
	UINT64 offset;
	LONG64 word;
	bool own;

	if (!reach_only) {
		const auto slot = boring_unhashed_slot(kind, bytes, &word);
		if (*slot != word)
			return false;
	}
	if (!Dx12FindBuffer(va, &resource, &offset))
		return reach_only;
	if (!Dx12FindListBufferHash(writes, resource, offset, &hash, &own))
		return true;
	return reach_only && dx12_frame - hash.frame < REACH_UPLOAD_AGE;
}

// Whether the lookups an entry was made from come to the same now. Without
// the lock, and without following its pointers.
static bool buffer_as_remembered(const BufferCacheEntry *cached)
{
	ID3D12Resource *resource;
	UINT64 offset, serial;

	if (!Dx12FindBuffer(cached->va, &resource, &offset, &serial) || serial != cached->serial
	    || resource != cached->resource || offset != cached->offset)
		return false;
	if (!same_buffer_hash(cached->has_hash, &cached->data, cached->resource, cached->offset))
		return false;
	if (cached->ib_asked) {
		if (Dx12FindBuffer(cached->ib_va, &resource, &offset) != cached->ib_found)
			return false;
		if (cached->ib_found) {
			if (resource != cached->ib || offset != cached->ib_offset)
				return false;
			if (!same_buffer_hash(cached->ib_hashed, &cached->ib_data, cached->ib, cached->ib_offset))
				return false;
		}
	}
	return true;
}

// The stamp is only good for lookups made after it was taken, so they are
// made once more
static void remember_buffer(BufferCacheEntry *cached, bool has_hash, const Dx12BufferHash *data, const ReachLookup *lookup)
{
	cached->generation = 0;
	cached->stamp = buffer_cache_stamp(cached);

	cached->has_hash = has_hash;
	cached->data = has_hash ? *data : Dx12BufferHash();
	cached->ib_hashed = lookup->ib_hashed;
	cached->ib_data = lookup->ib_hashed ? lookup->ib_upload : Dx12BufferHash();
	if (!buffer_as_remembered(cached))
		return;

	cached->generation = buffer_cache_generation(cached->resource) + 1;
}

static Published* look_up_buffer(UINT64 va, UINT64 bytes, UINT kind, UINT stride, const D3D12_INDEX_BUFFER_VIEW *indices);

// stride and indices are for a vertex buffer
static Published* publish_buffer(UINT64 va, UINT64 bytes, UINT kind, UINT stride, const D3D12_INDEX_BUFFER_VIEW *indices,
		bool *cache_hit = nullptr)
{
	// Only what is asked is filled in, the rest of it is not looked at
	// here: a mod's draw comes by for each of its buffers
	BufferCacheEntry *cached, asked;
	BufferCacheSlot *slot;
	UINT64 tag;

	asked.ib_va = 0;
	asked.ib_bytes = 0;
	asked.ib_format = 0;
	auto bucket = buffer_cache_slot(&asked, va, bytes, kind, stride, indices, &tag);
	slot = buffer_cache_way(bucket, &asked, tag, false);
	cached = slot ? &slot->data : NULL;

	// In this order: the pointers are only good with the generation
	if (cached && cached->config == config_generation && cached->generation
	    && (!cached->unsettled_window || cached->unsettled_window == reach_window())
	    && cached->generation == buffer_cache_generation(cached->resource) + 1
	    && cached->entry->version == cached->entry_version && !list_wrote(scope_writes(), cached)
	    && buffer_cache_stamp(cached) == cached->stamp) {
		if (cache_hit)
			*cache_hit = true;
		stats.buffers_remembered++;
		cached->entry->frame = dx12_frame;
		if (cached->reach)
			cached->reach->frame = dx12_frame;
		return cached->entry;
	}
	return look_up_buffer(va, bytes, kind, stride, indices);
}

// The report's line for a buffer worked out again, as the draws of a mod that
// matched it are not modded while the hash is another: what differs from the
// last time, which before is a copy of the entry as it was
static void note_republish(ID3D12Resource *resource, UINT64 offset, UINT kind, UINT stride, const Published *before,
		const Published *entry, const ReachLookup *lookup, const D3D12_INDEX_BUFFER_VIEW *indices)
{
	static const char *names[] = { "Resource", "Vertex buffer", "Index buffer", "Skinned buffer" };
	bool matched_before = G->mTextureOverrideMap.count(before->hash) != 0;
	bool matched_now = G->mTextureOverrideMap.count(entry->hash) != 0;
	char text[1024], part[256], range[192];

	if (!matched_before && !matched_now)
		return;
	stats.republished++;
	if (stats.republished > 100) {
		stats.republished_unnoted++;
		return;
	}

	_snprintf_s(text, _TRUNCATE, "%s %p+%llu worked out again after %u frames, hash %08x%s -> %08x%s:",
		names[kind < ARRAYSIZE(names) ? kind : 0], resource, offset, dx12_frame - before->version_frame,
		before->hash, matched_before ? " (matched)" : "", entry->hash, matched_now ? " (matched)" : "");

	if (before->bytes != entry->bytes) {
		_snprintf_s(part, _TRUNCATE, " the view is %llu bytes, was %llu;", entry->bytes, before->bytes);
		strncat_s(text, part, _TRUNCATE);
	}
	if (before->has_data_hash != entry->has_data_hash || before->data_hash != entry->data_hash) {
		Dx12DescribeBufferRange(resource, offset, range, sizeof(range));
		if (!entry->has_data_hash)
			_snprintf_s(part, _TRUNCATE, " its data has no hash now (%s);", range);
		else if (!before->has_data_hash)
			_snprintf_s(part, _TRUNCATE, " its data has a hash again (%s);", range);
		else
			_snprintf_s(part, _TRUNCATE, " its data was %08x (%s);", before->data_hash, range);
		strncat_s(text, part, _TRUNCATE);
	}
	if (before->reach_bytes != entry->reach_bytes || before->reach_hash != entry->reach_hash) {
		if (entry->reach_bytes) {
			_snprintf_s(part, _TRUNCATE, " the index buffer reaches %llu bytes, %llu before;", entry->reach_bytes, before->reach_bytes);
		} else if (!entry->has_data_hash) {
			_snprintf_s(part, _TRUNCATE, " so the index buffer's reach was not asked for;");
		} else if (!indices) {
			_snprintf_s(part, _TRUNCATE, " drawn without an index buffer;");
		} else if (!lookup->ib_asked) {
			_snprintf_s(part, _TRUNCATE, " no reach is worked out for an index buffer view of %u bytes and format %d with vertices of %u bytes;",
				indices->SizeInBytes, indices->Format, stride);
		} else if (!lookup->ib_found) {
			_snprintf_s(part, _TRUNCATE, " the index buffer at %llx is not a known buffer;", indices->BufferLocation);
		} else if (!lookup->ib_hashed) {
			Dx12DescribeBufferRange(lookup->ib, lookup->ib_offset, range, sizeof(range));
			_snprintf_s(part, _TRUNCATE, " the index buffer %p+%llu has no hash (%s);", lookup->ib, lookup->ib_offset, range);
		} else if (!lookup->settled) {
			_snprintf_s(part, _TRUNCATE, " the index buffer's reach is being worked out or waits its turn;");
		} else if (lookup->reach && lookup->reach->state == REACH_FAILED) {
			_snprintf_s(part, _TRUNCATE, " working out the index buffer's reach failed;");
		} else {
			_snprintf_s(part, _TRUNCATE, " the index buffer's reach is not known;");
		}
		strncat_s(text, part, _TRUNCATE);
	}
	if (before->config != entry->config)
		strncat_s(text, " the configuration was loaded again;", _TRUNCATE);

	text[strlen(text) - 1] = '\n';
	Dx12DumpNote("%s", text);
}

static Published* look_up_buffer(UINT64 va, UINT64 bytes, UINT kind, UINT stride, const D3D12_INDEX_BUFFER_VIEW *indices)
{
	D3D12_RESOURCE_DESC desc = {};
	const Dx12BufferHash *reach = NULL;
	Dx12BufferHash data = {};
	ReachLookup lookup = {};
	BufferCacheEntry asked = {};
	BufferCacheSlot *bucket, *slot;
	ID3D12Resource *resource;
	Published *entry, before;
	UINT64 offset, tag;
	uint32_t hash;
	bool has_hash, own, remember;
	LONG64 word;

	bucket = buffer_cache_slot(&asked, va, bytes, kind, stride, indices, &tag);
	stats.buffers_looked_up++;

	if (!Dx12FindBuffer(va, &resource, &offset, &asked.serial)) {
		stats.lookups_missing++;
		return NULL;
	}
	has_hash = Dx12FindListBufferHash(scope_writes(), resource, offset, &data, &own);
	lookup.settled = true;
	if (has_hash && indices) {
		const UINT64 window = reach_window();
		reach = vertex_reach(resource, offset, bytes, stride, &data, indices, &lookup);
		if (!lookup.settled)
			asked.unsettled_window = window;
	}
	// What the list's own copies decided is not what the others' draws go by
	remember = !own && !lookup.ib_own && (lookup.settled || asked.unsettled_window);

	entry = &published[{ resource, offset, kind }];
	entry->frame = dx12_frame;
	before = *entry;

	if (remember) {
		asked.resource = resource;
		asked.offset = offset;
		asked.span = has_hash ? data.bytes : 1;
		asked.ib_asked = lookup.ib_asked;
		asked.ib_found = lookup.ib_found;
		asked.ib = lookup.ib;
		asked.ib_offset = lookup.ib_offset;
		asked.ib_span = lookup.ib_hashed ? lookup.ib_upload.bytes : 1;
		asked.reach = lookup.reach;
		asked.entry = entry;
		asked.config = config_generation;
	}

	if (entry->resource && entry->bytes == bytes && entry->serial == asked.serial) {
		if (entry->has_data_hash == has_hash && entry->data_hash == data.data_hash && entry->config == config_generation
		    && entry->reach_bytes == (reach ? reach->bytes : 0) && entry->reach_hash == (reach ? reach->data_hash : 0)) {
			if (!lookup.settled)
				stats.lookups_unsettled++;
			if (remember) {
				asked.entry_version = entry->version;
				remember_buffer(&asked, has_hash, &data, &lookup);
				if (asked.generation) {
					asked.boring = TextureOverrideCandidatesEmpty(entry->resource);
					if (asked.boring && !has_hash) {
						auto unhashed_slot = boring_unhashed_slot(kind, bytes, &word);
						InterlockedExchange64(unhashed_slot, word);
					}
				} else
					stats.lookups_unstamped++;
				// What could not be remembered still replaces
				// what was, which no longer goes
				slot = buffer_cache_way(bucket, &asked, tag, asked.generation != 0);
				if (slot) {
					LONG seq;

					// A thread recording may be putting a newer
					// stamp to what the slot had
					for (;;) {
						seq = slot->seq;
						if (!(seq & 1) && InterlockedCompareExchange(&slot->seq, seq + 1, seq) == seq)
							break;
						YieldProcessor();
					}
					InterlockedExchange64((volatile LONG64*)&buffer_cache_tags[slot - buffer_cache], (LONG64)tag);
					slot->data = asked;
					InterlockedExchange(&slot->seq, seq + 2);
				}
			}
			return entry;
		}
	} else {
		release_published(entry);
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = bytes;
		entry->resource = new_game_buffer(&desc, bytes,
			kind == PUBLISHED_INDEX_BUFFER ? D3D11_BIND_INDEX_BUFFER : D3D11_BIND_VERTEX_BUFFER);
		ShimResourceOf(entry->resource)->game_va = va;
		entry->serial = asked.serial;
		if (kind == PUBLISHED_VERTEX_BUFFER || kind == PUBLISHED_SKIN_BUFFER)
			static_cast<ShimBuffer*>(entry->resource)->game_identity = { asked.serial, offset };
		entry->bytes = bytes;
	}

	entry->has_data_hash = has_hash;
	entry->data_hash = data.data_hash;
	entry->reach_bytes = reach ? reach->bytes : 0;
	entry->reach_hash = reach ? reach->data_hash : 0;
	entry->config = config_generation;
	entry->version++;
	stats.lookups_new++;

	// Without a hash for the data there is nothing a mod could have
	// matched under D3D11 either
	hash = has_hash ? pick_buffer_hash(&data, reach, kind) : 0;
	set_resource_hash(entry->resource, D3D11_RESOURCE_DIMENSION_BUFFER, hash, data.data_hash, NULL);
	if (kind != PUBLISHED_INDEX_BUFFER && G->mTextureOverrideMap.count(hash)) {
		stats.vertex_buffers_matched++;
		Dx12DumpNote("Vertex buffer %p+%llu matches the TextureOverride sections of hash %08x\n", resource, offset, hash);
	}
	entry->hash = hash;
	entry->unaliased_hash = hash;
	entry->version_frame = dx12_frame;
	if (G->dx12_dump_hashes && before.resource)
		note_republish(resource, offset, kind, stride, &before, entry, &lookup, indices);
	return entry;
}

// The textures no TextureOverride section can match, for the threads recording
// to find without the lock: a word per texture made of everything the answer
// came of, which is the resource at the address, its contents and the
// configuration. In pairs, for the textures that would share a slot.
static volatile LONG64 boring_textures[8192];

static volatile LONG64* boring_texture_slot(ID3D12Resource *resource, const Dx12ResourceInfo *info, LONG64 *word)
{
	struct {
		ID3D12Resource *resource;
		UINT config;
		UINT cube;
	} key = { resource, config_generation, info->cube };
	uint32_t shape = crc32c_hw(crc32c_hw(0, &info->desc, sizeof(info->desc)), &key, sizeof(key));

	// Never what an empty slot has
	*word = (LONG64)((UINT64)shape << 32 | (info->has_data_hash ? info->data_hash : 0) | 1ull << 63);
	if (!info->has_data_hash)
		*word ^= 1ll << 62;
	return &boring_textures[(((UINT64)(uintptr_t)resource * 0x9e3779b97f4a7c15ull) >> 51) & ~1ull];
}

// Nearly every draw asks about a texture, and what is known of one is behind a
// lock: so what texture_is_boring came to is kept by the address alone, in a
// word made of the address, the configuration and the stamp of what is known
// of the resource there, which is not the same word once any of them changed.
static volatile LONG64 boring_texture_addresses[8192];

// Without the lock
static bool texture_is_boring(ID3D12Resource *resource)
{
	UINT64 stamp = Dx12TextureStamp(resource);
	UINT64 mixed = ((UINT64)(uintptr_t)resource ^ (stamp * 0x9e3779b97f4a7c15ull) ^ ((UINT64)config_generation << 44))
		* 0xff51afd7ed558ccdull;
	// Never what an empty slot has
	LONG64 remembered = (LONG64)((mixed ^ (mixed >> 29)) | 1);
	volatile LONG64 *address = &boring_texture_addresses[((UINT64)(uintptr_t)resource * 0x9e3779b97f4a7c15ull) >> 51];
	volatile LONG64 *slot;
	Dx12ResourceInfo info;
	LONG64 word;

	if (*address == remembered)
		return true;

	// The engine is not shown what is not known, see publish_resource
	if (Dx12GetResourceInfo(resource, &info)) {
		slot = boring_texture_slot(resource, &info, &word);
		if (slot[0] != word && slot[1] != word)
			return false;
	}
	InterlockedExchange64(address, remembered);
	return true;
}

// entry is what publish_resource returned for the resource
static void remember_texture(ID3D12Resource *resource, const Published *entry)
{
	static UINT next;
	PublishedMemo *memo = published_memo(resource);
	bool known = memo->entry == entry && published_memo_holds(memo, resource, Dx12TextureStamp(resource));
	volatile LONG64 *slot;
	Dx12ResourceInfo info;
	LONG64 word;

	// The word may have made way for another texture's since
	if (known && memo->remembered && (!memo->boring || memo->boring[0] == memo->boring_word || memo->boring[1] == memo->boring_word))
		return;

	// Only if the entry is of the resource as it is by now
	if (!Dx12GetResourceInfo(resource, &info) || memcmp(&entry->desc, &info.desc, sizeof(info.desc))
	    || entry->has_data_hash != info.has_data_hash || entry->data_hash != info.data_hash || entry->hash_pending != info.hash_pending
	    || entry->config != config_generation)
		return;

	// One whose hash is pending matches nothing by hash, unlike the
	// textures of no data hash it would share the word with. The memo is
	// left once the hash comes, which changes the stamp.
	if (info.hash_pending && !info.has_data_hash) {
		if (known) {
			memo->remembered = true;
			memo->boring = NULL;
		}
		return;
	}

	slot = boring_texture_slot(resource, &info, &word);
	if (known) {
		memo->remembered = true;
		memo->boring = slot;
		memo->boring_word = word;
	}
	if (slot[0] == word || slot[1] == word)
		return;
	if (TextureOverrideCandidatesEmpty(entry->resource))
		InterlockedExchange64(&slot[next++ & 1], word);
	else if (known)
		memo->boring = NULL;
}

// A constant buffer is bound by address and the game hands out a new address
// every time it fills one in, so these are not kept per resource: there is
// one object per stage, register and size, which is moved to where the buffer
// of the draw in the scope is.
//
// Under D3D11 such a buffer is created without contents, which leaves the
// description to be hashed. D3D12 knows nothing of that, but a renderer has
// few ways of creating its constant buffers.
struct PublishedConstants {
	ShimBuffer *buffer;
	UINT config;
	bool matched;
	// No TextureOverride section can match it
	bool boring;
};
static std::unordered_map<UINT64, PublishedConstants> published_constants;

// The ones that are boring, for the threads recording to find without the
// lock: stage, register, size and the configuration that goes for in a word
static volatile LONG64 boring_constants[256];

static volatile LONG64* boring_constants_slot(Dx12ShaderStage stage, UINT slot, UINT bytes, LONG64 *word)
{
	*word = (LONG64)((UINT64)bytes | (UINT64)slot << 32 | (UINT64)stage << 40 | (UINT64)(config_generation & 0xfffff) << 44);
	return &boring_constants[(((UINT64)bytes | (UINT64)slot << 32 | (UINT64)stage << 40) * 0x9e3779b97f4a7c15ull) >> 56];
}

static D3D11_BUFFER_DESC constant_buffer_desc(UINT bytes)
{
	return { (bytes + 15) & ~15u, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE };
}

static uint32_t constant_buffer_hash(UINT bytes)
{
	const auto desc = constant_buffer_desc(bytes);
	return crc32c_hw(0, &desc, sizeof(desc));
}

static uint32_t pick_constant_buffer_hash(UINT bytes);

static PublishedConstants* publish_constants(Dx12ShaderStage stage, UINT slot, UINT bytes)
{
	PublishedConstants *entry = &published_constants[(UINT64)stage << 40 | (UINT64)slot << 32 | bytes];
	D3D12_RESOURCE_DESC desc = {};
	LONG64 word;

	if (!entry->buffer) {
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = bytes;
		const auto logical = constant_buffer_desc(bytes);
		entry->buffer = static_cast<ShimBuffer*>(new_game_buffer(&desc, logical.ByteWidth, logical.BindFlags));
		entry->buffer->mDesc = logical;
	}

	if (entry->config != config_generation) {
		uint32_t hash = pick_constant_buffer_hash(bytes);

		entry->config = config_generation;
		entry->matched = !!G->mTextureOverrideMap.count(hash);
		set_resource_hash(entry->buffer, D3D11_RESOURCE_DIMENSION_BUFFER, hash, 0, NULL);
		entry->boring = TextureOverrideCandidatesEmpty(entry->buffer);
	}
	if (entry->boring) {
		auto cached = boring_constants_slot(stage, slot, bytes, &word);
		if (*cached != word)
			InterlockedExchange64(cached, word);
	}
	return entry;
}

static uint32_t pick_constant_buffer_hash(UINT bytes)
{
	uint32_t hash, pooled;
	UINT bucket = 16;

	// Unreal Engine takes its uniform buffers from pools of sizes that
	// are powers of two
	while (bucket < bytes)
		bucket *= 2;
	pooled = constant_buffer_hash(bucket);
	if (G->mTextureOverrideMap.count(pooled))
		return pooled;

	hash = constant_buffer_hash(bytes);
	return G->mTextureOverrideMap.count(hash) ? hash : pooled;
}

template <class View>
static View* new_game_view(Published *entry)
{
	View *view = new View();

	// No descriptor: there is nothing of ours to describe
	view->v.heap_type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	view->v.resource11 = entry->resource;
	view->v.resource11->AddRef();
	view->v.resource = ShimResourceOf(entry->resource);
	view->mDesc = {};
	return view;
}

static void forget_unused_published()
{
	for (auto i = published.begin(); i != published.end();) {
		if (dx12_frame - i->second.frame > 600) {
			if (i->first.kind == PUBLISHED_RESOURCE) {
				auto *memo = published_memo(i->first.resource);
				if (memo->entry == &i->second)
					*memo = {};
			} else if (i->first.kind != PUBLISHED_WRITTEN_RANGE) {
				++buffer_cache_generation(i->first.resource);
			}
			release_published(&i->second);
			i = published.erase(i);
		} else {
			++i;
		}
	}
}

// -----------------------------------------------------------------------------
// Scope

struct ChangedParameter {
	UINT parameter;
	D3D12_ROOT_PARAMETER_TYPE type;
	// Tables: where the copy with the mod's descriptors is
	UINT size;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu;
	D3D12_GPU_DESCRIPTOR_HANDLE gpu;
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> shadow;
	UINT modified = 0;

	D3D12_CPU_DESCRIPTOR_HANDLE Descriptor(UINT offset, UINT increment)
	{
		if (shadow && offset < 32)
			modified |= 1u << offset;
		return {(shadow ? shadow->GetCPUDescriptorHandleForHeapStart() : cpu).ptr + SIZE_T(offset) * increment};
	}
};

// A dispatch of the game that skins a mesh, which the engine is shown as the
// draw a D3D11 renderer would have skinned it with. See "Skinning done by a
// compute shader".
struct SkinDispatch {
	// Where the views of the vertices, their bone weights and the skinned
	// vertices start
	UINT64 source_va, weights_va, output_va;
	ID3D12Resource *output;
	UINT count, stride, weight_stride;
	// Of the vertex count, if that is a root constant. -1 otherwise.
	int constants_parameter;
};

// Where a D3D11 renderer has the bone weights bound for the draw that skins
const UINT SKIN_BLEND_SLOT = 2;
static const UINT skin_input_slots[] = { 0, SKIN_BLEND_SLOT };

static constexpr UINT SCOPE_PIXEL_SRVS = std::extent_v<decltype(Dx12RootSignatureInfo::pixel_srvs)>;

struct SkinIndexDraw {
	const TextureOverride *index_override;
	D3D12_GPU_VIRTUAL_ADDRESS index_buffer;
	DXGI_FORMAT format;
	UINT count, instances, start;
	INT base_vertex;
	UINT start_instance;

	bool operator==(const SkinIndexDraw &) const = default;
};

struct Dx12DrawScope {
	MarkingMode marking;
	Dx12GraphicsCommandList *list;
	bool compute;
	UINT primed_vbs;
	bool primed_ib;
	struct Targets {
		Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtvs[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT];
		Microsoft::WRL::ComPtr<ID3D11DepthStencilView> dsv;
	};
	std::optional<Targets> targets;
	bool confirm_skin;
	UINT64 rejected_skin_output;
	bool skin_vb0_replaced;
	bool skin_vb0_for_game;
	bool skin_uv_applied;
	bool skin_draw_submitted;
	std::vector<SkinIndexDraw> deferred_skin_draws;
	std::vector<SkinIndexDraw> submitted_skin_draws;
	std::vector<SkinBindingSource> skin_draw_bindings;
	enum class GameList { Inactive, Active, Failed } game_list;
	// Set for a dispatch that skins: compute as far as the list goes, a
	// draw as far as the engine does
	const SkinDispatch *skin;
	Dx12SkinCapture skin_capture;
	bool skip_skin_position;
	bool checked_skin_position;
	bool skin_draw_requested;
	bool requested_texcoord;
	const TextureOverride *lod_override;
	const LodMesh *lod_mesh;
	LodObservation lod_skin;
	const TextureOverride *texcoord_override;
	std::optional<SkinMesh> skin_mesh;
	std::optional<SkinTexcoord> skin_texcoord;
	bool unknown_skin;
	UINT64 pending_skin;
	UINT64 *skin_predicate;
	struct SkinInput {
		Dx12DescriptorSlot view;
		UINT16 stride;
	};
	SkinInput skin_inputs[3];
	UINT skin_inputs_read;
	std::optional<Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>> bone_rows;
	const TextureOverride *skin_draw_override;
	bool direct_skin_draw;
	uint32_t learned_skin_hash;
	bool running_inferred_skin_override;
	bool checking_native_skin_weights;
	UINT inferred_skin_slots;
	UINT native_skin_writes;
	std::map<float *, float> inferred_skin_variables;
	// What a mod last skinned its vertices for it with, to the buffer of
	// ours: its vertex buffers in slots 0 and SKIN_BLEND_SLOT
	bool mod_skinned;
	ID3D11Buffer *skinned_vbs[2];
	UINT skinned_offsets[2];
	// Of the list, which do not change while the scope is open. The root
	// signature is NULL if the game's is not known.
	const Dx12PipelineInfo *pipeline;
	const Dx12RootSignatureInfo *signature;
	UINT pixel_srvs_located;
	const Dx12DescriptorSlot *pixel_srvs[SCOPE_PIXEL_SRVS];
	UINT material_srvs_checked;
	struct {
		ID3D12Resource *resource;
		UINT16 format;
		UINT8 dimension;
	} material_srvs[SCOPE_PIXEL_SRVS];
	// The shaders the next draw runs with: the game's, but for the stages
	// a mod has given its own for a draw of its own, see apply_pipeline.
	// Those are made up of the mod's ShimShader for the draw.
	const Dx12ShaderInfo *shaders[DX12_STAGE_COUNT];
	Dx12ShaderInfo mod_shaders[DX12_STAGE_COUNT];
	// Bit per stage of those that is the mod's
	UINT custom_stages;
	// Bit per stage of those that is a DXIL ShaderRegex patch of the game's,
	// and the SRVs but IniParams that each patch added
	UINT patched_stages;
	bool pixel_patch_only;
	UINT64 patched_srvs[DX12_STAGE_COUNT][2];
	TextureSlots bound_srvs[DX12_STAGE_COUNT];
	const char *fallback;
	// A mod's shaders could not be given to the draw being applied
	bool custom_failed;
	// The game's root signature extended for the registers of those that it
	// has nothing for, which the pipeline of the draw being applied was
	// made with: signature NULL if it was made with the game's. And the
	// extended one set on the list, NULL while the game's is.
	Dx12ExtendedSignature extension;
	ID3D12RootSignature *root_signature;

	// What has been changed on the list and is to be put back
	UINT vbs_changed;
	D3D12_INDEX_BUFFER_VIEW index_replacement;
	bool rejected_indices;
	bool mod_draw_submitted;
	bool topology_changed;
	bool blend_factor_changed;
	bool stencil_ref_changed;
	bool blend_overridden;
	bool stencil_ref_overridden;
	// The game's pipeline made again with the input layout or the shaders
	// of a mod, if that is what the list has set, see apply_pipeline
	ID3D12PipelineState *variant;
	std::optional<bool> depth_write_override;
	// What the engine was given for the input layout of the game's
	// pipeline, once it asked (Dx12PublishInputLayout). Not referenced.
	ID3D11InputLayout *game_layout;
	std::vector<ChangedParameter> parameters;
	// A heap of ours is set on the list in place of the game's view heap
	// (see side_heap), with a copy of every table the game had set. The
	// copies are kept while the scope is open: a table a mod changes for a
	// draw is set back to its copy for the next, and the game's heap comes
	// back when the scope closes or the game's own draw is made.
	bool heaps_changed;
	// Set once trying to switch to the side heap failed in this scope
	bool side_impossible;
	D3D12_GPU_DESCRIPTOR_HANDLE side_base[DX12_MAX_ROOT_ARGUMENTS];
	// How many descriptors each of those copies has: as many as the shaders
	// of the draw it was made for read, see grow_side_tables
	UINT side_size[DX12_MAX_ROOT_ARGUMENTS];
};

static Dx12DrawScope *scope;
thread_local bool dx12_skin_variable_tracking;

std::optional<ID3D12Resource*> Dx12SkinTexture(Dx12GraphicsCommandList *list, UINT parameter, UINT offset, CustomResource *source,
		D3D12_SHADER_RESOURCE_VIEW_DESC &view, Dx12SkinPixelTable &table)
{
	if (!dx12_shim || dx12_shim->device != list->mDevice->mOrig)
		return std::nullopt;
	Dx12SkinPixelTable active;
	if (scope && scope->list == list) {
		auto it = std::ranges::find(scope->parameters, parameter, &ChangedParameter::parameter);
		if (it != scope->parameters.end()) {
			if (!it->shadow || offset >= it->size || offset >= 32 || (it->modified & (1u << offset)))
				return std::nullopt;
			active = {it->shadow, it->gpu};
		}
	}
	if (!source) {
		table = std::move(active);
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		view.Texture2D.MipLevels = 1;
		return nullptr;
	}
	auto *device = dx12_shim->shim_device;
	if (!source->filename.empty())
		source->Substantiate(device, D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_FLAG(0));
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
	if (!source->resource || source->is_null || FAILED(device->CreateShaderResourceView(source->resource, nullptr, &srv)))
		return std::nullopt;
	const auto *binding = ShimViewOf(srv.Get());
	if (!binding || binding->desc12.srv.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
			!Dx12ShimUseOnGameList(binding->resource, list))
		return std::nullopt;
	table = std::move(active);
	view = binding->desc12.srv;
	return binding->resource->resource;
}

void Dx12NoteSkinVariableWrite(float *value)
{
	if (scope->running_inferred_skin_override && !scope->checking_native_skin_weights)
		scope->inferred_skin_variables.try_emplace(value, *value);
	else
		scope->inferred_skin_variables.erase(value);
}

void Dx12NoteSkinBinding(bool index, const TextureOverride *override, const ResourceCopyOperation *binding)
{
	if (scope && scope->confirm_skin) {
		auto &state = *dx12_shim->shim_context->mState;
		(index ? state.skin_ib : state.skin_uv) = { override, binding };
	}
}

const TextureOverride *Dx12SetSkinDrawOverride(const TextureOverride *override)
{
	return scope && scope->skin ? std::exchange(scope->skin_draw_override, override) : nullptr;
}

bool Dx12InSkinDispatch()
{
	return scope && scope->skin;
}

void Dx12CheckSkinPosition()
{
	if (scope && !scope->compute && !dx12_shim->shim_context->mState->vbs[0])
		scope->checked_skin_position = true;
}

void Dx12SkipSkinPosition(const TextureOverride *override)
{
	if (scope->skin_capture.original_position && override->desktop_hash == scope->skin_capture.original_position &&
			standalone_skin_skips.contains(scope->skin_capture.original_position))
		scope->skip_skin_position = true;
}

Dx12InferredSkinOverride::Dx12InferredSkinOverride(UINT slot, const TextureOverride *override)
{
	matched = slot == 0 && scope && scope->learned_skin_hash && override->desktop_hash == scope->learned_skin_hash;
	if (matched)
		was_inferred = std::exchange(scope->running_inferred_skin_override, true);
}

Dx12InferredSkinOverride::~Dx12InferredSkinOverride()
{
	if (matched)
		scope->running_inferred_skin_override = was_inferred;
}

bool Dx12InferredSkinOverride::Skip() const
{
	return matched && (scope->checking_native_skin_weights || scope->direct_skin_draw);
}

void Dx12NoteSkinVertexWrite(UINT slot, bool was_unbound)
{
	if (slot != 0 && slot != SKIN_BLEND_SLOT)
		return;
	if (!scope || !scope->learned_skin_hash)
		return;

	const UINT bit = 1u << slot;
	if (scope->checking_native_skin_weights)
		scope->native_skin_writes |= bit;
	else if (scope->running_inferred_skin_override && (was_unbound || (scope->inferred_skin_slots & bit)))
		scope->inferred_skin_slots |= bit;
	else
		scope->inferred_skin_slots &= ~bit;
}

bool Dx12SkinCheckNeedsNativeWeights(UINT slot)
{
	return slot == SKIN_BLEND_SLOT && scope && (scope->inferred_skin_slots & (1u << SKIN_BLEND_SLOT))
		&& dx12_shim->shim_context->mState->vbs[SKIN_BLEND_SLOT] && !scope->checking_native_skin_weights;
}

Dx12NativeSkinWeightCheck::Dx12NativeSkinWeightCheck(UINT slot)
{
	if (!Dx12SkinCheckNeedsNativeWeights(slot))
		return;

	// A synthetic vb0 match can write the weights before their real check.
	// Expose the game's inputs at that check without moving either command list.
	auto &state = *dx12_shim->shim_context->mState;
	for (unsigned i = 0; i < ARRAYSIZE(saved); ++i) {
		const UINT input = skin_input_slots[i];
		if (scope->inferred_skin_slots & (1u << input)) {
			saved[i] = { std::exchange(state.vbs[input], nullptr),
				std::exchange(state.vb_strides[input], 0), std::exchange(state.vb_offsets[input], 0) };
		}
	}
	scope->checking_native_skin_weights = true;
	scope->native_skin_writes = 0;
}

Dx12NativeSkinWeightCheck::~Dx12NativeSkinWeightCheck()
{
	if (!Active())
		return;

	scope->checking_native_skin_weights = false;
	auto &state = *dx12_shim->shim_context->mState;
	for (unsigned i = 0; i < ARRAYSIZE(saved); ++i) {
		const UINT input = skin_input_slots[i];
		const UINT bit = 1u << input;
		if (!(scope->inferred_skin_slots & bit))
			continue;
		if (scope->direct_skin_draw || (scope->native_skin_writes & bit)) {
			scope->inferred_skin_slots &= ~bit;
			if (saved[i].buffer)
				saved[i].buffer->Release();
		} else {
			state.vbs[input] = saved[i].buffer;
			state.vb_strides[input] = saved[i].stride;
			state.vb_offsets[input] = saved[i].offset;
		}
	}
}

static const Dx12ListBufferWrites* scope_writes()
{
	return scope ? &scope->list->mBufferWrites : NULL;
}

static void log_once(bool *reported, const char *message)
{
	if (*reported)
		return;
	*reported = true;
	Dx12DumpNote("*** %s\n", message);
}

// What follows also answers for a draw of a Vulkan game (vk/VkDrawPath),
// which has no scope here: the engine and the shim context do not know the
// difference.
Dx12GraphicsCommandList *Dx12ScopeCommandList()
{
	return scope ? scope->list : nullptr;
}

bool Dx12InDrawScope()
{
	return scope || VkInDrawScope();
}

bool Dx12ScopeHasShader(Dx12ShaderStage stage)
{
	if (!scope)
		return VkScopeHasShader(stage);
	return !!scope->pipeline->shaders[stage];
}

void Dx12ScopeUnsupported(const char *what)
{
	static std::unordered_set<std::string> reported;

	if (reported.insert(what).second)
		Dx12DumpNote("*** A mod tried %s for a draw or dispatch of the game, which is not possible on D3D12 yet. Ignored.\n", what);
}

void Dx12SamplerBindingIgnored(const wchar_t *ini_line)
{
	static std::atomic<bool> reported;

	if (!reported.exchange(true))
		Dx12DumpNote("*** A mod binds a sampler (%S) that this draw cannot replace yet. Ignored.\n", ini_line);
}

struct WrittenView {
	UINT64 offset = 0;
	UINT bytes = 0;

	static WrittenView From(const Dx12DescriptorSlot &view, UINT stride = 0)
	{
		if (!view.resource || view.kind != DX12_VIEW_UAV || view.dimension != D3D12_UAV_DIMENSION_BUFFER ||
				!view.size || (!stride && view.format == DXGI_FORMAT_R32_TYPELESS))
			return {};
		if (!stride)
			stride = dxgi_format_size((DXGI_FORMAT)view.format);
		if (!stride || view.size > UINT_MAX / stride || view.offset > UINT64_MAX / stride - view.size)
			return {};
		return {view.offset * stride, view.size * stride};
	}
};

static void invalidate_ranges(ID3D12Resource *resource, WrittenView view, UINT64 preserved_scope, Published *reused = nullptr)
{
	auto found = written_ranges.find(resource);
	if (found == written_ranges.end())
		return;
	auto &ranges = found->second;
	auto it = ranges.lower_bound(view.offset);
	if (it != ranges.begin()) {
		auto prev = std::prev(it);
		if (prev->first + prev->second->bytes > view.offset)
			it = prev;
	}
	while (it != ranges.end() && (!view.bytes || it->first < view.offset + view.bytes)) {
		if (it->second == reused || it->second->standin_scope == preserved_scope) {
			++it;
		} else {
			release_standin(it->second);
			it = ranges.erase(it);
		}
	}
	if (ranges.empty())
		written_ranges.erase(found);
}

struct PendingStandin {
	Published *entry;
	ID3D12Resource *resource;
	WrittenView view;
	UINT64 address;
};
static std::vector<PendingStandin> standins_pending;
// Counts the scopes opened, to tell whether a mod wrote in the current one
static UINT64 scope_serial;

void Dx12ScopeDispatched(bool recorded)
{
	for (auto [entry, resource, view, address] : standins_pending) {
		const bool valid = recorded && std::ranges::none_of(standins_pending, [&](const PendingStandin &other) {
			return other.resource == resource && other.entry != entry &&
				view.offset < other.view.offset + other.view.bytes && other.view.offset < view.offset + view.bytes;
		});
		invalidate_ranges(resource, view, 0, valid ? entry : nullptr);
		if (entry->bytes)
			published.at({resource, 0, PUBLISHED_RESOURCE}).standin_valid = false;
		if (!valid) {
			if (entry->bytes)
				release_standin(entry);
			continue;
		}
		if (entry->bytes)
			written_ranges[resource].emplace(view.offset, entry);
		const UINT bit = skin_filter_bit(UINT64(resource));
		InterlockedOr64(&written_filter[bit >> 6], 1ll << (bit & 63));
		entry->standin_valid = true;
		entry->standin_drawn = false;
		entry->standin_frame = G->frame_no;
		entry->standin_scope = scope_serial;
		if (scope->list->mRays.TracksCommands() && dx12_track_ray_meshes && scope->compute && !scope->list->mBundle &&
				!scope->list->mRays.predicated && view.bytes % 24 == 0) {
			auto &writes = scope->list->mRays.written_deltas;
			const Dx12Ray::BufferSpan span{{entry->standin_serial, address}, view.bytes};
			if (writes.size() < 4096 || writes.contains(span))
				writes[span] = {scope_serial, Dx12ShimPendingFence()};
		}
	}
	standins_pending.clear();
	stats.mod_dispatches += recorded;
}

static bool skin_output_at(UINT64 va);
static ID3D11Buffer *skin_blend_for_draw(UINT *stride);
static UINT64 skin_output_bytes(UINT64 va);
static void alias_skin_vertices(Published *vertices, const SkinDispatch *skin);

bool Dx12ScopeRegionHash(ID3D11Buffer *buffer, UINT offset, UINT bytes, uint32_t *hash)
{
	if (!scope)
		return VkScopeRegionHash(buffer, offset, bytes, hash);
	auto *binding = ShimResourceOf(buffer);
	if (!binding->game_va)
		return false;
	ID3D12Resource *resource;
	UINT64 start;
	Dx12BufferHash upload;
	bool own;
	*hash = 0;
	if (offset < binding->desc.Width && Dx12FindBuffer(binding->game_va + offset, &resource, &start)
			&& Dx12FindListBufferHash(scope_writes(), resource, start, &upload, &own)
			&& upload.bytes == min(UINT64(bytes), binding->desc.Width - offset))
		*hash = upload.data_hash;
	return true;
}

uint32_t ScopeMeshHash(ID3D11Buffer *buffer, DrawCallInfo &call, DXGI_FORMAT index_format, UINT stride)
{
	if (!buffer)
		return 0;
	if (G->track_region_hashes) {
		bool indexed = index_format != DXGI_FORMAT_UNKNOWN;
		UINT offset = indexed ? GetIndexBufferRegionOffset(index_format, &call, 0) : GetVertexBufferRegionOffset(stride, &call, 0);
		UINT bytes = indexed ? GetIndexBufferRegionSize(index_format, &call) : GetVertexBufferRegionSize(stride, &call);
		uint32_t hash;
		if (bytes && Dx12ScopeRegionHash(buffer, offset, bytes, &hash) && hash)
			return hash;
	}
	return GetResourceHash(buffer);
}

ID3D11Buffer* Dx12ScopeVertexBuffer(UINT slot, UINT *stride)
{
	const D3D12_VERTEX_BUFFER_VIEW *view;
	Published *entry;
	UINT64 start;

	*stride = 0;
	if (!scope)
		return VkScopeVertexBuffer(slot, stride);
	if (scope->skin) {
		const SkinDispatch *skin = scope->skin;

		if (slot == 0) {
			entry = publish_buffer(skin->source_va, (UINT64)skin->count * skin->stride, PUBLISHED_SKIN_BUFFER, skin->stride, NULL);
			*stride = skin->stride;
			if (entry) {
				scope->skin_capture.original_position = entry->unaliased_hash;
				alias_skin_vertices(entry, skin);
			}
		} else if (slot == SKIN_BLEND_SLOT) {
			entry = publish_buffer(skin->weights_va, (UINT64)skin->count * skin->weight_stride, PUBLISHED_SKIN_BUFFER,
				skin->weight_stride, NULL);
			*stride = skin->weight_stride;
		} else {
			return NULL;
		}
		if (!entry)
			*stride = 0;
		else if (G->analyse_frame) {
			if (slot == SKIN_BLEND_SLOT) {
				scope->skin_capture.blend = entry->hash;
			} else if (!scope->checking_native_skin_weights) {
				scope->skin_capture.position = entry->hash;
			}
		}
		return entry ? static_cast<ShimBuffer*>(entry->resource) : NULL;
	}
	if (scope->compute || slot >= ARRAYSIZE(scope->list->mState.vertex_buffers))
		return NULL;
	// A D3D12 renderer sets the buffers a draw reads and leaves the rest
	// as they were, where its D3D11 counterpart unbinds them. What an
	// earlier draw left in a slot is no part of this one: a mod going by
	// it would take a light volume for the mesh drawn before it.
	bool declared = scope->pipeline->vb_slots & 1u << slot;
	if (slot == SKIN_BLEND_SLOT && (!declared || (scope->pipeline->vb_reads_known
	    && !(scope->pipeline->vb_read_slots & 1u << slot)))) {
		ID3D11Buffer *blend = skin_blend_for_draw(stride);

		// A slot the layout declares stays visible to the mods and known to
		// draw_is_boring when the draw is not of skinned vertices
		if (blend || !declared)
			return blend;
	} else if (!declared) {
		return NULL;
	}

	view = &scope->list->mState.vertex_buffers[slot];
	start = G->dx12_dump_hashes ? ticks() : 0;
	bool cached = false;
	entry = publish_buffer(view->BufferLocation, view->SizeInBytes, PUBLISHED_VERTEX_BUFFER, view->StrideInBytes,
		&scope->list->mState.index_buffer, &cached);
	if (cached)
		scope->primed_vbs |= 1u << slot;
	if (start)
		stats.buffer_ticks += ticks() - start;
	if (!entry)
		return NULL;

	*stride = view->StrideInBytes;
	auto *buffer = static_cast<ShimBuffer*>(entry->resource);
	UINT64 skinned_bytes = skin_output_bytes(view->BufferLocation);
	buffer->r.skin_va = skinned_bytes ? view->BufferLocation : 0;
	buffer->mDesc.ByteWidth = skinned_bytes ? (UINT)min(skinned_bytes, (UINT64)UINT_MAX) : view->SizeInBytes;
	buffer->mDesc.StructureByteStride = skinned_bytes ? *stride : 0;
	return buffer;
}

// The buffer a D3D11 renderer would have streamed the skinned vertices out to.
// A mod copies it after its own draw to bind what that skinned to a draw of
// another mesh, which the game's buffer is not bound for.
ID3D11Buffer* Dx12ScopeStreamOutput()
{
	const SkinDispatch *skin = scope ? scope->skin : NULL;
	Published *entry;
	UINT64 skinned;

	if (!skin)
		return NULL;
	// As large as what the mod had skinned, which is what a draw that goes
	// by the size of its vertex buffer is to count
	skinned = skin_output_bytes(skin->output_va);
	entry = publish_buffer(skin->output_va, skinned ? skinned : (UINT64)skin->count * skin->stride, PUBLISHED_SKIN_BUFFER,
		skin->stride, NULL);
	if (!entry)
		return NULL;

	ShimResourceOf(entry->resource)->skin_va = skinned ? skin->output_va : 0;
	return static_cast<ShimBuffer*>(entry->resource);
}

ID3D11Buffer* Dx12ScopeIndexBuffer(DXGI_FORMAT *format)
{
	const D3D12_INDEX_BUFFER_VIEW *view;
	Published *entry;

	*format = DXGI_FORMAT_UNKNOWN;
	if (!scope)
		return VkScopeIndexBuffer(format);
	if (scope->compute)
		return NULL;
	view = &scope->list->mState.index_buffer;

	entry = publish_buffer(view->BufferLocation, view->SizeInBytes, PUBLISHED_INDEX_BUFFER, 0, NULL, &scope->primed_ib);
	if (!entry)
		return NULL;

	*format = view->Format;
	return static_cast<ShimBuffer*>(entry->resource);
}

static UINT constant_buffer_bytes(const Dx12ShaderInfo *shader, UINT slot)
{
	return shader && slot < DX12_CB_SIZES ? shader->cb_bytes[slot] : 0;
}

ID3D11Buffer* Dx12ScopeConstantBuffer(Dx12ShaderStage stage, UINT slot)
{
	Dx12ResourceInfo info;
	ID3D12Resource *resource;
	Dx12DescriptorSlot view;
	ShimBuffer *buffer;
	UINT64 offset;
	UINT bytes;

	if (!scope)
		return VkScopeConstantBuffer(stage, slot);
	if (scope->skin && stage == DX12_STAGE_VS)
		stage = DX12_STAGE_CS;
	if (scope->compute != (stage == DX12_STAGE_CS))
		return NULL;
	// The shader is what says how much of what is at the address is the
	// buffer
	bytes = constant_buffer_bytes(scope->pipeline->shaders[stage], slot);
	if (!bytes)
		return NULL;
	if (!scope->signature)
		return NULL;
	const auto &state = scope->list->mState;
	if (!Dx12ResolveRegister(&state, scope->signature, stage, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, slot, &view)) {
		// Root constants have no GPU address. A reference to the original slot
		// still lets a mod restore them after an explicit unbind.
		UINT index;
		if (!Dx12ResolveRootConstants(state, *scope->signature, stage, slot, &index))
			return NULL;
		view.offset = 0;
	} else if (!view.offset)
		return NULL;

	PublishedConstants *entry = publish_constants(stage, slot, bytes);
	buffer = entry->buffer;
	stats.constant_buffers_matched += entry->matched;

	// Upload memory is all a list of ours can count on being able to
	// read, and on having been written already
	buffer->r.foreign_va = 0;
	if (view.offset && Dx12FindBuffer(view.offset, &resource, &offset) && Dx12GetResourceInfo(resource, &info)
	    && info.heap_type == D3D12_HEAP_TYPE_UPLOAD && info.desc.Width - offset >= ((buffer->mDesc.ByteWidth + 255) & ~255u))
		buffer->r.foreign_va = view.offset;
	return buffer;
}

bool Dx12ScopeReadConstant(Dx12ShaderStage stage, UINT slot, UINT byte_offset, ID3D11Buffer *bound, void *data, UINT bytes)
{
	const Dx12ShaderInfo *shader;
	Dx12DescriptorSlot view;
	Dx12ResourceInfo info;
	ID3D12Resource *resource;
	UINT64 offset;

	if (!scope)
		return VkInDrawScope() && (!bound || bound == VkScopeConstantBuffer(stage, slot)) &&
			VkScopeReadConstant(stage, slot, byte_offset, data, bytes, true);
	if (scope->skin && stage == DX12_STAGE_VS)
		stage = DX12_STAGE_CS;
	if (scope->compute != (stage == DX12_STAGE_CS))
		return false;
	shader = scope->pipeline->shaders[stage];
	if (!shader || slot >= DX12_CB_SIZES || shader->cb_bytes[slot] < bytes
	    || byte_offset > shader->cb_bytes[slot] - bytes)
		return false;
	if (bound) {
		const auto entry = published_constants.find((UINT64)stage << 40 | (UINT64)slot << 32 | shader->cb_bytes[slot]);
		if (entry == published_constants.end() || entry->second.buffer != bound)
			return false;
	}
	const UINT end = byte_offset + bytes;
	if (!scope->signature)
		return false;
	if (!Dx12ResolveRegister(&scope->list->mState, scope->signature, stage, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, slot, &view))
		return Dx12ReadRootConstants(scope->list->mState, *scope->signature, stage, slot, byte_offset, data, bytes);
	if (view.kind != DX12_VIEW_CBV || !view.offset || (view.size && view.size < end)
	    || !Dx12FindBuffer(view.offset, &resource, &offset) || !Dx12GetResourceInfo(resource, &info)
	    || info.heap_type != D3D12_HEAP_TYPE_UPLOAD || !info.cpu_accessible
	    || !info.va || info.va > view.offset || view.offset - info.va != offset
	    || offset > info.desc.Width || info.desc.Width - offset < end || offset > SIZE_MAX - end)
		return false;

	D3D12_RANGE range = { (SIZE_T)(offset + byte_offset), (SIZE_T)(offset + end) };
	D3D12_RANGE no_write = {};
	void *mapped = nullptr;
	if (FAILED(resource->Map(0, &range, &mapped)))
		return false;
	if (mapped)
		memcpy(data, static_cast<const BYTE*>(mapped) + offset + byte_offset, bytes);
	resource->Unmap(0, &no_write);
	return mapped != nullptr;
}

static const Dx12DrawScope::SkinInput &skin_input(UINT slot)
{
	auto &input = scope->skin_inputs[slot];
	if (!(scope->skin_inputs_read & (1u << slot))) {
		scope->skin_inputs_read |= 1u << slot;
		if (!Dx12ResolveRegister(&scope->list->mState, scope->signature, DX12_STAGE_CS,
				D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot, &input.view, &input.stride) || input.view.kind != DX12_VIEW_SRV)
			input = {};
	}
	return input;
}

static Published* publish_register(Dx12ShaderStage stage, D3D12_DESCRIPTOR_RANGE_TYPE type, UINT slot, Dx12DescriptorSlot *view)
{
	if (!scope || scope->compute != (stage == DX12_STAGE_CS))
		return NULL;
	// A root descriptor has an address for a resource, which says too
	// little about it to be of use to a mod
	const auto kind = type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV ? DX12_VIEW_UAV : DX12_VIEW_SRV;
	if (!scope->signature || !Dx12ResolveRegister(&scope->list->mState, scope->signature, stage, type, slot, view)
	    || view->kind != kind || !view->resource)
		return NULL;
	auto *whole = publish_resource(view->resource);
	if (!whole || stage != DX12_STAGE_CS || type != D3D12_DESCRIPTOR_RANGE_TYPE_UAV ||
			whole->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
		return whole;
	const auto range = WrittenView::From(*view);
	const auto width = whole->desc.Width;
	if (!range.bytes || range.bytes >= width || range.offset > width - range.bytes ||
			(width <= UINT_MAX && G->mTextureOverrideMap.count(pick_written_buffer_hash(width))))
		return whole;
	const UINT hash = pick_written_buffer_hash(range.bytes);
	if (!G->mTextureOverrideMap.count(hash))
		return whole;

	auto &entry = published[{view->resource, range.offset, PUBLISHED_WRITTEN_RANGE, range.bytes}];
	entry.frame = dx12_frame;
	if (!entry.resource || memcmp(&entry.desc, &whole->desc, sizeof(entry.desc))) {
		release_published(&entry);
		entry.desc = whole->desc;
		entry.bytes = range.bytes;
		entry.resource = new_game_buffer(&entry.desc, range.bytes, bind_flags(&entry.desc));
		entry.config = 0;
	}
	if (entry.config != config_generation) {
		set_resource_hash(entry.resource, D3D11_RESOURCE_DIMENSION_BUFFER, hash, 0, nullptr);
		entry.config = config_generation;
	}
	return &entry;
}

static bool srv_may_be_declared(const Dx12ShaderInfo *shader, UINT slot)
{
	return !shader || !shader->reflected || shader->unbounded_srv || slot >= 128 || (shader->srv[slot / 64] & (1ull << (slot % 64)));
}

static Published* lookup_scope_srv(Dx12ShaderStage stage, UINT slot, Dx12DescriptorSlot *view)
{
	const Dx12ShaderInfo *shader = scope->pipeline->shaders[stage];
	// A table reaches as far as the root signature says, which goes for
	// every shader it is used with. Past what this one declares the game
	// need not have written anything, and what is there is left from
	// other draws.
	if (!srv_may_be_declared(shader, slot))
		return NULL;

	if (scope->skin && stage == DX12_STAGE_CS && slot < ARRAYSIZE(scope->skin_inputs)) {
		*view = skin_input(slot).view;
		return view->resource ? publish_resource(view->resource) : nullptr;
	}
	if (stage != DX12_STAGE_PS || slot >= SCOPE_PIXEL_SRVS)
		return publish_register(stage, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot, view);
	if (scope->compute || !scope->signature)
		return NULL;

	const UINT bit = 1u << slot;
	if (!(scope->pixel_srvs_located & bit)) {
		const Dx12CmdState &game = scope->list->mState;
		const auto &location = scope->signature->pixel_srvs[slot];
		const Dx12DescriptorSlot *descriptor = NULL;
		if (location.parameter != UINT_MAX && (game.graphics.set & (1ull << location.parameter)))
			descriptor = Dx12SlotFromGpuHandle(game.view_heap, game.graphics.values[location.parameter], location.offset);
		scope->pixel_srvs[slot] = descriptor;
		scope->pixel_srvs_located |= bit;
	}
	// A volatile descriptor can be rewritten while the scope is open.
	const Dx12DescriptorSlot *descriptor = scope->pixel_srvs[slot];
	if (!descriptor)
		return NULL;
	*view = scope->list->mState.view_heap->ReadSlot(descriptor);
	if (view->kind != DX12_VIEW_SRV || !view->resource)
		return NULL;
	return publish_resource(view->resource);
}

static Published* publish_scope_srv(Dx12ShaderStage stage, UINT slot, Dx12DescriptorSlot *view)
{
	Published *entry = lookup_scope_srv(stage, slot, view);
	if (entry)
		remember_texture(view->resource, entry);
	return entry;
}

DXGI_FORMAT Dx12ScopePixelFormat(UINT slot)
{
	Dx12DescriptorSlot view;
	auto *entry = scope ? publish_scope_srv(DX12_STAGE_PS, slot, &view) : nullptr;
	if (!entry)
		return DXGI_FORMAT_UNKNOWN;
	if (slot < SCOPE_PIXEL_SRVS && !(scope->material_srvs_checked & (1u << slot))) {
		scope->material_srvs[slot] = {view.resource, view.format, view.dimension};
		scope->material_srvs_checked |= 1u << slot;
	}
	if (!view.format || (!view.dimension && entry->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D))
		return entry->desc.Format;
	return static_cast<DXGI_FORMAT>(view.format);
}

// Volatile descriptors can change during a draw. Only reuse a classification
// while its inputs still match the first views seen in this scope.
bool Dx12MaterialDescriptorsCurrent(UINT slots)
{
	if (!scope)
		return false;
	// Undeclared slots and absent tables cannot become bound by the game mid-draw.
	slots &= scope->pixel_srvs_located;
	unsigned long slot;
	for (; _BitScanForward(&slot, slots); slots &= slots - 1) {
		const auto *descriptor = scope->pixel_srvs[slot];
		if (!descriptor)
			continue;
		if (!(scope->material_srvs_checked & (1u << slot)))
			return false;
		const auto &saved = scope->material_srvs[slot];
		const auto view = scope->list->mState.view_heap->ReadSlot(descriptor);
		if (view.kind != DX12_VIEW_SRV || saved.resource != view.resource || saved.format != view.format ||
		    saved.dimension != view.dimension)
			return false;
	}
	return true;
}

ID3D11Resource* Dx12ScopePixelResource(UINT slot)
{
	if (!scope)
		return NULL;
	Dx12DescriptorSlot view;
	Published *entry = publish_scope_srv(DX12_STAGE_PS, slot, &view);
	return entry ? entry->resource : nullptr;
}

static ID3D11ShaderResourceView* game_shader_resource(Dx12ShaderStage stage, UINT slot)
{
	Dx12DescriptorSlot view;
	Published *entry = publish_scope_srv(stage, slot, &view);
	if (!entry)
		return NULL;
	if (!view.dimension && entry->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
		view.format = entry->desc.Format;
		view.dimension = entry->desc.DepthOrArraySize == 1 ? D3D12_SRV_DIMENSION_TEXTURE2D : D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		view.texture = {0, 0, D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
		view.size = entry->desc.MipLevels;
	}

	const UINT skin_slot = scope->skin && stage == DX12_STAGE_CS && slot < ARRAYSIZE(scope->skin_inputs)
		&& view.dimension == D3D12_SRV_DIMENSION_BUFFER ? slot : UINT_MAX;
	ShimShaderResourceView *srv = static_cast<ShimShaderResourceView*>(entry->srv);
	if (srv && (srv->mDesc.Format != (DXGI_FORMAT)view.format || srv->mDesc.ViewDimension != (D3D11_SRV_DIMENSION)view.dimension
	    || srv->skin_slot != skin_slot
	    || (skin_slot != UINT_MAX && (srv->mDesc.Buffer.FirstElement != view.offset || srv->mDesc.Buffer.NumElements != view.size))
	    || (view.dimension == D3D12_SRV_DIMENSION_TEXTURE2D && (srv->mDesc.Texture2D.MostDetailedMip != view.texture.first_mip
		|| srv->dhash_component_mapping != view.texture.component_mapping
		|| srv->dhash_min_mip != view.texture.min_mip
		|| srv->mDesc.Texture2D.MipLevels != view.size)))) {
		entry->srv->Release();
		entry->srv = NULL;
	}

	if (!entry->srv) {
		srv = new_game_view<ShimShaderResourceView>(entry);
		srv->mDesc.Format = (DXGI_FORMAT)view.format;
		// D3D12_SRV_DIMENSION has the values of D3D11_SRV_DIMENSION
		srv->mDesc.ViewDimension = (D3D11_SRV_DIMENSION)view.dimension;
		if (skin_slot != UINT_MAX) {
			srv->skin_slot = skin_slot;
			srv->mDesc.Buffer.FirstElement = (UINT)view.offset;
			srv->mDesc.Buffer.NumElements = view.size;
		} else if (view.dimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
			srv->dhash_component_mapping = view.texture.component_mapping;
			srv->dhash_min_mip = view.texture.min_mip;
			srv->mDesc.Texture2D.MostDetailedMip = view.texture.first_mip;
			srv->mDesc.Texture2D.MipLevels = view.size;
		}
		srv->v.format = (DXGI_FORMAT)view.format;
		entry->srv = srv;
	}
	return entry->srv;
}

template<size_t N>
static Microsoft::WRL::ComPtr<ID3D11ComputeShader> skin_shader(const char (&source)[N], const char *name)
{
	Microsoft::WRL::ComPtr<ID3DBlob> blob, errors;
	Microsoft::WRL::ComPtr<ID3D11ComputeShader> shader;
	HRESULT hr = D3DCompile(source, N - 1, name, nullptr, nullptr, "main", "cs_5_0",
		D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &errors);
	if (SUCCEEDED(hr))
		hr = dx12_shim->shim_device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &shader);
	if (FAILED(hr))
		Dx12DumpNote("*** Failed to build %s (0x%x): %s\n", name, hr, errors ? (const char*)errors->GetBufferPointer() : "");
	return shader;
}

// D3D11 tbuffer consumers expect three affine rows, including translation from the fourth column.
static const char bone_rows_hlsl[] = R"(
struct Bone { float4 x, y, z, translation; };
StructuredBuffer<Bone> bones : register(t0);
RWBuffer<float4> rows : register(u0);

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint count, stride;
	bones.GetDimensions(count, stride);
	uint i = id.x + id.y * (65535u * 64u);
	if (i >= count)
		return;
	Bone b = bones[i];
	rows[3*i]     = float4(b.x.x, b.y.x, b.z.x, b.translation.x);
	rows[3*i + 1] = float4(b.x.y, b.y.y, b.z.y, b.translation.y);
	rows[3*i + 2] = float4(b.x.z, b.y.z, b.z.z, b.translation.z);
}
)";

static std::unordered_multimap<UINT, Microsoft::WRL::ComPtr<ID3D11Buffer>> bone_buffers;

static ID3D11Buffer *bone_buffer(UINT count)
{
	// A saved ref can outlive the dispatch. Only reuse a wrapper held solely by the pool.
	// Game lists pin the underlying D3D12 resource, which a full overwrite can rename.
	auto [first, last] = bone_buffers.equal_range(count);
	for (; first != last; ++first) {
		auto *buffer = static_cast<ShimBuffer*>(first->second.Get());
		if (buffer->mRef == 1)
			return buffer;
	}
	D3D11_BUFFER_DESC desc = {};
	desc.ByteWidth = count * 48;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
	if (FAILED(dx12_shim->shim_device->CreateBuffer(&desc, nullptr, &buffer)))
		return nullptr;
	return bone_buffers.emplace(count, std::move(buffer))->second.Get();
}

static Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> convert_bones()
{
	if (!scope->signature || scope->list->mInRenderPass || scope->list->mOrig->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) {
		static bool reported;
		log_once(&reported, "Skinning vs-t0 requires a known root signature and a direct list outside a render pass.");
		return {};
	}
	const auto &input = skin_input(2);
	const auto &view = input.view;
	Dx12ResourceInfo info;
	if (!view.resource || view.dimension != D3D12_SRV_DIMENSION_BUFFER || view.format != DXGI_FORMAT_UNKNOWN ||
	    input.stride != 64 || !view.size || view.size > (1u << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP) / 3 ||
	    !Dx12GetResourceInfo(view.resource, &info) || info.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
	    info.heap_type == D3D12_HEAP_TYPE_READBACK || (info.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
	    view.offset > info.desc.Width / 64 || view.size > info.desc.Width / 64 - view.offset) {
		static bool reported;
		if (!reported) {
			reported = true;
			Dx12DumpNote("*** Cannot supply skinning vs-t0 from CS t2: dimension %u format %u stride %u first %llu count %u\n",
				(UINT)view.dimension, (UINT)view.format, (UINT)input.stride, view.offset, view.size);
		}
		return {};
	}

	static const auto shader = skin_shader(bone_rows_hlsl, "SkinBoneRows");
	auto *source = game_shader_resource(DX12_STAGE_CS, 2);
	if (!shader || !source)
		return {};

	D3D11_SHADER_RESOURCE_VIEW_DESC read = {};
	read.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	read.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	read.Buffer.NumElements = view.size * 3;
	D3D11_UNORDERED_ACCESS_VIEW_DESC write = {};
	write.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	write.Format = read.Format;
	write.Buffer.NumElements = read.Buffer.NumElements;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> rows;
	Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> output;
	auto *device = dx12_shim->shim_device;
	auto *buffer = bone_buffer(view.size);
	if (!buffer || FAILED(device->CreateShaderResourceView(buffer, &read, &rows)) ||
	    FAILED(device->CreateUnorderedAccessView(buffer, &write, &output))) {
		static bool reported;
		log_once(&reported, "Unable to allocate the skinning vs-t0 buffer or its views.");
		return {};
	}

	ShimState state = {};
	auto &cs = state.stages[DX12_STAGE_CS];
	cs.shader = shader.Get();
	cs.srvs[0] = source;
	cs.srv_mask[0] = 1;
	state.cs_uavs[0] = output.Get();
	state.cs_uav_mask = 1;
	const UINT groups = (view.size + 63) / 64;
	constexpr UINT limit = D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
	if (!ShimContext::DispatchOnList(&state, scope->list, min(groups, limit), (groups + limit - 1) / limit, 1,
			ShimViewOf(output.Get()))) {
		static bool reported;
		log_once(&reported, "Unable to record the skinning vs-t0 conversion.");
		Dx12ScopeGameListFailed();
		return {};
	}
	return rows;
}

ID3D11ShaderResourceView* Dx12ScopeShaderResource(Dx12ShaderStage stage, UINT slot)
{
	if (!scope)
		return VkScopeShaderResource(stage, slot);
	if (!scope->skin || stage != DX12_STAGE_VS || slot != 0)
		return game_shader_resource(stage, slot);

	++stats.bone_reads;
	if (!scope->bone_rows) {
		scope->bone_rows.emplace(convert_bones());
		if (*scope->bone_rows)
			++stats.bone_conversions;
		else
			++stats.bone_failures;
	}
	return scope->bone_rows->Get();
}

template <class View, class Desc>
static View *game_target(const Dx12DescriptorSlot &view, const Desc &desc, Microsoft::WRL::ComPtr<View> &cached)
{
	if (!view.resource || view.target.plane)
		return nullptr;
	auto *entry = publish_resource(view.resource);
	Microsoft::WRL::ComPtr<ID3D11Resource> buffer;
	if (!entry) {
		buffer.Attach(Dx12ShimBackBuffer());
		if (!buffer || ShimResourceOf(buffer.Get())->resource != view.resource)
			return nullptr;
	} else if (entry->desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
		return nullptr;

	auto *resource = entry ? entry->resource : buffer.Get();
	constexpr bool color = std::is_same_v<View, ID3D11RenderTargetView>;
	if (entry && entry->target && ShimViewOf(entry->target.Get())->kind == (color ? ShimView::RTV : ShimView::DSV)) {
		auto *target = static_cast<View*>(entry->target.Get());
		Desc previous;
		if (view.dimension)
			target->GetDesc(&previous);
		if (view.dimension ? !memcmp(&desc, &previous, sizeof(desc)) : entry->default_target) {
			cached = target;
			return cached.Get();
		}
	}
	if constexpr (color)
		dx12_shim->shim_device->CreateRenderTargetView(resource, view.dimension ? &desc : nullptr, &cached);
	else
		dx12_shim->shim_device->CreateDepthStencilView(resource, view.dimension ? &desc : nullptr, &cached);
	if (entry) {
		if (cached) {
			auto *target = ShimViewOf(cached.Get());
			if constexpr (color)
				dx12_shim->device->CreateRenderTargetView(view.resource, &target->desc12.rtv, target->handle);
			else
				dx12_shim->device->CreateDepthStencilView(view.resource, &target->desc12.dsv, target->handle);
		}
		entry->target = cached;
		entry->default_target = !view.dimension;
	}
	return cached.Get();
}

ID3D11RenderTargetView* Dx12ScopeRenderTarget(UINT slot)
{
	if (!scope)
		return VkScopeRenderTarget(slot);
	const auto &state = scope->list->mState;
	if (scope->compute || slot >= state.render_target_count)
		return nullptr;
	if (!scope->targets)
		scope->targets.emplace();
	auto &cached = scope->targets->rtvs[slot];
	if (cached)
		return cached.Get();
	const auto &view = state.render_targets[slot];
	if (view.kind != DX12_VIEW_RTV)
		return nullptr;
	D3D11_RENDER_TARGET_VIEW_DESC desc = {};
	desc.Format = (DXGI_FORMAT)view.format;
	desc.ViewDimension = (D3D11_RTV_DIMENSION)view.dimension;
	if (desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY)
		desc.Texture2DMSArray = {view.target.slice, view.target.slices};
	else
		desc.Texture2DArray = {view.target.mip, view.target.slice, view.target.slices};
	return game_target(view, desc, cached);
}

ID3D11DepthStencilView* Dx12ScopeDepthStencil()
{
	if (!scope)
		return VkScopeDepthStencil();
	const auto &state = scope->list->mState;
	if (scope->compute || !state.has_depth_stencil)
		return nullptr;
	if (!scope->targets)
		scope->targets.emplace();
	auto &cached = scope->targets->dsv;
	if (cached)
		return cached.Get();
	const auto &view = state.depth_stencil;
	if (view.kind != DX12_VIEW_DSV)
		return nullptr;
	D3D11_DEPTH_STENCIL_VIEW_DESC desc = {};
	desc.Format = (DXGI_FORMAT)view.format;
	desc.ViewDimension = (D3D11_DSV_DIMENSION)view.dimension;
	desc.Flags = view.size;
	if (desc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY)
		desc.Texture2DMSArray = {view.target.slice, view.target.slices};
	else
		desc.Texture2DArray = {view.target.mip, view.target.slice, view.target.slices};
	return game_target(view, desc, cached);
}

ID3D11UnorderedAccessView* Dx12ScopeUnorderedAccess(Dx12ShaderStage stage, UINT slot)
{
	if (!scope || scope->compute != (stage == DX12_STAGE_CS))
		return nullptr;
	const auto *shader = scope->pipeline->shaders[stage];
	if (stage == DX12_STAGE_PS && (!shader || (shader->reflected && !shader->unmasked &&
	    slot < 64 && !(shader->uav & (1ull << slot)))))
		return nullptr;
	Dx12DescriptorSlot view;
	Published *entry = publish_register(stage, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, slot, &view);
	if (!entry)
		return nullptr;
	if (!view.dimension && entry->desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
		view.format = entry->desc.Format;
		view.dimension = entry->desc.DepthOrArraySize > 1 ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY : D3D12_UAV_DIMENSION_TEXTURE2D;
	}

	auto *uav = static_cast<ShimUnorderedAccessView*>(entry->uav);
	if (uav && (uav->mDesc.Format != (DXGI_FORMAT)view.format || uav->mDesc.ViewDimension != (D3D11_UAV_DIMENSION)view.dimension)) {
		entry->uav->Release();
		entry->uav = NULL;
	}

	if (!entry->uav) {
		uav = new_game_view<ShimUnorderedAccessView>(entry);
		uav->mDesc.Format = (DXGI_FORMAT)view.format;
		uav->mDesc.ViewDimension = (D3D11_UAV_DIMENSION)view.dimension;
		uav->v.format = (DXGI_FORMAT)view.format;
		entry->uav = uav;
	}
	return entry->uav;
}

// -----------------------------------------------------------------------------
// Buffers of the game that mods write
//
// A mod's compute shader run in place of a dispatch of the game finds the
// game's unordered access views bound under D3D11, and writes the game's
// buffer through them: a mesh's shape key offsets, for one, which the game
// then draws with as a vertex buffer. Where the mod's mesh has more vertices
// than the game's, a TextureOverride section has the buffer created larger
// (override_vertex_count).
//
// Neither works on D3D12: the mod's shader runs on our list, which knows
// nothing of the state the game has its buffer in, and the buffer is the size
// the game made it. So the shader is given a buffer of ours instead, of the
// size the mods ask for, and the draws of mods get that in place of the game's
// wherever the game's is bound as a vertex buffer.
//
// The game clears such a buffer before the dispatches that add up in it, with
// a dispatch the mods know nothing of. Ours is cleared the first time a frame
// has it written, and when it was drawn with since.
//
// Ours only stands for the game's while the mods wrote it for what the game
// has in its own. A dispatch of the game that writes its buffer with no mod
// writing ours in its place starts the buffer over as far as we can tell: the
// clear, or the mesh of a mod that is switched off, or another mesh that got
// the buffer. What ours holds is not drawn with from then until a mod writes
// it again, cleared first. That goes for every dispatch of the game, also the
// ones no mod has a section for (Dx12GameDispatched). Copies and UAV clears
// also invalidate the affected ranges.

static UINT standin_bytes(const Published *entry)
{
	TextureOverrideMatches matches;
	UINT bytes = entry->bytes ? UINT(entry->bytes) : UINT(entry->desc.Width);

	find_texture_overrides_for_resource(entry->resource, &matches, NULL);
	for (TextureOverride *texture_override : matches) {
		if (texture_override->override_byte_width > 0)
			bytes = max(bytes, (UINT)texture_override->override_byte_width);
	}
	return bytes;
}

ID3D11UnorderedAccessView* Dx12ScopeWrittenBuffer(UINT slot)
{
	static const UINT clear[4] = {};
	static bool failed;
	D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
	D3D11_BUFFER_DESC desc = {};
	Dx12DescriptorSlot view;
	Dx12ResourceInfo info;
	Published *entry;
	UINT bytes, element;

	if (!scope || !scope->compute || scope->skin)
		return NULL;
	entry = publish_register(DX12_STAGE_CS, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, slot, &view);
	if (!entry || entry->desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER)
		return NULL;
	if (!Dx12GetResourceInfo(view.resource, &info))
		return NULL;
	// Written for a buffer that is gone, with this one at its address
	if (entry->standin_serial != info.serial)
		entry->standin_valid = false;
	entry->standin_serial = info.serial;
	const auto range = WrittenView::From(view);
	if (!range.bytes || (!entry->bytes && (range.offset || range.bytes != entry->desc.Width))) {
		Dx12ScopeUnsupported("to write a buffer without a whole typed view or a matching range override");
		return NULL;
	}
	element = range.bytes / view.size;

	bytes = standin_bytes(entry);
	desc.ByteWidth = bytes;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	if (entry->standin) {
		D3D11_BUFFER_DESC existing;

		entry->standin->GetDesc(&existing);
		if (existing.ByteWidth != bytes)
			release_standin(entry);
	}
	if (entry->standin_uav && static_cast<ShimUnorderedAccessView*>(entry->standin_uav)->mDesc.Format != (DXGI_FORMAT)view.format) {
		entry->standin_uav->Release();
		entry->standin_uav = NULL;
	}

	if (!entry->standin) {
		if (FAILED(dx12_shim->shim_device->CreateBuffer(&desc, NULL, &entry->standin))) {
			log_once(&failed, "Unable to create a buffer for a mod to write in place of one of the game. Not written.");
			return NULL;
		}
		dx12_standins_live++;
		entry->standin_drawn = true;
		Dx12DumpNote("Buffer %p of %llu bytes that the game's compute shaders write is %u bytes for the mods, which write a buffer of ours instead\n",
			view.resource, entry->desc.Width, bytes);
	}
	if (!entry->standin_uav) {
		uav_desc.Format = (DXGI_FORMAT)view.format;
		uav_desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uav_desc.Buffer.NumElements = bytes / element;
		if (FAILED(dx12_shim->shim_device->CreateUnorderedAccessView(entry->standin, &uav_desc, &entry->standin_uav))) {
			log_once(&failed, "Unable to create a buffer for a mod to write in place of one of the game. Not written.");
			return NULL;
		}
	}

	if (!entry->standin_valid || entry->standin_drawn || entry->standin_frame != G->frame_no) {
		dx12_shim->shim_context->ClearUnorderedAccessViewUint(entry->standin_uav, clear);
		// Nothing of a mod is in it until the dispatch is recorded,
		// see Dx12ScopeDispatched
		entry->standin_valid = false;
		entry->standin_drawn = false;
		entry->standin_frame = G->frame_no;
	}
	standins_pending.push_back({entry, view.resource, range, info.va + range.offset});
	return entry->standin_uav;
}

static void record_skin_observation(Dx12GraphicsCommandList *list, const SkinObservation &event)
{
	auto &events = list->mSkinObservations;
	if (!events.empty() && events.back().generation != event.generation) {
		events.clear();
		list->mSkinChecks.clear();
	}
	if (events.size() <= SkinMeshTracker::limit)
		events.push_back(event);
}

static bool va_filter_has(const volatile LONG64 *filter, UINT64 va)
{
	UINT bit = skin_filter_bit(va);

	return (filter[bit >> 6] >> (bit & 63)) & 1;
}

static void forget_game_writes(Dx12GraphicsCommandList *list, UINT64 written_scope)
{
	if (dx12_tracked_skins_live)
		record_skin_observation(list, {skin_config_generation, 0, 0, UINT64_MAX, 0, std::nullopt});
	if (!dx12_standins_live)
		return;
	for (auto &entry : published) {
		if (entry.second.standin_scope != written_scope)
			entry.second.standin_valid = false;
	}
	for (auto it = written_ranges.begin(); it != written_ranges.end();) {
		auto *resource = it++->first;
		invalidate_ranges(resource, {}, written_scope);
	}
}

static void game_buffer_written(Dx12GraphicsCommandList *list, ID3D12Resource *resource, UINT64 written_scope,
		UINT64 offset = 0, UINT64 bytes = 0, bool skin_write = false)
{
	if (dx12_tracked_skins_live && !skin_write && (!written_scope || !scope->skin)) {
		Dx12ResourceInfo info;
		if (Dx12GetResourceInfo(resource, &info) && info.va)
			record_skin_observation(list, {skin_config_generation, info.va + offset, info.serial,
				bytes ? bytes : info.desc.Width, 0, std::nullopt});
	}
	if (!dx12_standins_live)
		return;
	WrittenView view;
	if (bytes && bytes <= UINT_MAX && offset <= UINT64_MAX - bytes)
		view = {offset, UINT(bytes)};
	invalidate_ranges(resource, view, written_scope);
	auto found = published.find({ resource, 0, PUBLISHED_RESOURCE });
	if (found != published.end() && found->second.standin && found->second.standin_scope != written_scope)
		found->second.standin_valid = false;
}

// Calls written for each buffer a dispatch on the list can write through the
// UAVs its shader declares, or all of the compute root signature's where the
// shader is not known. False where that cannot be told: no signature known,
// or with own_state, a UAV the list did not set itself, as a bundle inherits
// what the list that executes it set.
template <typename Written>
static bool dispatch_writes(Dx12GraphicsCommandList *list, bool own_state, Written written)
{
	const Dx12PipelineInfo *pipeline = Dx12ListPipeline(list);
	const Dx12ShaderInfo *shader = pipeline ? pipeline->shaders[DX12_STAGE_CS] : NULL;
	const Dx12RootSignatureInfo *signature = Dx12ListRootSignature(list, true);
	UINT64 mask = shader && shader->reflected && !shader->unmasked ? shader->uav : ~0ull, offset;
	Dx12RegisterLocation location;
	Dx12DescriptorSlot view;
	ID3D12Resource *resource;

	if (!signature)
		return false;
	for (; mask; mask &= mask - 1) {
		UINT slot = std::countr_zero(mask);
		if (own_state && Dx12LocateRegister(signature, DX12_STAGE_CS, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, slot, &location)
		    && !(list->mState.compute.set & (1ull << location.parameter)))
			return false;
		UINT16 stride;
		if (!Dx12ResolveRegister(&list->mState, signature, DX12_STAGE_CS, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, slot, &view, &stride))
			continue;
		resource = view.resource;
		if (!resource && (!view.offset || !Dx12FindBuffer(view.offset, &resource, &offset)))
			continue;
		written(resource, WrittenView::From(view, view.format == DXGI_FORMAT_R32_TYPELESS ? 4 : stride));
	}
	return true;
}

// After a dispatch of the game that is on its list: what it wrote that no mod
// wrote a buffer of ours for in the scope, if it had one, is the game's alone
// from here on. Where there is no telling what it wrote, that goes for every
// buffer.
static void game_wrote_buffers(Dx12GraphicsCommandList *list, UINT64 written_scope, ID3D12Resource *cache_output = nullptr)
{
	if (!dispatch_writes(list, false, [&](ID3D12Resource *resource, WrittenView range) {
			if (va_filter_has(written_filter, UINT64(resource)))
				game_buffer_written(list, resource, written_scope, range.offset, range.bytes, resource == cache_output);
		}))
		forget_game_writes(list, written_scope);
}

void Dx12GameDispatched(Dx12GraphicsCommandList *list, bool unknown_writes)
{
	Profiling::Spike::SampledScope spike(Profiling::Spike::DX12_GAME_DISPATCHED);
	Profiling::Spike::reason(15, L"dispatches of the game while mods write buffers of the game's");
	if (!unknown_writes) {
		// A miss in written_filter rules out both stand-ins and tracked skin outputs.
		// Resolve possible writes again under the lock before changing shared state.
		bool possible = false;
		if (dispatch_writes(list, false, [&](ID3D12Resource *resource, WrittenView) {
				possible |= va_filter_has(written_filter, UINT64(resource));
			}) && !possible)
			return;
	}
	Dx12ShimLock();
	// No scope of this dispatch has a number: 0 is none
	if (unknown_writes)
		forget_game_writes(list, 0);
	else if (Dx12TrackGameWrites())
		game_wrote_buffers(list, 0);
	Dx12ShimUnlock();
}

void Dx12BundleDispatched(Dx12GraphicsCommandList *bundle)
{
	if (!Dx12TrackGameWrites()) {
		bundle->mBundleWritesUnknown = true;
		return;
	}
	Dx12ShimLock();
	if (!dispatch_writes(bundle, true, [&](ID3D12Resource *resource, WrittenView) { bundle->mBundleWrites.push_back(resource); }))
		bundle->mBundleWritesUnknown = true;
	Dx12ShimUnlock();
}

void Dx12BundleExecuted(Dx12GraphicsCommandList *list, Dx12GraphicsCommandList *bundle)
{
	Dx12ShimLock();
	if (bundle->mBundleWritesUnknown) {
		forget_game_writes(list, 0);
	} else {
		for (ID3D12Resource *resource : bundle->mBundleWrites) {
			if (va_filter_has(written_filter, UINT64(resource)))
				game_buffer_written(list, resource, 0);
		}
	}
	Dx12ShimUnlock();
}

// What a mod's compute shaders wrote in place of the buffer the game has at
// the address, for a draw of the mod's. NULL if there is no such thing.
static Published* written_buffer_at(const D3D12_VERTEX_BUFFER_VIEW &view, UINT64 *offset, bool require_unique = false)
{
	ID3D12Resource *resource;
	Dx12ResourceInfo info;

	if (!Dx12FindBuffer(view.BufferLocation, &resource, offset))
		return NULL;
	Published *entry = nullptr;
	if (auto ranges = written_ranges.find(resource); ranges != written_ranges.end()) {
		auto range = ranges->second.find(*offset);
		if (range == ranges->second.end() || range->second->bytes != view.SizeInBytes)
			return nullptr;
		entry = range->second;
		*offset = 0;
	} else if (auto whole = published.find({resource, 0, PUBLISHED_RESOURCE}); whole != published.end()) {
		entry = &whole->second;
	}
	if (!entry || !entry->standin || !entry->standin_valid || (entry->bytes && entry->standin_frame != G->frame_no))
		return NULL;
	// The address may have passed on to another buffer
	if (!Dx12GetResourceInfo(resource, &info) || entry->standin_serial != info.serial
	    || memcmp(&entry->desc, &info.desc, sizeof(info.desc))
	    || (require_unique && info.placed && !Dx12UniquePlacement(info, view.BufferLocation, view.SizeInBytes)))
		return NULL;
	return entry;
}

ShimResource *Dx12WrittenDeltas(const Dx12Ray::BufferSpan &span, UINT64 writer)
{
	UINT64 offset;
	auto *entry = written_buffer_at({span.start.address, UINT(span.bytes), 24}, &offset, true);
	if (!entry || entry->standin_scope != writer || entry->standin_serial != span.start.resource ||
			entry->standin_frame != G->frame_no || offset || (!entry->bytes && entry->desc.Width != span.bytes))
		return nullptr;
	return ShimResourceOf(entry->standin);
}

// -----------------------------------------------------------------------------
// Applying what a mod bound to the game's list, and undoing it

static void set_root_argument(ID3D12GraphicsCommandList *list, bool compute, D3D12_ROOT_PARAMETER_TYPE type, UINT parameter, UINT64 value)
{
	D3D12_GPU_DESCRIPTOR_HANDLE table = { value };

	switch (type) {
	case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE:
		if (compute)
			list->SetComputeRootDescriptorTable(parameter, table);
		else
			list->SetGraphicsRootDescriptorTable(parameter, table);
		break;
	case D3D12_ROOT_PARAMETER_TYPE_CBV:
		if (compute)
			list->SetComputeRootConstantBufferView(parameter, value);
		else
			list->SetGraphicsRootConstantBufferView(parameter, value);
		break;
	case D3D12_ROOT_PARAMETER_TYPE_SRV:
		if (compute)
			list->SetComputeRootShaderResourceView(parameter, value);
		else
			list->SetGraphicsRootShaderResourceView(parameter, value);
		break;
	case D3D12_ROOT_PARAMETER_TYPE_UAV:
		if (compute)
			list->SetComputeRootUnorderedAccessView(parameter, value);
		else
			list->SetGraphicsRootUnorderedAccessView(parameter, value);
		break;
	}
}

static bool is_sampler_table(const Dx12RootSignatureInfo *signature, size_t parameter);
static bool prepare_side_tables();
static void use_root_signature(ID3D12RootSignature *signature);
static void restore_root_constants(ID3D12GraphicsCommandList *list, const Dx12RootArguments &arguments,
		const Dx12RootParameter &parameter, UINT index, bool compute);

// Whether a table the game set can be set again as it was: not with no heap
// of its type set, which D3D12 refuses, nor outside a heap we know, which the
// game set while another heap was set. A heap that is not ours, which leaves
// view_heap or sampler_heap NULL, may still be among the game's.
static bool game_table_settable(const Dx12CmdState *game, bool sampler, UINT64 value)
{
	const Dx12DescriptorHeap *heap = sampler ? game->sampler_heap : game->view_heap;
	D3D12_DESCRIPTOR_HEAP_TYPE type = sampler ? D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER : D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	UINT i;

	if (heap)
		return value >= heap->mGpuStart && value - heap->mGpuStart < (UINT64)heap->mCount * heap->mIncrement;
	for (i = 0; i < game->heap_count; i++) {
		if (game->heaps[i]->GetDesc().Type == type)
			return true;
	}
	return false;
}

// Puts back what the last draw of a mod changed, for the next one: the side
// heap stays set, with a table the mod changed set back to the copy of the
// game's that is in it
static void restore_overrides()
{
	const Dx12CmdState *game = &scope->list->mState;
	const Dx12RootArguments *arguments = scope->compute ? &game->compute : &game->graphics;
	ID3D12GraphicsCommandList *list = scope->list->mOrig;
	unsigned long first;

	for (const ChangedParameter &changed : scope->parameters) {
		if (changed.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
			restore_root_constants(list, *arguments, scope->signature->parameters[changed.parameter], changed.parameter, scope->compute);
		else if (changed.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && scope->heaps_changed)
			set_root_argument(list, scope->compute, changed.type, changed.parameter, scope->side_base[changed.parameter].ptr);
		else
			set_root_argument(list, scope->compute, changed.type, changed.parameter, arguments->values[changed.parameter]);
	}
	scope->parameters.clear();

	UINT slots = scope->vbs_changed;
	while (_BitScanForward(&first, slots)) {
		UINT end = first;
		do {
			slots &= slots - 1;
			end++;
		} while (end < ARRAYSIZE(game->vertex_buffers) && (slots & (1u << end)));
		list->IASetVertexBuffers(first, end - first, &game->vertex_buffers[first]);
	}
	scope->vbs_changed = 0;
	if (scope->list->mRays.TracksScene())
		scope->list->mRays.ResetOverrides();
	scope->skin_vb0_replaced = false;
	scope->skin_vb0_for_game = false;
	scope->skin_uv_applied = false;
	if (scope->index_replacement.BufferLocation)
		list->IASetIndexBuffer(game->index_buffer.BufferLocation ? &game->index_buffer : NULL);
	scope->index_replacement = {};
	if (scope->topology_changed)
		list->IASetPrimitiveTopology(game->topology);
	scope->topology_changed = false;
	if (scope->blend_factor_changed)
		list->OMSetBlendFactor(game->blend_factor);
	scope->blend_factor_changed = false;
	if (scope->stencil_ref_changed && game->back_stencil_ref != game->stencil_ref)
		scope->list->mOrig->OMSetFrontAndBackStencilRef(game->stencil_ref, game->back_stencil_ref);
	else if (scope->stencil_ref_changed)
		list->OMSetStencilRef(game->stencil_ref);
	scope->stencil_ref_changed = false;
}

// Sets the game's heaps on the list again in place of the side heap. With
// them every table the game had set is set again, of the graphics and of the
// compute root signature, which covers the tables a mod changed.
static void restore_heaps()
{
	const Dx12CmdState *game = &scope->list->mState;
	ID3D12GraphicsCommandList *list = scope->list->mOrig;
	size_t i;
	int side;

	list->SetDescriptorHeaps(game->heap_count, game->heaps);
	for (side = 0; side < 2; side++) {
		const Dx12RootSignatureInfo *signature = Dx12ListRootSignature(scope->list, !!side);
		const Dx12RootArguments *set = side ? &game->compute : &game->graphics;

		for (i = 0; signature && i < signature->parameters.size() && i < DX12_MAX_ROOT_ARGUMENTS; i++) {
			if (signature->parameters[i].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || !(set->set & (1ull << i))
			    || !game_table_settable(game, is_sampler_table(signature, i), set->values[i]))
				continue;
			set_root_argument(list, !!side, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, (UINT)i, set->values[i]);
		}
	}
	scope->heaps_changed = false;
	for (i = scope->parameters.size(); i--;) {
		if (scope->parameters[i].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
			scope->parameters.erase(scope->parameters.begin() + i);
	}
}

// Puts the list back as the game left it, for a draw of the game or the end
// of the scope
static void restore_list()
{
	const Dx12CmdState *game = &scope->list->mState;
	ID3D12GraphicsCommandList *list = scope->list->mOrig;

	// First: the tables it sets again are then set again with the game's
	// heaps by restore_heaps
	use_root_signature(NULL);
	if (scope->heaps_changed)
		restore_heaps();

	restore_overrides();

	if (scope->variant)
		list->SetPipelineState(game->pipeline);
	scope->variant = NULL;
}

bool Dx12ScopeBeginPipelineChange()
{
	if (!Dx12ScopeGameListReady())
		return false;
	if (scope->list->mState.graphics.signature && !Dx12ListRootSignature(scope->list, false)) {
		Dx12ScopeUnsupported("to change pipelines with an unknown graphics root signature");
		Dx12ScopeGameListFailed();
		return false;
	}
	if (scope->list->mState.compute.signature && !Dx12ListRootSignature(scope->list, true)) {
		Dx12ScopeUnsupported("to change pipelines with an unknown compute root signature");
		Dx12ScopeGameListFailed();
		return false;
	}
	restore_list();
	return true;
}

static void restore_root_constants(ID3D12GraphicsCommandList *list, const Dx12RootArguments &arguments,
		const Dx12RootParameter &parameter, UINT index, bool compute)
{
	auto mask = arguments.constants_set & parameter.constant_mask(0, parameter.constant_count);
	while (mask) {
		const UINT first = std::countr_zero(mask);
		const UINT count = std::countr_one(mask >> first);
		const UINT offset = first - parameter.constant_offset;
		if (compute)
			list->SetComputeRoot32BitConstants(index, count, arguments.constants + first, offset);
		else
			list->SetGraphicsRoot32BitConstants(index, count, arguments.constants + first, offset);
		mask &= ~parameter.constant_mask(offset, count);
	}
}

static void restore_arguments(ID3D12GraphicsCommandList *list, const Dx12RootArguments &args,
		const Dx12RootSignatureInfo *signature, bool compute, UINT64 tables)
{
	for (UINT i = 0; signature && i < signature->parameters.size() && i < DX12_MAX_ROOT_ARGUMENTS; i++) {
		const auto &parameter = signature->parameters[i];
		if (parameter.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
			restore_root_constants(list, args, parameter, i, compute);
		else if (((tables & (1ull << i)) || parameter.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) && (args.set & (1ull << i)))
			set_root_argument(list, compute, parameter.type, i, args.values[i]);
	}
}

bool Dx12CanRestoreCompute(Dx12GraphicsCommandList *list)
{
	const auto &game = list->mState;
	if (!game.pipeline && !list->mRays.pipeline && (game.sets & DX12_SET_PIPELINE))
		return false;
	if (!game.compute.signature)
		return true;
	const auto *signature = Dx12ListRootSignature(list, true);
	return signature && signature->parameters.size() <= DX12_MAX_ROOT_ARGUMENTS;
}

void Dx12RestoreCompute(Dx12GraphicsCommandList *list, ID3D12PipelineState *graphics_override)
{
	const auto &game = list->mState;
	list->mOrig->SetComputeRootSignature(game.compute.signature);
	restore_arguments(list->mOrig, game.compute, Dx12ListRootSignature(list, true), true, list->mRays.compute_tables);
	// An AS-only list may have no PSO to restore. The next draw or dispatch
	// must bind one before use. SetPipelineState does not accept null.
	if (auto *pipeline = graphics_override ? graphics_override : game.pipeline)
		list->mOrig->SetPipelineState(pipeline);
	else if (list->mRays.pipeline)
		list->mOrig->SetPipelineState1(list->mRays.pipeline);
}

void Dx12ScopeRestorePipeline(bool compute)
{
	const auto &game = scope->list->mState;
	auto *list = scope->list->mOrig;
	const auto &args = compute ? game.compute : game.graphics;
	if (args.signature) {
		if (compute)
			list->SetComputeRootSignature(args.signature);
		else
			list->SetGraphicsRootSignature(args.signature);
	}
	restore_heaps();
	restore_arguments(list, args, Dx12ListRootSignature(scope->list, compute), compute, 0);
	list->SetPipelineState(game.pipeline);
}

static const D3D12_SHADER_VISIBILITY visibilities[DX12_STAGE_COUNT] = {
	D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_SHADER_VISIBILITY_GEOMETRY,
	D3D12_SHADER_VISIBILITY_HULL, D3D12_SHADER_VISIBILITY_DOMAIN, D3D12_SHADER_VISIBILITY_ALL,
};
static const Dx12ShaderStage graphics_stages[] = { DX12_STAGE_VS, DX12_STAGE_PS, DX12_STAGE_GS, DX12_STAGE_HS, DX12_STAGE_DS };
static const Dx12ShaderStage compute_stages[] = { DX12_STAGE_CS };

static D3D12_BLEND_DESC draw_blend_state(const ShimBlendState &state)
{
	const auto &src = state.mDesc;
	const auto &inherit = state.mInherit;
	const auto &pipeline = *scope->pipeline;
	const auto *game = pipeline.blend_offset && !pipeline.creation.empty()
		? reinterpret_cast<const D3D12_BLEND_DESC*>(pipeline.creation.data() + pipeline.blend_offset) : nullptr;
	D3D12_BLEND_DESC dst{};
	dst.AlphaToCoverageEnable = game && inherit.AlphaToCoverageEnable ? game->AlphaToCoverageEnable : src.AlphaToCoverageEnable;
	dst.IndependentBlendEnable = game && inherit.IndependentBlendEnable ? game->IndependentBlendEnable : src.IndependentBlendEnable;
	for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
		const auto &from = src.RenderTarget[i];
		auto &to = dst.RenderTarget[i];
		to.BlendEnable = from.BlendEnable;
		to.SrcBlend = (D3D12_BLEND)from.SrcBlend;
		to.DestBlend = (D3D12_BLEND)from.DestBlend;
		to.BlendOp = (D3D12_BLEND_OP)from.BlendOp;
		to.SrcBlendAlpha = (D3D12_BLEND)from.SrcBlendAlpha;
		to.DestBlendAlpha = (D3D12_BLEND)from.DestBlendAlpha;
		to.BlendOpAlpha = (D3D12_BLEND_OP)from.BlendOpAlpha;
		to.LogicOp = D3D12_LOGIC_OP_NOOP;
		to.RenderTargetWriteMask = from.RenderTargetWriteMask;
		if (!game)
			continue;
		const auto &original = game->RenderTarget[game->IndependentBlendEnable ? i : 0];
		const auto &mask = inherit.RenderTarget[i];
		if (mask.BlendEnable) {
			to.BlendEnable = original.BlendEnable;
			to.LogicOpEnable = original.LogicOpEnable;
			to.LogicOp = original.LogicOp;
		}
		if (mask.RenderTargetWriteMask)
			to.RenderTargetWriteMask = original.RenderTargetWriteMask;
		if (original.BlendEnable && mask.BlendOp) {
			to.SrcBlend = original.SrcBlend;
			to.DestBlend = original.DestBlend;
			to.BlendOp = original.BlendOp;
		}
		if (original.BlendEnable && mask.BlendOpAlpha) {
			to.SrcBlendAlpha = original.SrcBlendAlpha;
			to.DestBlendAlpha = original.DestBlendAlpha;
			to.BlendOpAlpha = original.BlendOpAlpha;
		}
	}
	return dst;
}

D3D12_DEPTH_STENCIL_DESC2 Dx12DrawDepthStencilState(const ShimDepthStencilState *state, bool inherit_pipeline)
{
	const bool merge = scope && !scope->compute && state && state->mInherit;
	auto depth = inherit_pipeline || merge ? scope->pipeline->DepthStencil() : Dx12DefaultDepthStencil(true);
	if (!state)
		return depth;
	const auto &src = state->mDesc;
	static constexpr D3D11_DEPTH_STENCIL_DESC no_inheritance{};
	const auto &inherit = merge ? *state->mInherit : no_inheritance;
	if (!inherit.DepthEnable)
		depth.DepthEnable = src.DepthEnable;
	if (!inherit.DepthWriteMask)
		depth.DepthWriteMask = (D3D12_DEPTH_WRITE_MASK)src.DepthWriteMask;
	if (!inherit.DepthFunc)
		depth.DepthFunc = (D3D12_COMPARISON_FUNC)src.DepthFunc;
	if (!inherit.StencilEnable)
		depth.StencilEnable = src.StencilEnable;
	auto apply_face = [&](D3D12_DEPTH_STENCILOP_DESC1 &face, const D3D11_DEPTH_STENCILOP_DESC &from,
	                      const D3D11_DEPTH_STENCILOP_DESC &mask) {
		if (!inherit.StencilReadMask)
			face.StencilReadMask = src.StencilReadMask;
		if (!inherit.StencilWriteMask)
			face.StencilWriteMask = src.StencilWriteMask;
		if (!mask.StencilFunc) {
			face.StencilFailOp = (D3D12_STENCIL_OP)from.StencilFailOp;
			face.StencilDepthFailOp = (D3D12_STENCIL_OP)from.StencilDepthFailOp;
			face.StencilPassOp = (D3D12_STENCIL_OP)from.StencilPassOp;
			face.StencilFunc = (D3D12_COMPARISON_FUNC)from.StencilFunc;
		}
	};
	apply_face(depth.FrontFace, src.FrontFace, inherit.FrontFace);
	apply_face(depth.BackFace, src.BackFace, inherit.BackFace);
	return depth;
}

// The highest register of a range that any of the shaders declares, as a
// number of registers from the first of the range. 0 if none does.
static UINT declared_in_range(const Dx12RootRange *range, const Dx12ShaderInfo *const *shaders, size_t shader_count)
{
	UINT bits = range->type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV ? 128 : 64;
	if (range->base >= bits)
		return 0;

	UINT64 mask[2] = {};
	for (size_t i = 0; i < shader_count; i++) {
		switch (range->type) {
		case D3D12_DESCRIPTOR_RANGE_TYPE_SRV:
			mask[0] |= shaders[i]->srv[0];
			mask[1] |= shaders[i]->srv[1];
			break;
		case D3D12_DESCRIPTOR_RANGE_TYPE_CBV: mask[0] |= shaders[i]->cbv; break;
		default: mask[0] |= shaders[i]->uav; break;
		}
	}
	UINT end = range->base + min(range->count, bits - range->base);
	while (end > range->base) {
		UINT first = (end - 1) & ~63u;
		UINT64 used = mask[first / 64] & (UINT64_MAX >> (first + 64 - end));
		if (used) {
			UINT last = first + std::bit_width(used);
			return last > range->base ? last - range->base : 0;
		}
		end = first;
	}
	return 0;
}

// How many descriptors of a table the draws of the scope can read, from where
// the game set it: the registers the shaders of the pipeline state declare, or
// where they do not tell, up to the end of the furthest range of the root
// signature. False if that has no end.
static bool table_size(UINT parameter, UINT *size, UINT *static_end)
{
	const Dx12RootSignatureInfo *signature = scope->signature;
	const Dx12ShaderStage *stages = scope->compute ? compute_stages : graphics_stages;
	size_t stage_count = scope->compute ? ARRAYSIZE(compute_stages) : ARRAYSIZE(graphics_stages);
	const Dx12ShaderInfo *shaders[DX12_STAGE_COUNT];
	bool declared = scope->pipeline->shaders_known, bounded = true, visible = false;
	UINT whole = 0, read = 0;
	size_t i, shader_count = 0;

	*size = 0;
	*static_end = 0;
	if (!signature || parameter >= signature->parameters.size())
		return false;
	const Dx12RootParameter &table = signature->parameters[parameter];

	for (i = 0; i < stage_count; i++) {
		const Dx12ShaderInfo *shader = scope->shaders[stages[i]];

		if (table.visibility != D3D12_SHADER_VISIBILITY_ALL && table.visibility != visibilities[stages[i]])
			continue;
		visible = true;
		if (!shader)
			continue;
		if (!shader->reflected || shader->unbounded_srv || shader->unmasked)
			declared = false;
		shaders[shader_count++] = shader;
	}
	// For a stage that is none of ours, like a mesh shader
	declared = declared && visible;

	for (const Dx12RootRange &range : table.ranges) {
		// One without an end is left to what the shaders declare, as a
		// volatile one is
		if (!(range.flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE) && range.count != UINT_MAX
		    && range.offset <= UINT_MAX - range.count)
			*static_end = max(*static_end, range.offset + range.count);
		if (range.count == UINT_MAX)
			bounded = false;
		else
			whole = max(whole, range.offset + range.count);

		if (range.type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER)
			declared = false;
		// Nothing of another space is declared where nothing is unmasked
		if (!declared || range.space)
			continue;
		UINT registers = declared_in_range(&range, shaders, shader_count);
		if (registers)
			read = max(read, range.offset + registers);
	}

	if (!declared && !bounded)
		return false;
	*size = max(declared ? read : whole, *static_end);
	return true;
}

// A game may have made its heap as large as a heap can be, leaving no room for
// a reserve of ours (see Dx12DescriptorHeap::mReserve). The copies of its
// tables are then made in a heap of our own that replaces the game's for the
// scope, which takes copying every table the game had set (once a scope, see
// prepare_side_tables). Handed out and pinned to the list as the reserve is.
static ID3D12DescriptorHeap *side_heap;
static Dx12DescriptorArena side_arena(DX12_HEAP_RESERVE);

static bool prepare_side_heap()
{
	D3D12_DESCRIPTOR_HEAP_DESC desc = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, DX12_HEAP_RESERVE, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };

	return side_heap || SUCCEEDED(dx12_shim->device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&side_heap)));
}

static bool side_alloc(UINT count, D3D12_CPU_DESCRIPTOR_HANDLE *cpu, D3D12_GPU_DESCRIPTOR_HANDLE *gpu)
{
	UINT start, increment = dx12_shim_view_increment;

	if (!prepare_side_heap())
		return false;
	if (!side_arena.Alloc(scope->list, count, &start))
		return false;

	*cpu = side_heap->GetCPUDescriptorHandleForHeapStart();
	cpu->ptr += (SIZE_T)start * increment;
	gpu->ptr = side_heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)start * increment;
	return true;
}

bool Dx12ScopeDescriptors(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count,
		D3D12_CPU_DESCRIPTOR_HANDLE *cpu, D3D12_GPU_DESCRIPTOR_HANDLE *gpu, ID3D12DescriptorHeap **heap)
{
	if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
		if (!side_alloc(count, cpu, gpu))
			return false;
		*heap = side_heap;
		return true;
	}

	static ID3D12DescriptorHeap *sampler_heap;
	static Dx12DescriptorArena arena(D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE);
	if (!sampler_heap) {
		D3D12_DESCRIPTOR_HEAP_DESC desc = { type, arena.mSize, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE };
		if (FAILED(dx12_shim->device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&sampler_heap))))
			return false;
	}
	UINT start;
	if (!arena.Alloc(scope->list, count, &start))
		return false;
	UINT increment = dx12_shim->device->GetDescriptorHandleIncrementSize(type);
	cpu->ptr = sampler_heap->GetCPUDescriptorHandleForHeapStart().ptr + (SIZE_T)start * increment;
	gpu->ptr = sampler_heap->GetGPUDescriptorHandleForHeapStart().ptr + (UINT64)start * increment;
	*heap = sampler_heap;
	return true;
}

// Room for a table of size descriptors for root parameter parameter in the
// heap the draw reads views from: the reserve of the game's, or the side heap
// where the game's has none
static bool table_room(UINT size, UINT parameter, D3D12_CPU_DESCRIPTOR_HANDLE *cpu, D3D12_GPU_DESCRIPTOR_HANDLE *gpu)
{
	static bool no_room, no_side_room;
	Dx12DescriptorHeap *heap = scope->list->mState.view_heap;

	if (!heap || !heap->mReserve && heap->mMirror) {
		if (!scope->heaps_changed && (scope->side_impossible || !prepare_side_tables()))
			return false;
		if (!side_alloc(size, cpu, gpu)) {
			stats.table_no_room++;
			log_once(&no_side_room, "Out of descriptors of our own for what mods replace on the game's draws. Some were ignored.");
			return false;
		}
		stats.side_copies++;
	} else if (!heap->AllocReserved(scope->list, size, cpu, gpu)) {
		stats.table_no_room++;
		if (!no_room) {
			no_room = true;
			Dx12DumpNote("*** Out of descriptors for what mods replace on the game's draws. Some were ignored. "
				"(A table of %u for %s parameter %u of a heap of %u with %u more to spare, of which %u are taken by lists not done with them)\n",
				size, scope->compute ? "compute" : "graphics", parameter, heap->mCount, heap->mReserve,
				heap->mArena.mLive);
		}
		return false;
	} else {
		stats.table_copies++;
	}
	stats.table_descriptors += size;
	return true;
}

// Where to write a descriptor for the register so that the next draw reads
// it: in a copy of the table the game set, made the first time the table is
// asked about. NULL if there is no such place.
static D3D12_CPU_DESCRIPTOR_HANDLE* table_descriptor(const Dx12RegisterLocation *location, D3D12_CPU_DESCRIPTOR_HANDLE *descriptor)
{
	static bool no_heap, unbounded;
	const Dx12CmdState *game = &scope->list->mState;
	const Dx12RootArguments *arguments = scope->compute ? &game->compute : &game->graphics;
	Dx12DescriptorHeap *heap = game->view_heap;
	ChangedParameter changed = {};
	UINT64 base, first;
	UINT size, static_end;

	for (auto &existing : scope->parameters) {
		if (existing.parameter == location->parameter) {
			if (location->offset >= existing.size)
				return NULL;
			*descriptor = existing.Descriptor(location->offset, heap->mIncrement);
			return descriptor;
		}
	}

	base = arguments->values[location->parameter];
	if (!heap || !heap->mGpuStart || base < heap->mGpuStart) {
		log_once(&no_heap, "A mod replaces something the game binds through a descriptor heap that is not known. Ignored.");
		return NULL;
	}

	if (!table_size(location->parameter, &size, &static_end)) {
		stats.table_unbounded++;
		log_once(&unbounded, "A mod replaces something the game binds through a descriptor table without an end. Ignored.");
		return NULL;
	}
	// The game need not have a whole table's worth of descriptors where
	// it pointed the table, if its shaders do not read that far
	first = (base - heap->mGpuStart) / heap->mIncrement;
	if (location->offset >= size || first + location->offset >= heap->mCount || static_end > heap->mCount - first)
		return NULL;
	size = (UINT)min((UINT64)size, heap->mCount - first);

	if (!table_room(size, location->parameter, &changed.cpu, &changed.gpu))
		return NULL;
	// A shader-visible table cannot be a CopyDescriptors source. When a
	// pixel patch and a skin draw share it, stage the callback writes once.
	const auto &rays = scope->list->mRays;
	if (!scope->compute && scope->variant && scope->pixel_patch_only && !scope->heaps_changed &&
			!rays.vertex_fetches.empty() && rays.vertex_fetches.back().ordinal == rays.ordinal &&
			!rays.vertex_fetches.back().requests.empty()) {
		const auto &layout = scope->signature->parameters[location->parameter];
		if (layout.visibility == D3D12_SHADER_VISIBILITY_PIXEL && layout.ranges.size() == 1 &&
				layout.ranges.front().count <= 256 && !layout.ranges.front().offset &&
				layout.ranges.front().type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV &&
				(layout.ranges.front().flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE)) {
			D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, size};
			dx12_shim->device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&changed.shadow));
		}
	}
	auto destination = changed.shadow ? changed.shadow->GetCPUDescriptorHandleForHeapStart() : changed.cpu;
	dx12_shim->device->CopyDescriptorsSimple(size, destination, heap->MirrorCpuHandle(base), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

	changed.parameter = location->parameter;
	changed.type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	changed.size = size;
	*descriptor = changed.Descriptor(location->offset, heap->mIncrement);
	scope->parameters.push_back(std::move(changed));
	return descriptor;
}

static bool is_sampler_table(const Dx12RootSignatureInfo *signature, size_t parameter)
{
	const Dx12RootParameter &table = signature->parameters[parameter];

	return table.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE && !table.ranges.empty()
	    && table.ranges[0].type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
}

// Sets the side heap on the list in place of the game's view heap and has the
// list use copies of every table the game had set. Once a scope, before a mod
// changes a table. False if that cannot be done, which is settled before
// anything is taken from the side heap: the scope then replaces nothing the
// game binds through a table.
static bool prepare_side_tables()
{
	static bool no_switch;
	const Dx12CmdState *game = &scope->list->mState;
	const Dx12RootArguments *arguments = scope->compute ? &game->compute : &game->graphics;
	const Dx12RootSignatureInfo *signature = scope->signature;
	ID3D12GraphicsCommandList *list = scope->list->mOrig;
	Dx12DescriptorHeap *heap = game->view_heap;
	ID3D12DescriptorHeap *heaps[ARRAYSIZE(game->heaps)];
	UINT sizes[DX12_MAX_ROOT_ARGUMENTS], static_ends[DX12_MAX_ROOT_ARGUMENTS];
	UINT64 base, first;
	// An untracked heap cannot be replaced without its tables.
	bool found = !heap && game->heap_count == (game->sampler_heap ? 1u : 0u);
	size_t i, count = 0, heap_count = game->heap_count;

	// Its shaders may index whatever heap is set, which the game's own draw
	// in the scope would then read in place of the game's
	if (signature && (signature->flags & D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED)) {
		static bool directly_indexed;

		log_once(&directly_indexed, "A mod replaces something the game binds through a descriptor table of a root signature "
			"whose shaders can index the descriptor heap directly, and the game's heap has no room of ours. Ignored.");
		scope->side_impossible = true;
		return false;
	}
	if (signature)
		count = min(signature->parameters.size(), (size_t)DX12_MAX_ROOT_ARGUMENTS);

	for (i = 0; i < count; i++) {
		sizes[i] = 0;
		if (signature->parameters[i].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || !(arguments->set & (1ull << i))
		    || is_sampler_table(signature, i))
			continue;
		base = arguments->values[i];
		first = 0;
		if (heap)
			first = base >= heap->mGpuStart ? (base - heap->mGpuStart) / heap->mIncrement : heap->mCount;
		// A table none of the shaders read has nothing to copy
		if (!table_size((UINT)i, &sizes[i], &static_ends[i]) || (sizes[i] && (!heap || first >= heap->mCount))
		    || (heap && first < heap->mCount && static_ends[i] > heap->mCount - first)) {
			if (!no_switch) {
				Dx12DumpNote("  (%s parameter %zu of %u descriptors is set to %llu descriptors into a heap of %u)\n",
					scope->compute ? "compute" : "graphics", i, sizes[i], first, heap ? heap->mCount : 0);
			}
			stats.table_unbounded++;
			break;
		}
		if (heap)
			sizes[i] = (UINT)min((UINT64)sizes[i], heap->mCount - first);
	}
	for (size_t j = 0; j < game->heap_count; j++)
		found |= heap && game->heaps[j] == heap->mOrig;
	if (i < count || !found) {
		log_once(&no_switch, "The tables of a draw could not all be copied to a heap of ours for what a mod replaces. Ignored.");
		scope->side_impossible = true;
		return false;
	}

	if (!prepare_side_heap()) {
		scope->side_impossible = true;
		return false;
	}
	for (i = 0; i < count; i++) {
		D3D12_CPU_DESCRIPTOR_HANDLE cpu;

		scope->side_size[i] = sizes[i];
		if (!sizes[i])
			continue;
		if (!side_alloc(sizes[i], &cpu, &scope->side_base[i])) {
			stats.table_no_room++;
			log_once(&no_switch, "Out of descriptors of our own for the tables of a draw to be copied to a heap of ours. Ignored.");
			scope->side_impossible = true;
			return false;
		}
		stats.side_base_copies++;
		stats.table_descriptors += sizes[i];
		dx12_shim->device->CopyDescriptorsSimple(sizes[i], cpu, heap->MirrorCpuHandle(arguments->values[i]), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	}

	for (i = 0; i < game->heap_count; i++)
		heaps[i] = heap && game->heaps[i] == heap->mOrig ? side_heap : game->heaps[i];
	if (!heap)
		heaps[heap_count++] = side_heap;
	list->SetDescriptorHeaps((UINT)heap_count, heaps);
	scope->heaps_changed = true;
	stats.side_switches++;
	// Tables are to be set after the heaps, the sampler ones as they were
	for (i = 0; i < count; i++) {
		UINT64 value;

		if (signature->parameters[i].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || !(arguments->set & (1ull << i)))
			continue;
		if (is_sampler_table(signature, i)) {
			if (!game_table_settable(game, true, arguments->values[i]))
				continue;
			value = arguments->values[i];
		} else if (sizes[i])
			value = scope->side_base[i].ptr;
		else
			// Read by none of the shaders, so anywhere in the heap
			// that is set will do
			value = side_heap->GetGPUDescriptorHandleForHeapStart().ptr;
		set_root_argument(list, scope->compute, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, (UINT)i, value);
	}
	return true;
}

// The copies in the side heap are as large as the shaders of the draw they
// were made for read, and the draws after it in the scope may be made with
// others: a mod's in place of the game's or the other way around. A table
// those read further into is copied again, before a mod changes any. False
// if one cannot be: the draw is then not to be made with the side heap.
static bool grow_side_tables()
{
	const Dx12CmdState *game = &scope->list->mState;
	const Dx12RootArguments *arguments = scope->compute ? &game->compute : &game->graphics;
	const Dx12RootSignatureInfo *signature = scope->signature;
	Dx12DescriptorHeap *heap = game->view_heap;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu;
	D3D12_GPU_DESCRIPTOR_HANDLE gpu;
	UINT64 first;
	UINT size, static_end;
	size_t i, count = signature ? min(signature->parameters.size(), (size_t)DX12_MAX_ROOT_ARGUMENTS) : 0;

	for (i = 0; i < count; i++) {
		if (signature->parameters[i].type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || !(arguments->set & (1ull << i))
		    || is_sampler_table(signature, i))
			continue;
		if (!table_size((UINT)i, &size, &static_end)) {
			stats.table_unbounded++;
			return false;
		}
		if (!size)
			continue;
		if (!heap)
			return false;
		first = arguments->values[i] >= heap->mGpuStart ? (arguments->values[i] - heap->mGpuStart) / heap->mIncrement : heap->mCount;
		// Not in the heap that is known, so nothing to copy it from
		if (first >= heap->mCount || static_end > heap->mCount - first)
			return false;
		size = (UINT)min((UINT64)size, heap->mCount - first);
		if (size <= scope->side_size[i])
			continue;
		if (!side_alloc(size, &cpu, &gpu)) {
			stats.table_no_room++;
			return false;
		}
		stats.side_base_copies++;
		stats.table_descriptors += size;
		dx12_shim->device->CopyDescriptorsSimple(size, cpu, heap->MirrorCpuHandle(arguments->values[i]), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		scope->side_base[i] = gpu;
		scope->side_size[i] = size;
		set_root_argument(scope->list->mOrig, scope->compute, D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, (UINT)i, gpu.ptr);
	}
	return true;
}

// Has the list use the copies of the tables with what the mod has bound
static void bind_changed_tables()
{
	ID3D12GraphicsCommandList *list = scope->list->mOrig;

	for (const ChangedParameter &table : scope->parameters) {
		if (table.shadow)
			dx12_shim->device->CopyDescriptorsSimple(table.size, table.cpu, table.shadow->GetCPUDescriptorHandleForHeapStart(),
				D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		if (table.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE)
			set_root_argument(list, scope->compute, table.type, table.parameter, table.gpu.ptr);
	}
}

// Sets the graphics root signature, an extended one of the game's or NULL for
// the game's own, with what the game had set for its parameters: changing the
// root signature leaves none of them set. Not what a mod changed: called with
// none changed, or before they are set back.
static void use_root_signature(ID3D12RootSignature *signature)
{
	const Dx12CmdState *game = &scope->list->mState;
	const Dx12RootArguments *arguments = &game->graphics;
	const Dx12RootSignatureInfo *info = scope->signature;
	ID3D12GraphicsCommandList *list = scope->list->mOrig;
	size_t i;

	if (signature == scope->root_signature)
		return;
	list->SetGraphicsRootSignature(signature ? signature : arguments->signature);
	if (signature)
		Dx12ShimPin(scope->list, signature);
	scope->root_signature = signature;

	for (i = 0; i < info->parameters.size() && i < DX12_MAX_ROOT_ARGUMENTS; i++) {
		D3D12_ROOT_PARAMETER_TYPE type = info->parameters[i].type;
		UINT64 value = arguments->values[i];

		if (type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
			restore_root_constants(list, *arguments, info->parameters[i], (UINT)i, false);
			continue;
		}
		if (!(arguments->set & (1ull << i)))
			continue;
		if (type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
			bool sampler = is_sampler_table(info, i);

			// As prepare_side_tables and restore_heaps set them
			if (scope->heaps_changed && !sampler)
				value = scope->side_size[i] ? scope->side_base[i].ptr : side_heap->GetGPUDescriptorHandleForHeapStart().ptr;
			else if (!game_table_settable(game, sampler, value))
				continue;
		}
		set_root_argument(list, false, type, (UINT)i, value);
	}
}

static void remember_root_parameter(UINT index, D3D12_ROOT_PARAMETER_TYPE type)
{
	if (!std::ranges::contains(scope->parameters, index, &ChangedParameter::parameter))
		scope->parameters.push_back({index, type});
}

static void root_descriptor(const Dx12RegisterLocation *location, D3D12_ROOT_PARAMETER_TYPE type, UINT64 va)
{
	set_root_argument(scope->list->mOrig, scope->compute, type, location->parameter, va);
	remember_root_parameter(location->parameter, type);
}

static bool locate(Dx12ShaderStage stage, D3D12_DESCRIPTOR_RANGE_TYPE type, UINT slot, Dx12RegisterLocation *location)
{
	const Dx12CmdState *game = &scope->list->mState;
	const Dx12RootArguments *arguments = scope->compute ? &game->compute : &game->graphics;
	const Dx12ShaderInfo *shader = scope->shaders[stage];

	// A root signature has room for the registers of every shader it is
	// used with. What the shader of this draw does not declare it does not
	// read, and giving it that would cost a copy of the table for nothing:
	// IniParams is bound for every draw the engine looks at. A shader of a
	// mod may read a register the game's does not, which the copy of the
	// table may then be too short for if it was made for the game's.
	if (!shader)
		return false;
	if (shader->reflected) {
		switch (type) {
		case D3D12_DESCRIPTOR_RANGE_TYPE_SRV:
			if (!shader->unbounded_srv && slot < 128 && !(shader->srv[slot / 64] & (1ull << (slot % 64))))
				return false;
			break;
		case D3D12_DESCRIPTOR_RANGE_TYPE_CBV:
			if (slot < 64 && !(shader->cbv & (1ull << slot)))
				return false;
			break;
		case D3D12_DESCRIPTOR_RANGE_TYPE_UAV:
			if (slot < 64 && !(shader->uav & (1ull << slot)))
				return false;
			break;
		}
	}

	// Not finding it means the game's shaders do not read the register,
	// so there is nothing to replace
	return scope->signature && Dx12LocateRegister(scope->signature, stage, type, slot, location)
		&& (arguments->set & (1ull << location->parameter));
}

static void apply_shader_resource(Dx12ShaderStage stage, UINT slot, ID3D11ShaderResourceView *srv)
{
	const Dx12ShaderInfo *shader = scope->shaders[stage];
	ShimView *view = ShimViewOf(srv);
	D3D12_CPU_DESCRIPTOR_HANDLE descriptor;
	Dx12RegisterLocation location;

	if (shader && shader->srv_dimension[slot] == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE)
		return;
	// The game's own, put back by a mod that saved it
	if (view->resource->foreign || !view->handle.ptr)
		return;
	if (!locate(stage, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot, &location))
		return;

	if (!location.table) {
		if (view->resource->dimension != D3D11_RESOURCE_DIMENSION_BUFFER) {
			Dx12ScopeUnsupported("to bind a texture where the game binds a buffer by address");
			return;
		}
		if (Dx12ShimUseOnGameList(view->resource, scope->list))
			root_descriptor(&location, D3D12_ROOT_PARAMETER_TYPE_SRV, view->resource->resource->GetGPUVirtualAddress());
		return;
	}

	if (!Dx12ShimUseOnGameList(view->resource, scope->list) || !table_descriptor(&location, &descriptor))
		return;
	dx12_shim->device->CopyDescriptorsSimple(1, descriptor, view->handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	if (stage == DX12_STAGE_PS && scope->list->mRays.TracksMaterials() &&
			view->resource->dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D && slot < 128) {
		const auto *original = scope->pipeline->shaders[stage];
		const auto bit = 1ull << (slot % 64);
		if (original && original->reflected && shader &&
				((shader == original && (original->srv[slot / 64] & bit)) ||
				 (scope->pixel_patch_only && (shader->retained_textures[slot / 64] & bit))))
			scope->list->mRays.BindTexture(scope->list, slot, location.parameter, location.offset, *view);
	}
}

// The form of the mod's shader of the stage that a pipeline of the game is
// made with: a pipeline state is all DXBC or all DXIL. NULL for none.
static const ShimShader* mod_shader_form(const ShimState *mod, Dx12ShaderStage stage)
{
	const ShimShader *shader = ShimShaderOf(mod->stages[stage].shader);

	if (!shader || !shader->dxil_form)
		return shader;
	for (Dx12ShaderStage game_stage : graphics_stages) {
		if (scope->pipeline->shaders[game_stage])
			return scope->pipeline->shaders[game_stage]->dxil ? shader->dxil_form.get() : shader;
	}
	return shader;
}

// The SRVs a DXIL ShaderRegex patch added but IniParams, which is bound for
// every draw. False for none.
static bool patch_added_textures(const UINT64 *added, UINT64 *textures)
{
	int ini_params = G->IniParamsReg;

	textures[0] = added[0];
	textures[1] = added[1];
	if (ini_params >= 0 && ini_params < 128)
		textures[ini_params / 64] &= ~(1ull << (ini_params % 64));
	return textures[0] || textures[1];
}

// A translated effect may read IniParams and use an unbound texture as
// an optional mask. Keep the SRV bits for null descriptor setup in that case.
static const Dx12ShaderInfo* patched_game_shader(const ShimState *mod, Dx12ShaderStage stage, UINT64 *textures)
{
	const ShimStageState *bound = &mod->stages[stage];
	const Dx12ShaderInfo *patched;
	const UINT64 *added;
	UINT word;

	textures[0] = textures[1] = 0;
	const auto materials = stage == DX12_STAGE_PS ? ActiveMaterialSlots(*bound) : MaterialSlots{};
	const bool base_patch = scope->pipeline->filter.dxil_patched_stages & 1u << stage;
	if (!base_patch && !materials.any())
		return NULL;
	patched = DxilGameShader(scope->pipeline->shaders[stage], DxilPatchUse::Draw, &added, materials);
	if (!patched && base_patch && materials.any())
		patched = DxilGameShader(scope->pipeline->shaders[stage], DxilPatchUse::Draw, &added);
	if (!patched || !patch_added_textures(added, textures) || patched->optional_patch_textures)
		return patched;
	for (word = 0; word < ARRAYSIZE(bound->srv_mask); word++) {
		if (bound->srv_mask[word] & (UINT)(textures[word / 2] >> (word % 2 * 32)))
			return patched;
	}
	return NULL;
}

bool Dx12ScopeCanBindSampler(wchar_t shader_type, UINT slot)
{
	Dx12ShaderStage stage;
	Dx12RegisterLocation location;
	if (!scope || scope->compute || !scope->signature || slot >= SHIM_SAMPLER_SLOTS)
		return false;
	switch (shader_type) {
	case L'v': stage = DX12_STAGE_VS; break;
	case L'p': stage = DX12_STAGE_PS; break;
	case L'g': stage = DX12_STAGE_GS; break;
	case L'h': stage = DX12_STAGE_HS; break;
	case L'd': stage = DX12_STAGE_DS; break;
	default: return false;
	}
	if (Dx12LocateRegister(scope->signature, stage, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, slot, &location)
	    || Dx12HasStaticSampler(scope->signature, stage, slot).value_or(true))
		return false;
	const ShimShader *mod_shader = mod_shader_form(dx12_shim->shim_context->mState, stage);
	if (mod_shader && (mod_shader->sampler_used & 1u << slot))
		return true;
	const Dx12ShaderInfo *patched = DxilGameShader(scope->pipeline->shaders[stage], DxilPatchUse::Draw);
	return patched && (patched->samplers & 1u << slot);
}

static bool write_game_acceleration_structures(Dx12ShaderStage stage, const ShimShader *shader)
{
	const auto dimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
	const Dx12RootArguments &arguments = scope->list->mState.graphics;

	for (UINT slot = 0; slot < SHIM_SRV_SLOTS; slot++) {
		if (shader->srv_dimension[slot] != dimension)
			continue;
		if (scope->extension.signature && (scope->extension.extra.srv[stage][slot / 64] & 1ull << (slot % 64)))
			continue;

		Dx12RegisterLocation location;
		if (!scope->signature || !Dx12LocateRegister(scope->signature, stage, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot, &location))
			return false;
		if (scope->signature->parameters[location.parameter].visibility == D3D12_SHADER_VISIBILITY_ALL) {
			for (Dx12ShaderStage other : graphics_stages) {
				const Dx12ShaderInfo *reader = scope->shaders[other];
				if (other == stage || !reader || ((scope->custom_stages & 1u << other) && reader->srv_dimension[slot] == dimension))
					continue;
				if (!reader->reflected || reader->unmasked || reader->unbounded_srv || (reader->srv[slot / 64] & 1ull << (slot % 64)))
					return false;
			}
		}
		if (!location.table) {
			root_descriptor(&location, D3D12_ROOT_PARAMETER_TYPE_SRV, 0);
			continue;
		}
		D3D12_CPU_DESCRIPTOR_HANDLE descriptor;
		if (!(arguments.set & (1ull << location.parameter)) || !table_descriptor(&location, &descriptor)
		    || !Dx12ShimNullSrv((BYTE)dimension, 0, descriptor))
			return false;
	}
	return true;
}

static bool patch_srv_descriptor(Dx12ShaderStage stage, UINT slot, D3D12_CPU_DESCRIPTOR_HANDLE *descriptor)
{
	Dx12RegisterLocation location;
	if (!locate(stage, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot, &location) || !location.table)
		return false;
	if (scope->signature->parameters[location.parameter].visibility == D3D12_SHADER_VISIBILITY_ALL) {
		for (auto other : graphics_stages) {
			const auto *reader = scope->shaders[other];
			if (other != stage && reader && (reader->unmasked || srv_may_be_declared(reader, slot)))
				return false;
		}
	}
	return table_descriptor(&location, descriptor) != nullptr;
}

static bool write_added_srv(const ShimState *mod, Dx12ShaderStage stage, UINT slot, D3D12_CPU_DESCRIPTOR_HANDLE descriptor)
{
	const auto &bound = mod->stages[stage];
	const auto *shader = scope->shaders[stage];
	const BYTE dimension = shader ? shader->srv_dimension[slot] : 0;
	if (dimension != D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE && (bound.srv_mask[slot / 32] & (1u << (slot % 32)))) {
		const auto *view = ShimViewOf(bound.srvs[slot]);
		if (view && dimension && view->desc12.srv.ViewDimension != dimension)
			return false;
		if (view && !view->resource->foreign && view->handle.ptr && Dx12ShimUseOnGameList(view->resource, scope->list)) {
			dx12_shim->device->CopyDescriptorsSimple(1, descriptor, view->handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			scope->bound_srvs[stage].include(slot);
			return true;
		}
	}
	return Dx12ShimNullSrv(dimension, shader ? shader->srv_buffer[slot] : 0, descriptor);
}

static bool write_raw_read(const ShimState *mod, unsigned uav, D3D12_CPU_DESCRIPTOR_HANDLE descriptor)
{
	auto *view = ShimViewOf(mod->om_uavs[uav]);
	D3D12_SHADER_RESOURCE_VIEW_DESC desc = {};
	desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	desc.Format = DXGI_FORMAT_R32_UINT;
	desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	desc.Buffer.NumElements = 1;
	if (view && (!view->raw_words(desc.Buffer.FirstElement, desc.Buffer.NumElements) ||
	    !ShimUploadShadow(view->resource, desc.Buffer.FirstElement * 4, desc.Buffer.NumElements * 4) ||
	    !Dx12ShimUseOnGameList(view->resource, scope->list)))
		return false;
	dx12_shim->device->CreateShaderResourceView(view ? view->resource->resource : nullptr, &desc, descriptor);
	return true;
}

static bool bind_raw_store(const ShimState *mod, unsigned slot, D3D12_CPU_DESCRIPTOR_HANDLE descriptor,
	std::optional<Dx12GameListResources> &writes)
{
	auto *view = ShimViewOf(mod->om_uavs[slot]);
	if (!view)
		return Dx12ShimNullUav(D3D12_UAV_DIMENSION_BUFFER, DX12_BUFFER_RAW, descriptor);
	auto *resource = view->resource;
	D3D12_UNORDERED_ACCESS_VIEW_DESC desc = {};
	desc.Format = DXGI_FORMAT_R32_TYPELESS;
	desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	if (scope->list->mInRenderPass || !resource->resource || !(resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ||
	    !view->raw_words(desc.Buffer.FirstElement, desc.Buffer.NumElements))
		return false;
	// Renaming a backing cannot resolve simultaneous input and output bindings.
	if (ShimResourceOf(mod->ib) == resource || std::ranges::contains(mod->vbs, resource, ShimResourceOf))
		return false;
	for (auto stage : graphics_stages) {
		const auto &bound = mod->stages[stage];
		if (bound.cb_mask && std::ranges::contains(bound.cbs, resource, ShimResourceOf))
			return false;
		for (unsigned word = 0; word < ARRAYSIZE(bound.srv_mask); ++word)
			for (auto mask = bound.srv_mask[word]; mask; mask &= mask - 1)
				if (ShimViewOf(bound.srvs[word * 32 + std::countr_zero(mask)])->resource == resource)
					return false;
	}
	for (auto mask = mod->om_uav_mask & ~(1ull << slot); mask; mask &= mask - 1)
		if (ShimViewOf(mod->om_uavs[std::countr_zero(mask)])->resource == resource)
			return false;
	if (!writes)
		writes.emplace(scope->list);
	if (!writes->Transition(resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
		return false;
	dx12_shim->device->CreateUnorderedAccessView(resource->resource, nullptr, &desc, descriptor);
	return true;
}

// A shader of the mod's reads zeros where the mod set none, as under D3D11,
// and not the game's texture the table has there. Only for those and the
// registers patches added: the game's shaders keep their own textures where a
// mod sets none.
static bool apply_shader_resources(const ShimState *mod, std::optional<Dx12GameListResources> &writes)
{
	D3D12_CPU_DESCRIPTOR_HANDLE descriptor;
	Dx12RegisterLocation location;
	const ShimShader *shader;
	UINT word, mask, slot;
	unsigned long bit;

	for (Dx12ShaderStage stage : graphics_stages) {
		if (!(scope->custom_stages & 1u << stage))
			continue;
		shader = mod_shader_form(mod, stage);
		if (shader->uses_acceleration_structure && !write_game_acceleration_structures(stage, shader)) {
			static bool reported;
			log_once(&reported, "Could not bind null acceleration structures for a mod shader on the game's root signature. The draw uses the game's shaders.");
			return false;
		}

		for (word = 0; word < ARRAYSIZE(mod->stages[stage].srv_unbound); word++) {
			mask = mod->stages[stage].srv_unbound[word] & (UINT)(shader->srv_used[word / 2] >> (word % 2 * 32));
			for (; _BitScanForward(&bit, mask); mask &= mask - 1) {
				slot = word * 32 + bit;
				if (shader->srv_dimension[slot] == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE)
					continue;
				if (locate(stage, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot, &location) && location.table
				    && table_descriptor(&location, &descriptor)
				    && !Dx12ShimNullSrv(shader->srv_dimension[slot], shader->srv_buffer[slot], descriptor))
					return false;
			}
		}
	}

	// Registers a patch added that the game's table covers hold whatever
	// the game's heap has there. Those the mod bound nothing to read zeros.
	for (Dx12ShaderStage stage : graphics_stages) {
		const UINT64 *textures = scope->patched_srvs[stage];

		if (!(scope->patched_stages & 1u << stage))
			continue;
		auto stores = scope->shaders[stage]->uav;
		if (scope->extension.signature)
			stores &= ~scope->extension.extra.uav[stage];
		for (; stores; stores &= stores - 1) {
			slot = std::countr_zero(stores);
			if (stage != DX12_STAGE_PS || !locate(stage, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, slot, &location) || !location.table)
				return false;
			if (scope->signature->parameters[location.parameter].visibility == D3D12_SHADER_VISIBILITY_ALL) {
				for (auto other : graphics_stages) {
					const auto *shader = scope->shaders[other];
					if (stage != other && shader && (!shader->reflected || shader->unmasked || (shader->uav & (1ull << slot))))
						return false;
				}
			}
			if (!table_descriptor(&location, &descriptor) || !bind_raw_store(mod, slot, descriptor, writes))
				return false;
		}
		for (auto [uav, srv] : scope->shaders[stage]->raw_reads) {
			if (scope->extension.signature && (scope->extension.extra.srv[stage][srv / 64] & (1ull << (srv % 64))))
				continue;
			if (!patch_srv_descriptor(stage, srv, &descriptor) || !write_raw_read(mod, uav, descriptor))
				return false;
			if (mod->om_uavs[uav])
				scope->bound_srvs[stage].include(srv);
		}
		for (word = 0; word < ARRAYSIZE(mod->stages[stage].srv_mask); word++) {
			UINT64 required = textures[word / 2];
			if (scope->extension.signature)
				required &= ~scope->extension.extra.srv[stage][word / 2];
			mask = (UINT)(required >> (word % 2 * 32));
			for (; _BitScanForward(&bit, mask); mask &= mask - 1) {
				slot = word * 32 + bit;
				if (std::ranges::contains(scope->shaders[stage]->raw_reads, slot, &Dx12RawRead::srv))
					continue;
				if (!patch_srv_descriptor(stage, slot, &descriptor) || !write_added_srv(mod, stage, slot, descriptor))
					return false;
			}
		}
	}
	return true;
}

// What the mod has bound to the slot, as a view of the game's list. False for
// nothing, or the game's own buffer put back.
static bool constant_buffer_view(UINT slot, const ShimStageState *bound, D3D12_CONSTANT_BUFFER_VIEW_DESC *desc)
{
	UINT size, first;

	if (!(bound->cb_mask & 1u << slot) || ShimResourceOf(bound->cbs[slot])->foreign)
		return false;
	desc->BufferLocation = Dx12ShimGameBufferAddress(bound->cbs[slot], scope->list, &size);
	first = bound->cb_first[slot] * 16;
	if (!desc->BufferLocation || first >= size)
		return false;
	desc->BufferLocation += first;
	// Buffers are padded to what a view needs when they are created
	desc->SizeInBytes = bound->cb_count[slot] ? min((bound->cb_count[slot] * 16 + 255) & ~255u, size - first) : size - first;
	desc->SizeInBytes &= ~255u;
	return desc->SizeInBytes != 0;
}

// The game's own buffer the mod has bound to the slot, as a view of the game's
// list: only where it is in upload memory (Dx12ScopeConstantBuffer), which is
// still what the game wrote for its draw
static bool game_constant_buffer_view(UINT slot, const ShimStageState *bound, D3D12_CONSTANT_BUFFER_VIEW_DESC *desc)
{
	const ShimBuffer *buffer = static_cast<const ShimBuffer*>(bound->cbs[slot]);
	ID3D12Resource *resource;
	Dx12ResourceInfo info;
	UINT64 offset, first, size;

	if (!(bound->cb_mask & 1u << slot) || !buffer->r.foreign || !buffer->r.foreign_va
	    || !Dx12FindBuffer(buffer->r.foreign_va, &resource, &offset) || !Dx12GetResourceInfo(resource, &info))
		return false;
	first = (UINT64)bound->cb_first[slot] * 16;
	size = min(((UINT64)buffer->mDesc.ByteWidth + 255) & ~255ull, info.desc.Width - offset);
	if (first >= size)
		return false;
	size -= first;
	if (bound->cb_count[slot])
		size = min(((UINT64)bound->cb_count[slot] * 16 + 255) & ~255ull, size);
	desc->BufferLocation = buffer->r.foreign_va + first;
	desc->SizeInBytes = (UINT)(size & ~255ull);
	return desc->SizeInBytes != 0;
}

static void clear_root_constants(Dx12ShaderStage stage, UINT slot)
{
	const auto *shader = scope->shaders[stage];
	if (!scope->signature || !shader || (shader->reflected && !(shader->cbv & (1ull << slot))))
		return;

	UINT index;
	if (!Dx12ResolveRootConstants(scope->list->mState, *scope->signature, stage, slot, &index))
		return;
	static constexpr UINT zeros[D3D12_MAX_ROOT_COST] = {};
	const auto &parameter = scope->signature->parameters[index];
	if (scope->compute)
		scope->list->mOrig->SetComputeRoot32BitConstants(index, parameter.constant_count, zeros, 0);
	else
		scope->list->mOrig->SetGraphicsRoot32BitConstants(index, parameter.constant_count, zeros, 0);
	remember_root_parameter(index, parameter.type);
}

static bool apply_constant_buffer(Dx12ShaderStage stage, UINT slot, const ShimStageState *bound)
{
	D3D12_CONSTANT_BUFFER_VIEW_DESC desc;
	D3D12_CPU_DESCRIPTOR_HANDLE descriptor;
	Dx12RegisterLocation location;

	const bool unbound = bound->cb_unbound & (1u << slot);
	if (!locate(stage, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, slot, &location)) {
		if (unbound)
			clear_root_constants(stage, slot);
		return true;
	}
	if (unbound) {
		if (location.table) {
			if (!table_descriptor(&location, &descriptor))
				return false;
			dx12_shim->device->CreateConstantBufferView(nullptr, descriptor);
		} else {
			const auto address = Dx12ShimZeroConstantBufferAddress();
			if (!address)
				return false;
			root_descriptor(&location, D3D12_ROOT_PARAMETER_TYPE_CBV, address);
		}
		return true;
	}
	if (!constant_buffer_view(slot, bound, &desc))
		return true;

	if (!location.table)
		root_descriptor(&location, D3D12_ROOT_PARAMETER_TYPE_CBV, desc.BufferLocation);
	else if (table_descriptor(&location, &descriptor))
		dx12_shim->device->CreateConstantBufferView(&desc, descriptor);
	return true;
}

// Writes the tables the extended root signature of the draw has for the
// registers of the mod's shaders the game's has nothing for, in the order of
// Dx12ExtendedSignature, with what the mod has bound there and null views for
// the rest. False if there is no room for them.
static bool write_extra_tables(const ShimState *mod, D3D12_GPU_DESCRIPTOR_HANDLE *tables, std::optional<Dx12GameListResources> &writes)
{
	const Dx12ExtendedSignature *extension = &scope->extension;
	D3D12_CONSTANT_BUFFER_VIEW_DESC desc;
	D3D12_CPU_DESCRIPTOR_HANDLE cpu;
	const auto &extra = extension->extra;

	for (Dx12ShaderStage stage : graphics_stages) {
		const ShimStageState *bound = &mod->stages[stage];
		if (extension->parameters[stage] < 0)
			continue;

		const UINT size = std::popcount(extra.cbv[stage]) + std::popcount(extra.srv[stage][0])
			+ std::popcount(extra.srv[stage][1]) + std::popcount(extra.uav[stage]);
		if (!table_room(size, extension->parameters[stage], &cpu, &tables[stage]))
			return false;

		for (auto mask = extra.cbv[stage]; mask; mask &= mask - 1) {
			const UINT reg = std::countr_zero(mask);
			// The game's binds nothing there for a buffer of its own to be
			// left in place, as apply_constant_buffer leaves it
			if (reg < SHIM_CBV_SLOTS && (constant_buffer_view(reg, bound, &desc) || game_constant_buffer_view(reg, bound, &desc)))
				dx12_shim->device->CreateConstantBufferView(&desc, cpu);
			else
				dx12_shim->device->CreateConstantBufferView(NULL, cpu);
			cpu.ptr += dx12_shim_view_increment;
		}
		const Dx12ShaderInfo *shader = scope->shaders[stage];
		for (UINT word = 0; word < ARRAYSIZE(extra.srv[stage]); ++word) {
			for (auto mask = extra.srv[stage][word]; mask; mask &= mask - 1) {
				const UINT reg = word * 64 + std::countr_zero(mask);
				if (shader && !shader->raw_reads.empty()) {
					auto binding = std::ranges::find(shader->raw_reads, reg, &Dx12RawRead::srv);
					if (binding != shader->raw_reads.end()) {
						if (!write_raw_read(mod, binding->uav, cpu))
							return false;
						if (mod->om_uavs[binding->uav])
							scope->bound_srvs[stage].include(reg);
						cpu.ptr += dx12_shim_view_increment;
						continue;
					}
				}
				if (!write_added_srv(mod, stage, reg, cpu))
					return false;
				cpu.ptr += dx12_shim_view_increment;
			}
		}
		for (auto mask = extra.uav[stage]; mask; mask &= mask - 1) {
			const UINT reg = std::countr_zero(mask);
			if (stage == DX12_STAGE_PS && (scope->patched_stages & 1u << stage)) {
				if (!bind_raw_store(mod, reg, cpu, writes))
					return false;
			} else if (mod->om_uavs[reg] || !Dx12ShimNullUav(shader ? shader->uav_dimension[reg] : 0, shader ? shader->uav_buffer[reg] : 0, cpu))
				return false;
			cpu.ptr += dx12_shim_view_increment;
		}
	}
	return true;
}

// -----------------------------------------------------------------------------
// Skinning done by a compute shader
//
// Unity skins a mesh on D3D11 with a draw that streams the skinned vertices out
// to a buffer, and that draw is where a mod has its own mesh skinned: it finds
// the bone weights bound as a vertex buffer, binds its own vertices and
// weights and draws as many vertices as it has. On D3D12 the same renderer
// skins with a dispatch that reads vertices (t0) and weights (t1) and writes
// the skinned vertices (u0), a number of them given in a constant buffer (b0).
//
// The engine is shown such a dispatch as that draw, with the compute shader
// for its vertex shader. What a mod draws from there is dispatched with the
// game's shader, the mod's buffers and a buffer of ours to write to that is
// large enough for the mod's vertices, which is then bound wherever a draw of
// the game has the buffer it skins to.

// What the shader takes a thread group to be
const UINT SKIN_GROUP_VERTICES = 64;

struct SkinOutput {
	UINT64 ray_skin;
	UINT64 pending_skin;
	LodIndex lod_index;
	const LodMesh *lod_mesh;
	uint64_t lod_generation;
	std::optional<SkinMesh> texcoord_mesh;
	// Referenced. The vertices as they were last skinned, which draws read.
	ID3D12Resource *buffer;
	UINT64 bytes;
	// Referenced. What they are skinned to the next frame: the game may
	// draw with those of the frame before and skin after that, on one list
	// or on several executed together, and what was read there is in no
	// state to be written.
	ID3D12Resource *spare;
	UINT64 spare_bytes;
	UINT written_frame;
	UINT stride, vertices;
	// Original weights used to produce this skinned output, for legacy vb2 checks.
	UINT64 weights_va, weights_stamp;
	UINT64 weights_serial;
	UINT weights_count, weights_stride;
	uint32_t override_hash;
	// When it was last written or bound
	UINT frame;
	// The game's buffer it stands in for, to notice when the address has
	// passed on to something else
	ID3D12Resource *game;
	UINT64 stamp;
	// The recording that last wrote it, and left it in a state to be read
	Dx12GraphicsCommandList *list;
	UINT list_resets;
};

// By the address of the game's buffer
static std::unordered_map<UINT64, SkinOutput> skin_outputs;
// For the threads recording to tell without the lock whether a vertex buffer
// may be one of those: a bit per address, which stays set until the outputs
// are gone through again
static volatile LONG64 skin_va_filter[64];
static volatile LONG skin_outputs_live;

static UINT skin_filter_bit(UINT64 va)
{
	return (UINT)((va * 0x9e3779b97f4a7c15ull) >> 52);
}

static bool skin_filter_has(UINT64 va)
{
	UINT bit = skin_filter_bit(va);

	return (skin_va_filter[bit >> 6] >> (bit & 63)) & 1;
}

static bool is_skinning_shader(const Dx12ShaderInfo *shader)
{
	return shader && shader->stage == DX12_STAGE_CS && shader->reflected && !shader->unbounded_srv
		&& shader->srv[0] == 7 && !shader->srv[1] && shader->uav == 1 && shader->cbv == 1 && shader->cb_bytes[0] == 4;
}

// A view of count elements that make up a whole buffer says how large they are
static bool skin_view(const Dx12DescriptorSlot *view, UINT count, UINT64 *va, UINT *stride, ID3D12Resource **resource)
{
	UINT64 elements = view->offset + view->size;
	Dx12ResourceInfo info;

	// D3D12_SRV_DIMENSION_BUFFER and D3D12_UAV_DIMENSION_BUFFER are both 1
	if (!view->resource || view->dimension != 1 || view->size != count)
		return false;
	if (!Dx12GetResourceInfo(view->resource, &info) || info.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !info.va)
		return false;
	if (info.desc.Width % elements || info.desc.Width / elements > 2048)
		return false;

	*stride = (UINT)(info.desc.Width / elements);
	*va = info.va + view->offset * *stride;
	if (resource)
		*resource = view->resource;
	return true;
}

// Whether a dispatch with a shader that looks the part is one
static bool resolve_skin(Dx12GraphicsCommandList *list, const Dx12RootSignatureInfo *signature, UINT x, UINT y, UINT z,
		SkinDispatch *skin)
{
	Profiling::Spike::Scope skin_timing(Profiling::Spike::SKIN_RESOLVE);
	const Dx12CmdState *state = &list->mState;
	Dx12DescriptorSlot source, weights, output;
	Dx12RegisterLocation location;
	UINT stride;
	size_t i;

	if (!signature || y != 1 || z != 1)
		return false;
	if (!Dx12ResolveRegister(state, signature, DX12_STAGE_CS, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0, &source)
	    || !Dx12ResolveRegister(state, signature, DX12_STAGE_CS, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, &weights)
	    || !Dx12ResolveRegister(state, signature, DX12_STAGE_CS, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 0, &output))
		return false;

	skin->count = source.size;
	if (!skin->count || x != (skin->count + SKIN_GROUP_VERTICES - 1) / SKIN_GROUP_VERTICES)
		return false;
	if (!skin_view(&source, skin->count, &skin->source_va, &skin->stride, NULL)
	    || !skin_view(&weights, skin->count, &skin->weights_va, &skin->weight_stride, NULL)
	    || !skin_view(&output, skin->count, &skin->output_va, &stride, &skin->output)
	    || stride != skin->stride)
		return false;

	skin->constants_parameter = -1;
	if (Dx12LocateRegister(signature, DX12_STAGE_CS, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, &location))
		return true;
	for (i = 0; i < signature->parameters.size() && i < DX12_MAX_ROOT_ARGUMENTS; i++) {
		const Dx12RootParameter *parameter = &signature->parameters[i];

		if (parameter->type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS && !parameter->space && !parameter->reg) {
			skin->constants_parameter = (int)i;
			return true;
		}
	}
	return false;
}

static void rebuild_skin_filter();
static void forget_unused_skin_outputs();

static void forget_skin_output(UINT64 va)
{
	auto found = skin_outputs.find(va);

	if (found == skin_outputs.end())
		return;
	// The lists that use it have it pinned
	if (found->second.buffer)
		found->second.buffer->Release();
	if (found->second.spare)
		found->second.spare->Release();
	skin_outputs.erase(found);
	rebuild_skin_filter();
}

// What stands in for the game's buffer at the address, if anything does
static SkinOutput* find_skin_output(UINT64 va, bool checking = false)
{
	if (scope && scope->rejected_skin_output == va)
		return nullptr;
	auto found = skin_outputs.find(va);
	ID3D12Resource *resource;
	UINT64 stamp, offset;

	if (found == skin_outputs.end())
		return NULL;
	if (found->second.pending_skin && !checking && (!scope || scope->pending_skin != found->second.pending_skin))
		return nullptr;

	// Taken before asking, see Dx12FindBufferStamp
	stamp = Dx12FindBufferStamp(va);
	if (stamp != found->second.stamp) {
		if (!Dx12FindBuffer(va, &resource, &offset) || resource != found->second.game) {
			forget_skin_output(va);
			return NULL;
		}
		found->second.stamp = stamp;
	}
	return &found->second;
}

// Legacy D3D11 draws expose the skin weights in vb2 even when their vertex
// shader does not consume them. D3D12 does not bind them on the draw; use the
// weights of this draw's skinned vb0 only while that buffer is still valid.
static ID3D11Buffer *skin_blend_for_draw(UINT *stride)
{
	const Dx12ShaderInfo *vs = scope->pipeline->shaders[DX12_STAGE_VS];
	if (!(scope->pipeline->vb_slots & 1) || !vs || !vs->reads_position) return NULL;
	bool position_in_slot_zero = false;
	for (const Dx12InputElement &input : scope->pipeline->input_layout)
		if (input.slot == 0 && !input.per_instance && !input.index && !_stricmp(input.semantic.c_str(), "POSITION"))
			position_in_slot_zero = true;
	if (!position_in_slot_zero) return NULL;
	const D3D12_VERTEX_BUFFER_VIEW &view = scope->list->mState.vertex_buffers[0];
	SkinOutput *output = view.BufferLocation ? find_skin_output(view.BufferLocation) : NULL;
	if (!output || !output->weights_va || !output->weights_count || !output->weights_serial) return NULL;
	UINT64 stamp = Dx12FindBufferStamp(output->weights_va);
	if (stamp != output->weights_stamp) {
		ID3D12Resource *resource;
		Dx12ResourceInfo info;
		UINT64 offset;
		if (!Dx12FindBuffer(output->weights_va, &resource, &offset) ||
		    !Dx12GetResourceInfo(resource, &info) || info.serial != output->weights_serial)
			return NULL;
		output->weights_stamp = stamp;
	}
	Published *entry = publish_buffer(output->weights_va, (UINT64)output->weights_count * output->weights_stride,
	    PUBLISHED_SKIN_BUFFER, output->weights_stride, NULL);
	if (!entry) return NULL;
	*stride = output->weights_stride;
	return static_cast<ShimBuffer*>(entry->resource);
}
// Unity's compute skinning can change normals and tangents before the
// vertices are hashed. An explicit group can identify the mesh by its
// weights instead. The DX11 stream-output description hash only identifies
// the mesh's size, so automatic matching also needs the draw's IB or UV hash.
struct SkinAlias {
	uint32_t position, output;
};
static std::unordered_multimap<uint32_t, SkinAlias> skin_aliases;

// By the hash of the buffer skinned to
static std::unordered_map<uint32_t, std::vector<Dx12SkinCandidate>> explicit_skin_candidates;

struct SkinOutputCandidates {
	std::span<const Dx12SkinCandidate> explicit_candidates;
	std::span<const Dx12SkinCandidateGroupRef> inferred_groups;
};

static SkinOutputCandidates find_skin_candidates(uint32_t output_hash)
{
	SkinOutputCandidates candidates;
	if (const auto found = explicit_skin_candidates.find(output_hash); found != explicit_skin_candidates.end())
		candidates.explicit_candidates = found->second;
	const auto &outputs = G->dx12_inferred_skin_candidates.outputs;
	if (const auto found = outputs.find(output_hash); found != outputs.end())
		candidates.inferred_groups = found->second;
	return candidates;
}

struct SkinNoted {
	uint32_t output_hash, weights_hash;
	UINT vertices, stride;
	UINT64 source_va, weights_va;
	UINT frame;
	uint32_t position = 0;
};
// By the address skinned to
static std::unordered_map<UINT64, SkinNoted> skin_noted;
// These flags select which checks to run. The last writer determines whether
// they apply to a particular draw, even when the address is reused.
struct TrackedSkinOutput {
	UINT frame;
	bool texcoord, skip;
};
static std::unordered_map<UINT64, TrackedSkinOutput> tracked_skin_outputs;
// For draw_is_boring to tell without the lock which draws to look at for that:
// a bit per address. Such a draw may be one the mods have nothing for until
// the mesh is known to be theirs.
static volatile LONG64 skin_noted_filter[64];
static volatile LONG skin_noted_live;
// Stop tracking outputs that haven't been dispatched recently. An active
// mesh can acquire matching bindings when its INI toggles change.
const UINT SKIN_NOTED_IDLE_FRAMES = SkinMeshTracker::idle_frames;

// The weights of the meshes that draws said are the mods', and the hash of the
// vertices they go with
// Stable mesh identity survives rotating skinned-output allocations. Keep
// input and weight addresses too, so equal-sized meshes with equal weight
// contents do not borrow one another's learned position hash.
static std::map<std::tuple<uint32_t, uint32_t, UINT64, UINT64>, uint32_t> skin_learned;
// For skin_is_boring to tell without the lock which vertices those are: a bit
// per address of them. Their dispatch has to be looked at again however much
// it was found to be nothing to the mods before.
static volatile LONG64 skin_learned_filter[64];
static volatile LONG skin_learned_live;

void Dx12GameBufferWritten(Dx12GraphicsCommandList *list, ID3D12Resource *resource, UINT64 offset, UINT64 bytes)
{
	if (!va_filter_has(written_filter, UINT64(resource)))
		return;
	Dx12ShimLock();
	game_buffer_written(list, resource, 0, offset, bytes);
	Dx12ShimUnlock();
}

void Dx12GameBufferCleared(Dx12GraphicsCommandList *list, ID3D12Resource *resource, const Dx12DescriptorSlot &view)
{
	auto range = resource == view.resource ? WrittenView::From(view, view.format == DXGI_FORMAT_R32_TYPELESS ? 4 : 0) : WrittenView{};
	if (Dx12TrackGameWrites())
		Dx12GameBufferWritten(list, resource, range.offset, range.bytes);
	if (list->mRays.TracksCommands())
		list->mRays.Clear(list, resource, range.offset, range.bytes);
}

static void va_filter_add(volatile LONG64 *filter, volatile LONG *live, UINT64 va)
{
	UINT bit = skin_filter_bit(va);

	InterlockedOr64(&filter[bit >> 6], 1ll << (bit & 63));
	InterlockedExchange(live, 1);
}

static void rebuild_noted_filter()
{
	LONG64 filter[ARRAYSIZE(skin_noted_filter)] = {};
	size_t i;

	const auto include = [&](const auto &outputs) {
		for (const auto &entry : outputs) {
			UINT bit = skin_filter_bit(entry.first);
			filter[bit >> 6] |= 1ll << (bit & 63);
		}
	};
	include(skin_noted);
	include(tracked_skin_outputs);
	for (i = 0; i < ARRAYSIZE(filter); i++) {
		if (skin_noted_filter[i] != filter[i])
			InterlockedExchange64(&skin_noted_filter[i], filter[i]);
	}
	InterlockedExchange(&skin_noted_live, !skin_noted.empty() || !tracked_skin_outputs.empty());
	InterlockedExchange(&dx12_tracked_skins_live, !tracked_skin_outputs.empty());
}

static void collect_skin_aliases()
{
	struct SkinBuffers {
		uint32_t position = 0, blend = 0, output = 0, index = 0, texcoord = 0;
		const TextureOverride *position_section = nullptr;
		bool conflicting = false;
	};
	std::map<std::wstring_view, SkinBuffers> buffers;

	skin_aliases.clear();
	explicit_skin_candidates.clear();
	standalone_skin_skips.clear();

	for (const auto &[hash, overrides] : G->mTextureOverrideMap) {
		if (overrides.size() == 1) {
			const auto &section = overrides.front();
			const auto &commands = section.command_list.commands;
			if (!section.has_draw_context_match && commands.size() == 1 && dynamic_cast<SkipCommand*>(commands.front().get()) &&
					section.post_command_list.commands.empty())
				standalone_skin_skips.insert(hash);
		}
		for (const auto &override : overrides) {
			uint32_t SkinBuffers::*role;
			switch (override.dx12_skin_role) {
			case SkinRole::POSITION: role = &SkinBuffers::position; break;
			case SkinRole::BLEND: role = &SkinBuffers::blend; break;
			case SkinRole::OUTPUT: role = &SkinBuffers::output; break;
			case SkinRole::INDEX: role = &SkinBuffers::index; break;
			case SkinRole::TEXCOORD: role = &SkinBuffers::texcoord; break;
			default: continue;
			}
			auto &mesh = buffers[override.dx12_skin_group];
			if (role == &SkinBuffers::position)
				mesh.position_section = &override;
			if (mesh.*role && mesh.*role != hash)
				mesh.conflicting = true;
			mesh.*role = hash;
		}
	}
	const bool track_cache = !standalone_skin_skips.empty();
	if (has_skin_cache_skips.exchange(track_cache) != track_cache)
		dx12_draw_generation++;
	for (const auto &[group, mesh] : buffers) {
		if (mesh.conflicting || !mesh.position)
			continue;
		if (mesh.blend)
			skin_aliases.emplace(mesh.blend, SkinAlias{ mesh.position, mesh.output });
		if (mesh.output && (mesh.index || mesh.texcoord))
			explicit_skin_candidates[mesh.output].push_back({ mesh.position, mesh.index, mesh.texcoord, mesh.position_section });
	}

	const auto &inferred = G->dx12_inferred_skin_candidates;
	if (G->dx12_dump_hashes && !inferred.groups.empty()) {
		size_t candidates = 0, output_links = 0, combinations = 0;
		for (const auto &group : inferred.groups)
			candidates += group.size();
		for (const auto &[output, groups] : inferred.outputs) {
			output_links += groups.size();
			for (const auto &group : groups)
				combinations += inferred.groups[group.group].size();
		}
		Dx12DumpNote("Skinning: %zu inferred candidates, %zu output links, %zu candidate-output combinations\n",
			candidates, output_links, combinations);
	}
}

static void refresh_skin_state()
{
	const auto generation = G->dx12_inferred_skin_candidates.generation;
	// Linking newly loaded shaders advances config_generation without changing the mesh overrides.
	if (skin_config_generation == generation)
		return;

	collect_skin_aliases();
	if (!tracked_skin_outputs.empty()) {
		tracked_skin_outputs.clear();
		forget_unused_skin_outputs();
	}
	dx12_skin_meshes.Reset(generation);
	for (auto noted = skin_noted.begin(); noted != skin_noted.end();) {
		const auto candidates = find_skin_candidates(noted->second.output_hash);
		if (candidates.explicit_candidates.empty() && candidates.inferred_groups.empty()) {
			noted = skin_noted.erase(noted);
		} else {
			noted->second.position = 0;
			++noted;
		}
	}
	rebuild_noted_filter();
	skin_learned.clear();
	for (size_t i = 0; i < ARRAYSIZE(skin_learned_filter); i++)
		InterlockedExchange64(&skin_learned_filter[i], 0);
	InterlockedExchange(&skin_learned_live, 0);

	skin_config_generation = generation;
}

// A complete upload identifies the stream without starting a GPU readback.
static SkinTexcoord skin_buffer_view(UINT64 va, UINT bytes, UINT stride, UINT kind = PUBLISHED_VERTEX_BUFFER)
{
	ID3D12Resource *resource;
	UINT64 offset, serial;
	Dx12BufferHash upload;
	bool own;
	if (!Dx12FindBuffer(va, &resource, &offset, &serial) ||
		!Dx12FindListBufferHash(scope_writes(), resource, offset, &upload, &own) || upload.bytes != bytes)
		return {};
	return {va, serial, bytes, stride, pick_buffer_hash(&upload, nullptr, kind), upload.data_hash};
}

const SkinTexcoord *Dx12SkinTexcoord(const TextureOverride *override)
{
	if (!scope || !scope->skin || dx12_shim->shim_context->mState->vbs[1])
		return nullptr;
	scope->texcoord_override = override;
	if (scope->requested_texcoord)
		return scope->skin_texcoord ? &*scope->skin_texcoord : nullptr;
	scope->requested_texcoord = true;
	refresh_skin_state();
	const auto &skin = *scope->skin;
	if (tracked_skin_outputs.size() >= SkinMeshTracker::limit && !tracked_skin_outputs.contains(skin.output_va))
		return nullptr;
	const auto *weights = publish_buffer(skin.weights_va, UINT64(skin.count) * skin.weight_stride, PUBLISHED_SKIN_BUFFER,
		skin.weight_stride, nullptr);
	if (!weights || !weights->has_data_hash)
		return nullptr;
	const auto source = Dx12BufferSerial(skin.source_va);
	if (!source)
		return nullptr;
	scope->skin_mesh = SkinMesh{skin.source_va, source, skin.weights_va, weights->serial, skin.count, skin.stride,
		skin.weight_stride, weights->data_hash};
	const auto uv = dx12_skin_meshes.Lookup(*scope->skin_mesh, G->frame_no, &scope->unknown_skin);
	if (!uv)
		return nullptr;

	const auto current = skin_buffer_view(uv->va, uv->bytes, uv->stride);
	if (current.serial != uv->serial || !current.SameView(*uv))
		return nullptr;
	scope->skin_texcoord = uv;
	return &*scope->skin_texcoord;
}

static void track_skin_output(ID3D12Resource *resource, UINT64 address, bool texcoord, bool skip)
{
	if (!dx12_tracked_skins_live || !va_filter_has(written_filter, UINT64(resource)))
		va_filter_add(written_filter, &dx12_tracked_skins_live, UINT64(resource));
	auto [it, inserted] = tracked_skin_outputs.try_emplace(address);
	it->second.frame = G->frame_no;
	it->second.texcoord |= texcoord;
	it->second.skip |= skip;
	if (inserted)
		va_filter_add(skin_noted_filter, &skin_noted_live, address);
}

static void record_skin_producer(const SkinDispatch &skin, bool skip)
{
	if (skip && tracked_skin_outputs.size() >= SkinMeshTracker::limit && !tracked_skin_outputs.contains(skin.output_va))
		skip = false;
	if (scope->skin_mesh || skip) {
		track_skin_output(skin.output, skin.output_va, scope->skin_mesh.has_value(), skip);
	} else if (!va_filter_has(written_filter, UINT64(skin.output))) {
		return;
	}
	auto *list = scope->list;
	record_skin_observation(list, {skin_config_generation, skin.output_va, Dx12BufferSerial(skin.output_va),
		UINT64(skin.count) * skin.stride, skin.stride, scope->skin_mesh, false, scope->pending_skin});
	if (skip && list->mSkinObservations.size() <= SkinMeshTracker::limit)
		list->mSkinChecks.push_back({list->mSkinObservations.size() - 1, {Dx12BufferSerial(skin.source_va), skin.source_va},
			scope->skin_capture.original_position});
}

static ID3D12Resource *record_cache_producer(Dx12GraphicsCommandList *list, UINT groups, size_t previous)
{
	using Cache = Dx12RayRecording::CacheDispatch;
	const auto &recorded = list->mRays.cache_dispatches;
	std::optional<Cache> decoded;
	if (recorded.size() == previous) {
		decoded = Dx12RayRecording::SkinCacheSource(list, groups);
		if (!decoded)
			return nullptr;
	} else if (!recorded.back().unique_output) {
		return nullptr;
	}
	const auto &dispatch = decoded ? *decoded : recorded.back();
	const auto &output = dispatch.output;
	const UINT hash = standalone_skin_skips.contains(dispatch.hash_vb) ? dispatch.hash_vb : dispatch.hash_vb_srv;
	if (!dispatch.source.resource || !standalone_skin_skips.contains(hash) ||
			(tracked_skin_outputs.size() >= SkinMeshTracker::limit && !tracked_skin_outputs.contains(output.address)) ||
			list->mSkinObservations.size() >= SkinMeshTracker::limit)
		return nullptr;
	ID3D12Resource *resource;
	UINT64 offset;
	if (!Dx12FindBuffer(output.address, &resource, &offset) || Dx12ResourceSerial(resource) != output.resource)
		return nullptr;
	track_skin_output(resource, output.address, false, true);
	record_skin_observation(list, {skin_config_generation, output.address, output.resource,
		UINT64(dispatch.views[Cache::Output].elements) * 4, 12, std::nullopt});
	list->mSkinChecks.push_back({list->mSkinObservations.size() - 1, dispatch.source, hash, dispatch});
	return resource;
}

static bool reads_float_positions(UINT slot, std::string_view semantic = "POSITION");

static UINT64 *allocate_skin_predicate(Dx12GraphicsCommandList *list)
{
	if (list->mSkinPredicateCount >= SkinMeshTracker::limit)
		return nullptr;
	// A command list owns its predicate slots until reset, including on replay.
	if (!list->mSkinPredicates) {
		const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_UPLOAD};
		const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, SkinMeshTracker::limit * sizeof(UINT64),
			1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
		Microsoft::WRL::ComPtr<ID3D12Resource> page;
		const D3D12_RANGE empty{};
		if (FAILED(dx12_shim->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&page))) ||
				FAILED(page->Map(0, &empty, reinterpret_cast<void**>(&list->mSkinPredicateData))) ||
				!Dx12ShimPin(list, page.Get()))
			return nullptr;
		list->mSkinPredicates = page.Get();
	}
	auto *value = list->mSkinPredicateData + list->mSkinPredicateCount++;
	*value = 0;
	return value;
}

static void set_skin_predicate(Dx12GraphicsCommandList *list, UINT64 *value, D3D12_PREDICATION_OP op)
{
	list->mOrig->SetPredication(list->mSkinPredicates, (value - list->mSkinPredicateData) * sizeof(UINT64), op);
}

static bool pending_skin_matches(const SkinOutput &output, UINT64 address, const SkinTexcoord &view)
{
	auto *list = scope->list;
	if (!G->lod_program || output.lod_generation != G->lod_program->generation || output.written_frame != G->frame_no ||
	    !view.index.hash || list->mSkinObservations.size() >= SkinMeshTracker::limit)
		return false;
	// A list can be reset without submission. Use the most recent overlapping write, not recording order across lists.
	bool local = false;
	const SkinTexcoord *first = nullptr;
	for (auto &event : std::views::reverse(list->mSkinObservations)) {
		if (const auto *uv = std::get_if<SkinTexcoord>(&event.binding)) {
			if (event.pending_skin == output.pending_skin && uv->primary_count)
				first = uv;
			continue;
		}
		if (std::holds_alternative<SkinDraw>(event.binding))
			continue;
		if (event.output_va <= address ? address - event.output_va >= event.bytes :
		    event.output_va - address >= uint64_t(output.weights_count) * output.stride)
			continue;
		if (event.pending_skin != output.pending_skin)
			return false;
		local = true;
		break;
	}
	std::optional<SkinTexcoord> submitted;
	if (!local) {
		if (list->mInRenderPass || (list->mDeferredWrites && list->mDeferredWrites->bound))
			return false;
		submitted = dx12_skin_meshes.PendingView(address, output.pending_skin);
		if (!submitted)
			return false;
		if (submitted->primary_count)
			first = &*submitted;
	}
	if (first && !view.MatchesPrimary(*first))
		return false;
	if (!output.lod_mesh->matches_skin_draw(view.index, view.index_bytes, view.hash, view.bytes, view.stride,
	    output.weights_count, first ? first->primary_count : view.primary_count))
		return false;
	if (local)
		return true;
	// The actual queue and any intervening writes are known only at ExecuteCommandLists.
	scope->skin_predicate = allocate_skin_predicate(list);
	return scope->skin_predicate != nullptr;
}

static std::optional<SkinObservation> check_skin_texcoord(bool indexed, DrawContext &draw)
{
	const auto &call = draw.call_info;
	const auto &pipeline = *scope->pipeline;
	const auto &game = scope->list->mState;
	const auto &position = game.vertex_buffers[0];
	const auto &view = game.vertex_buffers[1];
	const auto tracked = tracked_skin_outputs.find(position.BufferLocation);
	if (!(pipeline.vb_slots & 1) || tracked == tracked_skin_outputs.end())
		return std::nullopt;

	if (!tracked->second.texcoord)
		return std::nullopt;

	std::optional<SkinTexcoord> observed;
	if (indexed && pipeline.reads_skin_texcoord && view.BufferLocation && view.StrideInBytes)
		observed = skin_buffer_view(view.BufferLocation, view.SizeInBytes, view.StrideInBytes);

	if (G->lod_program && observed && observed->hash && !call.FirstVertex && !call.FirstInstance &&
	    call.InstanceCount == 1 && !scope->list->mRays.predicated) {
		const auto &ib = game.index_buffer;
		const auto view = skin_buffer_view(ib.BufferLocation, ib.SizeInBytes, 0, PUBLISHED_INDEX_BUFFER);
		LodIndex index{view.hash, call.FirstIndex, call.IndexCount, call.InstanceCount, Dx12IndexWidth(ib.Format)};
		if (index.covers(view.bytes)) {
			observed->index = index;
			observed->index_va = view.va;
			observed->index_serial = view.serial;
			observed->index_bytes = view.bytes;
			if (!index.first)
				observed->primary_count = index.count;
		}
	}
	// A recorded mismatch affects only this draw until the list is submitted.
	auto *output = find_skin_output(position.BufferLocation, true);
	if (output && output->pending_skin) {
		if (observed && position.StrideInBytes == output->stride && position.SizeInBytes == uint64_t(output->weights_count) * output->stride &&
		    pending_skin_matches(*output, position.BufferLocation, *observed)) {
			scope->pending_skin = output->pending_skin;
			draw.lod_mesh = output->lod_mesh;
			draw.pending_skin = true;
		}
	} else if (output && output->texcoord_mesh) {
		const auto expected = dx12_skin_meshes.Lookup(*output->texcoord_mesh, G->frame_no);
		if (output->lod_mesh && G->lod_program && output->lod_generation == G->lod_program->generation &&
		    expected && observed && expected->SameView(*observed) && expected->index_serial == observed->index_serial &&
		    output->lod_index.hash == observed->index.hash && output->lod_index.width == observed->index.width &&
		    ((!call.FirstIndex && call.IndexCount == expected->primary_count) ||
		     (call.FirstIndex == expected->primary_count && !output->lod_mesh->parts[1].empty() &&
		      (uint64_t(call.FirstIndex) + call.IndexCount) * observed->index.width == observed->index_bytes)))
			draw.lod_mesh = output->lod_mesh;
		else if (output->lod_mesh || !expected || (observed && !expected->SameView(*observed)) ||
		         (output->lod_index.hash && (!observed || output->lod_index != observed->index)))
			scope->rejected_skin_output = position.BufferLocation;
	}
	if (!observed)
		return std::nullopt;
	return SkinObservation{skin_config_generation, position.BufferLocation, Dx12BufferSerial(position.BufferLocation),
		position.SizeInBytes, position.StrideInBytes, *observed, false, scope->pending_skin, scope->skin_predicate};
}

static bool predicate_skin_draw(Dx12GraphicsCommandList *list, bool indexed)
{
	const auto &view = list->mState.vertex_buffers[0];
	const auto tracked = tracked_skin_outputs.find(view.BufferLocation);
	const auto *vs = scope->pipeline->shaders[DX12_STAGE_VS];
	if (tracked == tracked_skin_outputs.end() || !tracked->second.skip || !vs || !(scope->pipeline->vb_slots & 1) ||
			list->mRays.predicated || list->mInRenderPass || scope->mod_draw_submitted || scope->rejected_indices ||
			(scope->vbs_changed & 1) || scope->index_replacement.BufferLocation || scope->game_list == Dx12DrawScope::GameList::Failed ||
			list->mSkinObservations.size() >= SkinMeshTracker::limit)
		return false;
	const bool position = vs->reads_position && reads_float_positions(0);
	const bool checked = indexed && scope->checked_skin_position &&
		(position || (vs->reads_attribute0 && reads_float_positions(0, "ATTRIBUTE")));
	if (!position && !checked)
		return false;
	const auto serial = Dx12BufferSerial(view.BufferLocation);
	if (!serial)
		return false;

	// The final writer and mutable Skin Cache constants are only known at submission.
	auto *hidden = allocate_skin_predicate(list);
	if (!hidden)
		return false;
	record_skin_observation(list, {skin_config_generation, view.BufferLocation, serial, view.SizeInBytes,
		view.StrideInBytes, SkinDraw{hidden, position, checked}});
	set_skin_predicate(list, hidden, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
	return true;
}

static uint32_t skin_output_hash(UINT count, UINT stride)
{
	D3D11_BUFFER_DESC desc = {};

	desc.ByteWidth = count * stride;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_STREAM_OUTPUT;
	return crc32c_hw(0, &desc, sizeof(desc));
}

bool Dx12MatchesSkinOutput(uint32_t output, uint32_t blend)
{
	if (!scope || scope->compute || dx12_shim->shim_context->mState->vbs[SKIN_BLEND_SLOT])
		return false;
	const auto *skin = find_skin_output(scope->list->mState.vertex_buffers[0].BufferLocation);
	return skin && skin->override_hash == blend && skin_output_hash(skin->weights_count, skin->stride) == output;
}

static uint32_t published_hash(ID3D11Resource *resource)
{
	uint32_t hash = 0;

	EnterCriticalSectionPretty(&G->mResourcesLock);
	auto found = G->mResources.find(resource);
	if (found != G->mResources.end())
		hash = found->second.hash;
	LeaveCriticalSection(&G->mResourcesLock);
	return hash;
}

static const LodMesh *discover_skin(const SkinDispatch &skin)
{
	if (!LodProgram::observes_skin(skin.stride, skin.weight_stride) || skin.count < 32 ||
	    UINT64(skin.count) * (skin.stride + 32) > (8u << 20))
		return nullptr;
	ReachKey key{};
	key.stride = skin.stride;
	key.ib_bytes = skin.count * skin.weight_stride;
	key.skin = 1;
	Dx12BufferHash position{}, weights{};
	bool own_position, own_weights;
	if (!Dx12FindBuffer(skin.source_va, &key.vb, &key.vb_offset) ||
	    !Dx12FindBuffer(skin.weights_va, &key.ib, &key.ib_offset) ||
	    !Dx12FindListBufferHash(scope_writes(), key.vb, key.vb_offset, &position, &own_position) ||
	    !Dx12FindListBufferHash(scope_writes(), key.ib, key.ib_offset, &weights, &own_weights) ||
	    position.bytes != uint64_t(skin.count) * skin.stride || weights.bytes != key.ib_bytes ||
	    !position.data_hash || !weights.data_hash)
		return nullptr;
	if (auto match = G->lod_program->skin_mesh(position.data_hash, weights.data_hash, skin.count, skin.stride))
		return *match;
	// Observe the indexed consumer while the input readback is pending.
	Dx12SkinTexcoord(nullptr);
	if (own_position || own_weights)
		return nullptr;
	auto found = reaches.find(key);
	if (found != reaches.end()) {
		auto &reach = found->second;
		reach.frame = dx12_frame;
		if (reach.state == REACH_PENDING)
			return nullptr;
		if (reach.generation == G->lod_program->generation && reach.vb_upload == position.data_hash &&
		    reach.ib_upload == weights.data_hash)
			return reach.mesh;
		reaches.erase(found);
	}
	if (dx12_frame - position.frame < REACH_UPLOAD_AGE || dx12_frame - weights.frame < REACH_UPLOAD_AGE ||
	    pending_reaches.size() >= REACH_MAX_PENDING)
		return nullptr;
	if (reach_frame != dx12_frame) {
		reach_frame = dx12_frame;
		reach_frame_bytes = 0;
	}
	const auto bytes = position.bytes + weights.bytes;
	if (reach_frame_bytes + bytes > REACH_FRAME_BYTES)
		return nullptr;
	auto &reach = reaches[key];
	reach.frame = dx12_frame;
	reach.vb_upload = position.data_hash;
	reach.ib_upload = weights.data_hash;
	reach.generation = G->lod_program->generation;
	if (start_reach(&key, &reach, position.bytes)) {
		reach_frame_bytes += bytes;
		reach.state = REACH_PENDING;
		pending_reaches.push_back({key, reach.in_ring});
	} else {
		reach.state = REACH_FAILED;
	}
	return nullptr;
}

static const TextureOverride *lod_blend(const SkinDispatch &skin)
{
	const auto output = skin_output_hash(skin.count, skin.stride);
	if (scope->list->mRays.predicated ||
	    scope->skin_draw_requested || scope->direct_skin_draw || scope->list->mInRenderPass)
		return nullptr;
	const bool registered = G->lod_program->streams.contains(output);
	const auto *mesh = registered ? nullptr : discover_skin(skin);
	if (!registered && !mesh)
		return nullptr;
	const auto *uv = Dx12SkinTexcoord(nullptr);
	const auto &bones = skin_input(2);
	const auto &view = bones.view;
	if (bones.stride != 64 || view.format != DXGI_FORMAT_UNKNOWN || view.dimension != D3D12_SRV_DIMENSION_BUFFER ||
	    !view.resource || dx12_shim->shim_context->mState->stages[DX12_STAGE_CS].srvs[2])
		return nullptr;
	if (!uv || !uv->index.hash) {
		if (mesh && mesh->bones <= view.size && scope->unknown_skin && scope->skin_mesh)
			scope->lod_mesh = mesh;
		return nullptr;
	}
	const auto ib = skin_buffer_view(uv->index_va, uv->index_bytes, 0, PUBLISHED_INDEX_BUFFER);
	if (ib.serial != uv->index_serial || ib.hash != uv->index.hash)
		return nullptr;
	const auto *shader = scope->pipeline->shaders[DX12_STAGE_CS];
	auto &entry = scope->lod_skin;
	entry = {skin_config_generation, shader ? shader->hash : 0, uv->index, output, uv->hash,
		scope->skin_mesh->weights_hash, skin.stride, uv->stride, skin.weight_stride, 0, 0, 0,
		LodBackend::Dx12, LodSubmission::Skin};
	LodPlan plan{LodDecision::Incompatible};
	if (!mesh) {
		plan = G->lod_program->resolve(entry, view.size);
	} else if (mesh->bones <= view.size && mesh->matches_skin_draw(uv->index, uv->index_bytes, uv->hash,
	           uv->bytes, uv->stride, skin.count, uv->primary_count)) {
		scope->lod_mesh = mesh;
		plan = {LodDecision::Ready, mesh->weights, 1};
	}
	if (DesktopDiagnostics::active.load(std::memory_order_relaxed) & 2) {
		static constexpr const char *reasons[] = {"blend_selected", "incomplete", "incompatible", "ambiguous", "excluded", "budget"};
		DesktopDiagnostics::RecordLod(G->frame_no, entry, reasons[size_t(plan.decision)], plan.candidates);
	}
	return plan.blend;
}

uint32_t Dx12LodBlend(uint32_t checked_uv)
{
	if (!scope)
		return 0;
	if (scope->skin) {
		const auto &state = *dx12_shim->shim_context->mState;
		if (state.vbs[0] || state.vbs[SKIN_BLEND_SLOT] || scope->requested_texcoord || scope->mod_skinned)
			return 0;
		const auto *match = lod_blend(*scope->skin);
		if (!match)
			return 0;
		scope->lod_override = scope->texcoord_override = match;
		return *match->desktop_hash;
	}
	if (scope->compute || !checked_uv)
		return 0;
	const auto *output = find_skin_output(scope->list->mState.vertex_buffers[0].BufferLocation);
	if (!output || !output->lod_index.hash || !output->texcoord_mesh)
		return 0;
	const auto expected = dx12_skin_meshes.Lookup(*output->texcoord_mesh, G->frame_no);
	return expected && expected->hash == checked_uv && expected->index == output->lod_index ? output->override_hash : 0;
}

static void note_skin_candidate(const SkinDispatch *skin, uint32_t output_hash, uint32_t weights_hash)
{
	auto noted = skin_noted.find(skin->output_va);
	if (noted != skin_noted.end()) {
		if (noted->second.output_hash == output_hash && noted->second.weights_hash == weights_hash
		    && noted->second.source_va == skin->source_va && noted->second.weights_va == skin->weights_va)
			return;
		// Another mesh is skinned there now, which the draws to come are
		// of
		skin_noted.erase(noted);
		rebuild_noted_filter();
	}
	const auto candidates = find_skin_candidates(output_hash);
	const auto other_position = [weights_hash](const auto &candidate) { return candidate.position != weights_hash; };
	const auto &groups = G->dx12_inferred_skin_candidates.groups;
	if (!std::ranges::any_of(candidates.explicit_candidates, other_position)
	    && !std::ranges::any_of(candidates.inferred_groups, [&](const auto &group) {
		return std::ranges::any_of(groups[group.group], other_position);
	}))
		return;
	// Not to grow without end on a game that skins to ever new places
	if (skin_noted.size() >= 4096)
		return;
	skin_noted[skin->output_va] = { output_hash, weights_hash, skin->count, skin->stride, skin->source_va, skin->weights_va, G->frame_no };
	va_filter_add(skin_noted_filter, &skin_noted_live, skin->output_va);
}

// Before the engine looks at a dispatch that skins to where a mesh was noted,
// which need not get as far as note_skin_candidate: if it is of another mesh,
// mod's or not, the draws to come are of that one
static void forget_noted_other(const SkinDispatch *skin)
{
	auto noted = skin_noted.find(skin->output_va);

	if (noted == skin_noted.end())
		return;
	if (noted->second.source_va == skin->source_va && noted->second.weights_va == skin->weights_va
	    && noted->second.output_hash == skin_output_hash(skin->count, skin->stride)) {
		noted->second.frame = G->frame_no;
		return;
	}
	skin_noted.erase(noted);
	rebuild_noted_filter();
}

static void set_skin_vertex_hash(Published *vertices, uint32_t hash)
{
	if (vertices->hash == hash)
		return;
	set_resource_hash(vertices->resource, D3D11_RESOURCE_DIMENSION_BUFFER, hash, vertices->data_hash, NULL);
	vertices->hash = hash;
}

static void alias_skin_vertices(Published *vertices, const SkinDispatch *skin)
{
	Published *weights;
	uint32_t hash, weights_hash, position = 0;
	bool learned = false;

	if (scope->direct_skin_draw || scope->checking_native_skin_weights) {
		set_skin_vertex_hash(vertices, vertices->unaliased_hash);
		return;
	}
	refresh_skin_state();
	if (skin_aliases.empty() && explicit_skin_candidates.empty() && G->dx12_inferred_skin_candidates.outputs.empty())
		return;

	hash = vertices->unaliased_hash;
	if (G->mTextureOverrideMap.count(hash))
		return;
	weights = publish_buffer(skin->weights_va, (UINT64)skin->count * skin->weight_stride, PUBLISHED_SKIN_BUFFER, skin->weight_stride, NULL);
	if (!weights) {
		set_skin_vertex_hash(vertices, hash);
		return;
	}
	weights_hash = published_hash(weights->resource);
	const uint32_t output_hash = skin_output_hash(skin->count, skin->stride);
	const auto [first, end] = skin_aliases.equal_range(weights_hash);
	for (auto alias = first; alias != end; ++alias) {
		if (alias->second.position == weights_hash || (alias->second.output && alias->second.output != output_hash))
			continue;
		if (position && position != alias->second.position) {
			position = 0;
			break;
		}
		position = alias->second.position;
	}
	if (!position) {
		// What has no hash of its contents goes by 0, which every other
		// such mesh would be taken for
		if (!weights->has_data_hash) {
			set_skin_vertex_hash(vertices, hash);
			return;
		}
		auto learned_alias = skin_learned.find({ weights_hash, output_hash, skin->source_va, skin->weights_va });
		if (learned_alias == skin_learned.end()) {
			set_skin_vertex_hash(vertices, hash);
			note_skin_candidate(skin, output_hash, weights_hash);
			return;
		}
		position = learned_alias->second;
		learned = true;
		const auto direct = G->mTextureOverrideMap.find(weights_hash);
		if (direct != G->mTextureOverrideMap.end() && std::ranges::any_of(direct->second, [](const auto &entry) {
			return !entry.command_list.commands.empty() || !entry.post_command_list.commands.empty();
		})) {
			scope->learned_skin_hash = position;
			dx12_skin_variable_tracking = true;
		}
	}

	if (vertices->hash != position) {
		set_skin_vertex_hash(vertices, position);
		++stats.skin_aliased;
	}
	if (G->dx12_dump_hashes) {
		static std::unordered_set<UINT64> noted;

		if (noted.size() < 400 && noted.insert((UINT64)hash << 32 | position).second) {
			Dx12DumpNote("Skinning: the vertices that would have been hashed as %08x go by %08x, the hash a mod has for those skinned with "
				"the weights of hash %08x%s\n", hash, position, weights_hash,
				learned ? ", as a draw of what was skinned told" : "");
		}
	}
}

static void note_direct_skin_override(const SkinDispatch *skin)
{
	const auto *override = scope->skin_draw_override;
	if (!override || !override->desktop_hash || scope->direct_skin_draw)
		return;

	refresh_skin_state();
	if (explicit_skin_candidates.empty() && G->dx12_inferred_skin_candidates.outputs.empty() && skin_learned.empty())
		return;

	UINT stride;
	auto *weights = Dx12ScopeVertexBuffer(SKIN_BLEND_SLOT, &stride);
	if (!weights || published_hash(weights) != *override->desktop_hash)
		return;

	scope->direct_skin_draw = true;
	dx12_skin_variable_tracking = false;
	// The exact match owns the rendered mesh. Drop variable writes made by
	// the inferred match unless a later command assigned the same variable.
	for (const auto &[value, original] : scope->inferred_skin_variables) {
		LogVariableWrite(value);
		*value = original;
	}
	scope->inferred_skin_variables.clear();
	if (skin_learned.erase({ *override->desktop_hash, skin_output_hash(skin->count, skin->stride), skin->source_va, skin->weights_va })) {
		if (G->analyse_frame)
			scope->skin_capture.position = scope->skin_capture.original_position;
		auto *vertices = publish_buffer(skin->source_va, (UINT64)skin->count * skin->stride,
			PUBLISHED_SKIN_BUFFER, skin->stride, NULL);
		if (vertices)
			set_skin_vertex_hash(vertices, vertices->unaliased_hash);
	}
}

static bool skin_candidate_fits(const SkinNoted &noted, const Dx12SkinCandidate &candidate, UINT capacity_bytes)
{
	return candidate.position != noted.weights_hash
		&& (!candidate.native_weights || candidate.vertices <= noted.vertices)
		&& (!capacity_bytes || candidate.vertices <= capacity_bytes / noted.stride);
}

static bool matches_skin_group(const Dx12SkinCandidate &candidate, const TextureOverride &override, SkinRole role)
{
	return override.dx12_skin_role == role && override.dx12_skin_group == candidate.override->dx12_skin_group;
}

// With the scope of a draw the engine looked at open: whether it draws what a
// dispatch noted by note_skin_candidate skinned, with the index buffer or
// texture coordinates of a mod for meshes of that many vertices
static void confirm_skin_candidate(bool indexed, DrawCallInfo *draw)
{
	struct MatchStrength {
		int shared_directories = 0;
		uint64_t spare_vertices = UINT64_MAX;

		bool operator<(const MatchStrength &other) const {
			if (shared_directories != other.shared_directories)
				return shared_directories < other.shared_directories;
			return spare_vertices > other.spare_vertices;
		}
		bool operator==(const MatchStrength &) const = default;
	};
	const Dx12CmdState *game = &scope->list->mState;
	uint32_t ib = 0, texcoord = 0, position = 0;
	bool ib_asked = false, texcoord_asked = false;
	std::map<uint32_t, MatchStrength> index_positions, texcoord_positions;
	std::set<uint32_t> positions_on_weights;
	TextureOverrideMatches index_matches, texcoord_matches;
	const auto &filter = scope->pipeline->filter;
	const bool checks_known = filter.only_checks && filter.generation == (LONG)config_generation
		&& filter.override_generation == G->shader_override_generation;
	DXGI_FORMAT format;
	UINT stride;

	auto noted = skin_noted.find(game->vertex_buffers[0].BufferLocation);
	if (noted == skin_noted.end() || noted->second.position)
		return;
	const auto candidates = find_skin_candidates(noted->second.output_hash);
	const auto consider = [&](const Dx12SkinCandidate &candidate, uint32_t output_capacity_bytes) {
		// A weight override already runs on vb2; aliasing vb0 to it could run it twice.
		if (!skin_candidate_fits(noted->second, candidate, output_capacity_bytes))
			return;
		uint64_t spare_output_vertices = UINT64_MAX;
		if (output_capacity_bytes)
			spare_output_vertices = output_capacity_bytes / noted->second.stride - candidate.vertices;
		if (candidate.ib && indexed && !ib_asked) {
			ID3D11Buffer *buffer = Dx12ScopeIndexBuffer(&format);

			ib = buffer ? published_hash(buffer) : 0;
			if (ib)
				find_texture_override_for_hash(ib, &index_matches, draw);
			ib_asked = true;
		}
		if (candidate.texcoord && !texcoord_asked) {
			ID3D11Buffer *buffer = Dx12ScopeVertexBuffer(1, &stride);

			texcoord = buffer ? published_hash(buffer) : 0;
			if (texcoord)
				find_texture_override_for_hash(texcoord, &texcoord_matches, draw);
			texcoord_asked = true;
		}
		const auto applies = [&](TextureOverrideMatches &matches, bool unchecked_slot, SkinRole explicit_role) {
			if (!candidate.binding)
				return std::ranges::any_of(matches, [&](const auto *entry) {
					return matches_skin_group(candidate, *entry, explicit_role);
				});
			if (std::ranges::find(matches, candidate.override) == matches.end())
				return false;
			if (std::ranges::find(scope->skin_draw_bindings, SkinBindingSource{ candidate.override, candidate.binding })
			    != scope->skin_draw_bindings.end())
				return true;
			// Some passes never check this slot. Only a direct, unconditional
			// binding in an override that matches the draw can identify it there.
			return scope->skin_draw_submitted && checks_known && unchecked_slot && candidate.unconditional;
		};
		const bool index_applies = ib && candidate.ib == ib && applies(index_matches, !filter.ib, SkinRole::INDEX);
		const bool texcoord_applies = texcoord && candidate.texcoord == texcoord
			&& applies(texcoord_matches, !(filter.vbs & 2), SkinRole::TEXCOORD);
		if (candidate.original_position == noted->second.weights_hash && (index_applies || texcoord_applies)) {
			positions_on_weights.insert(candidate.position);
			return;
		}
		const MatchStrength strength = { candidate.shared_directory, (std::min)(candidate.spare_uv_vertices, spare_output_vertices) };
		if (index_applies) {
			auto &match = index_positions[candidate.position];
			match = (std::max)(match, strength);
		}
		if (texcoord_applies) {
			auto &match = texcoord_positions[candidate.position];
			match = (std::max)(match, strength);
		}
	};
	for (const auto &candidate : candidates.explicit_candidates)
		consider(candidate, 0);
	const auto &groups = G->dx12_inferred_skin_candidates.groups;
	for (const auto &group : candidates.inferred_groups)
		for (const auto &candidate : groups[group.group])
			consider(candidate, group.capacity_bytes);
	const auto &positions = index_positions.empty() ? texcoord_positions : index_positions;
	MatchStrength best = { -1 };
	for (const auto &[candidate, strength] : positions) {
		if (positions_on_weights.contains(candidate))
			continue;
		auto score = strength;
		if (!index_positions.empty() && !texcoord_positions.empty()) {
			const auto uv = texcoord_positions.find(candidate);
			if (uv == texcoord_positions.end())
				continue;
			score.shared_directories += uv->second.shared_directories;
			score.spare_vertices = (std::min)(score.spare_vertices, uv->second.spare_vertices);
		}
		if (best < score) {
			best = score;
			position = candidate;
		} else if (score == best) {
			position = 0;
		}
	}
	// Another draw of it may be the one, as of a pass that the mods have
	// left alone
	if (!position)
		return;

	const auto mesh = std::make_tuple(noted->second.weights_hash, noted->second.output_hash,
			noted->second.source_va, noted->second.weights_va);
	if (skin_learned.size() >= 4096 && !skin_learned.contains(mesh))
		return;
	skin_learned[mesh] = position;
	// More draws may use this output address before a dispatch has skinned the mod.
	noted->second.position = position;
	va_filter_add(skin_learned_filter, &skin_learned_live, noted->second.source_va);
	if (G->dx12_dump_hashes) {
		Dx12DumpNote("Skinning: a draw of the vertices skinned with the weights of hash %08x had the index buffer %08x and texture "
			"coordinates %08x, which make them those of hash %08x\n", noted->second.weights_hash, ib, texcoord, position);
	}
}

static void expire_skin_candidates()
{
	bool expired = std::erase_if(tracked_skin_outputs, [](const auto &entry) {
		return G->frame_no - entry.second.frame > SKIN_NOTED_IDLE_FRAMES;
	}) != 0;
	if (expired)
		forget_unused_skin_outputs();

	for (auto i = skin_noted.begin(); i != skin_noted.end();) {
		if (G->frame_no - i->second.frame > SKIN_NOTED_IDLE_FRAMES) {
			i = skin_noted.erase(i);
			expired = true;
		} else {
			++i;
		}
	}
	if (expired)
		rebuild_noted_filter();
}

static bool skin_output_at(UINT64 va)
{
	SkinOutput *output = skin_outputs.empty() ? NULL : find_skin_output(va);

	return output && output->vertices;
}

// 0 if nothing stands in for the game's buffer at the address
static UINT64 skin_output_bytes(UINT64 va)
{
	SkinOutput *output = skin_outputs.empty() ? NULL : find_skin_output(va);

	return output ? (UINT64)output->vertices * output->stride : 0;
}

Dx12GraphicsCommandList* Dx12ScopeGameList(const ShimResource *resource)
{
	if (!scope || (scope->compute && !scope->skin))
		return nullptr;
	if (resource && scope->game_list == Dx12DrawScope::GameList::Inactive) {
		const bool game_input = !scope->compute && resource->foreign &&
			(resource->skin_va || resource->dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D);
		if (game_input || resource->game_write_frame == (UINT64)G->frame_no.load() + 1)
			scope->game_list = Dx12DrawScope::GameList::Active;
	}
	return scope->game_list != Dx12DrawScope::GameList::Inactive ? scope->list : nullptr;
}

Dx12GraphicsCommandList* Dx12ScopeShaderList(const ShimState &state, Dx12ShaderStage index)
{
	// A Vulkan draw can dispatch through the D3D12 shim without a D3D12 game list.
	if (!scope)
		return nullptr;
	if (auto *list = Dx12ScopeGameList())
		return list;
	const auto &stage = state.stages[index];
	const auto *shader = ShimShaderOf(stage.shader);
	if (!shader)
		return nullptr;
	for (UINT mask = shader->cbv_used; mask; mask &= mask - 1) {
		if (auto *list = Dx12ScopeGameList(ShimResourceOf(stage.cbs[std::countr_zero(mask)])))
			return list;
	}
	for (UINT word = 0; word < ARRAYSIZE(shader->srv_used); word++) {
		for (UINT64 mask = shader->srv_used[word]; mask; mask &= mask - 1) {
			UINT slot = word * 64 + std::countr_zero(mask);
			const auto *view = ShimViewOf(stage.srvs[slot]);
			if (!view)
				continue;
			if (scope->skin && view->resource->foreign &&
				static_cast<ShimShaderResourceView*>(stage.srvs[slot])->skin_slot < ARRAYSIZE(scope->skin_inputs)) {
				scope->game_list = Dx12DrawScope::GameList::Active;
				return scope->list;
			}
			if (auto *list = Dx12ScopeGameList(view->resource))
				return list;
		}
	}
	const bool compute = index == DX12_STAGE_CS;
	const auto &uavs = compute ? state.cs_uavs : state.om_uavs;
	for (UINT64 mask = shader->uav_used & (compute ? state.cs_uav_mask : state.om_uav_mask); mask; mask &= mask - 1) {
		const auto *view = ShimViewOf(uavs[std::countr_zero(mask)]);
		if (auto *list = Dx12ScopeGameList(view->resource))
			return list;
	}
	return nullptr;
}

static bool game_list_bindings_fixed()
{
	return scope->list->mInRenderPass || scope->list->mBundle;
}

bool Dx12ScopeGameListReady()
{
	if (scope->game_list == Dx12DrawScope::GameList::Failed)
		return false;
	if (game_list_bindings_fixed()) {
		Dx12ScopeUnsupported("to change targets, copy or dispatch inside a native render pass or bundle");
		Dx12ScopeGameListFailed();
		return false;
	}
	return true;
}

void Dx12ScopeGameListFailed()
{
	if (scope->game_list != Dx12DrawScope::GameList::Failed)
		DesktopDiagnostics::Record(G->frame_no, {"draw", "game_list_failed", scope->list});
	scope->game_list = Dx12DrawScope::GameList::Failed;
}

void Dx12ScopeFailedUavs(ID3D11UnorderedAccessView *const *uavs, UINT64 used, bool on_game_list)
{
	for (; used; used &= used - 1) {
		auto *view = ShimViewOf(uavs[std::countr_zero(used)]);
		if (!view)
			continue;
		if (!view->resource->foreign && view->resource->dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
			view->set_incomplete(true);
		else if (on_game_list)
			Dx12ScopeGameListFailed();
	}
}

ID3D12Resource* Dx12ScopeSkinSource(UINT64 va, UINT64 *bytes)
{
	SkinOutput *output = find_skin_output(va);
	if (!output || !output->vertices || output->written_frame != G->frame_no) {
		static bool reported;
		log_once(&reported, "A mod tried to read skinned vertices before its mesh was skinned this frame.");
		return nullptr;
	}
	Dx12ShimPin(scope->list, output->buffer);
	output->frame = dx12_frame;
	*bytes = (UINT64)output->vertices * output->stride;
	return output->buffer;
}

ID3D12Resource* Dx12ScopeSkinInput(ID3D11ShaderResourceView *srv, UINT64 *offset, UINT64 *bytes)
{
	auto *source = static_cast<ShimShaderResourceView*>(srv);
	if (!scope || !scope->skin || source->skin_slot >= ARRAYSIZE(scope->skin_inputs))
		return nullptr;
	const auto &input = skin_input(source->skin_slot);
	const auto &view = input.view;
	if (!view.resource || view.dimension != D3D12_SRV_DIMENSION_BUFFER || !view.size ||
		view.offset != source->mDesc.Buffer.FirstElement || view.size != source->mDesc.Buffer.NumElements ||
		view.format != source->mDesc.Format)
		return nullptr;
	auto *entry = publish_resource(view.resource);
	if (!entry || entry->resource != source->v.resource11)
		return nullptr;
	const UINT stride = view.format ? dxgi_format_size((DXGI_FORMAT)view.format) : input.stride;
	if (!stride || view.offset + view.size > entry->desc.Width / stride)
		return nullptr;
	*offset = view.offset * stride;
	*bytes = UINT64(view.size) * stride;
	return view.resource;
}

// After outputs were taken out, so that the threads recording do not stop for
// the addresses of those
static void rebuild_skin_filter()
{
	LONG64 filter[ARRAYSIZE(skin_va_filter)] = {};
	size_t i;

	for (const auto &output : skin_outputs) {
		UINT bit = skin_filter_bit(output.first);

		filter[bit >> 6] |= 1ll << (bit & 63);
	}

	// A word at a time: each has the bits of what is left before and after
	for (i = 0; i < ARRAYSIZE(filter); i++) {
		if (skin_va_filter[i] != filter[i])
			InterlockedExchange64(&skin_va_filter[i], filter[i]);
	}
	InterlockedExchange(&skin_outputs_live, (LONG)skin_outputs.size());
}

static void forget_unused_skin_outputs()
{
	bool removed = false;

	for (auto j = skin_outputs.begin(); j != skin_outputs.end();) {
		if (dx12_frame - j->second.frame > 600 ||
			(j->second.texcoord_mesh && !tracked_skin_outputs.contains(j->first))) {
			if (j->second.buffer)
				j->second.buffer->Release();
			if (j->second.spare)
				j->second.spare->Release();
			j = skin_outputs.erase(j);
			removed = true;
		} else {
			++j;
		}
	}
	if (removed)
		rebuild_skin_filter();
}

// A constant buffer holding nothing but a number of vertices. There are as
// many of these as meshes of different sizes that mods have skinned, and they
// are kept: a game list may use one at any time.
static std::unordered_map<UINT, UINT64> skin_count_vas;
static BYTE *skin_count_page;
static UINT64 skin_count_page_va;
static UINT skin_count_page_used;
const UINT SKIN_COUNT_PAGE_SIZE = 65536;
const UINT SKIN_COUNT_SIZE = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;

static UINT64 skin_count_va(UINT vertices)
{
	D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_UPLOAD };
	D3D12_RESOURCE_DESC desc = {};
	D3D12_RANGE no_read = {};
	ID3D12Resource *page;
	BYTE *cpu;
	UINT64 va;

	auto found = skin_count_vas.find(vertices);
	if (found != skin_count_vas.end())
		return found->second;

	if (!skin_count_page || skin_count_page_used + SKIN_COUNT_SIZE > SKIN_COUNT_PAGE_SIZE) {
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = SKIN_COUNT_PAGE_SIZE;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		if (FAILED(dx12_shim->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_GENERIC_READ, NULL, IID_PPV_ARGS(&page))))
			return 0;
		if (FAILED(page->Map(0, &no_read, (void**)&cpu))) {
			page->Release();
			return 0;
		}
		skin_count_page = cpu;
		skin_count_page_va = page->GetGPUVirtualAddress();
		skin_count_page_used = 0;
	}

	cpu = skin_count_page + skin_count_page_used;
	memset(cpu, 0, SKIN_COUNT_SIZE);
	memcpy(cpu, &vertices, sizeof(vertices));
	va = skin_count_page_va + skin_count_page_used;
	skin_count_page_used += SKIN_COUNT_SIZE;
	skin_count_vas[vertices] = va;
	return va;
}

// Has the dispatch read or write elements of a buffer of ours through a t or
// u register
static bool skin_bind_buffer(UINT reg, bool uav, ID3D12Resource *resource, UINT64 first, UINT elements, UINT stride, DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN)
{
	D3D12_DESCRIPTOR_RANGE_TYPE type = uav ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
	D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
	D3D12_CPU_DESCRIPTOR_HANDLE descriptor;
	Dx12RegisterLocation location;

	if (!locate(DX12_STAGE_CS, type, reg, &location))
		return false;

	if (!location.table) {
		root_descriptor(&location, uav ? D3D12_ROOT_PARAMETER_TYPE_UAV : D3D12_ROOT_PARAMETER_TYPE_SRV,
			resource->GetGPUVirtualAddress() + first * stride);
		return true;
	}

	if (!table_descriptor(&location, &descriptor))
		return false;
	if (uav) {
		uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uav_desc.Buffer.FirstElement = first;
		uav_desc.Buffer.NumElements = elements;
		uav_desc.Buffer.StructureByteStride = stride;
		dx12_shim->device->CreateUnorderedAccessView(resource, NULL, &uav_desc, descriptor);
	} else {
		srv_desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv_desc.Buffer.FirstElement = first;
		srv_desc.Buffer.NumElements = elements;
		srv_desc.Format = format;
		if (format == DXGI_FORMAT_UNKNOWN)
			srv_desc.Buffer.StructureByteStride = stride;
		else if (format == DXGI_FORMAT_R32_TYPELESS)
			srv_desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		dx12_shim->device->CreateShaderResourceView(resource, &srv_desc, descriptor);
	}
	return true;
}

static ID3D11Buffer *rigid_weights_copy(ID3D11Buffer *buffer);
static void forget_rigid_weights_copies();

// The vertex buffer a mod bound to the slot in place of what the dispatch
// reads through the register. What a mod left alone stays the game's: true
// unless the mod's cannot be used.
static bool skin_bind_mod_buffer(UINT reg, UINT slot, UINT stride, UINT vertices)
{
	const ShimState *mod = dx12_shim->shim_context->mState;
	ID3D11Buffer *buffer = mod->vbs[slot];
	ID3D12Resource *resource;
	UINT64 offset;
	UINT size, start = mod->vb_offsets[slot];

	const auto *mesh = scope->lod_mesh;
	if (scope->pending_skin) {
		auto &input = *mesh->vertex_buffers[slot];
		input.Substantiate(dx12_shim->shim_device, D3D11_BIND_VERTEX_BUFFER, D3D11_RESOURCE_MISC_FLAG(0));
		if (!input.resource || input.is_null || input.offset || input.stride != stride)
			return false;
		buffer = static_cast<ID3D11Buffer *>(input.resource);
		start = 0;
	} else if (reg == 1 && mesh && mesh->corrected && scope->skin_draw_override == mesh->weights) {
		if (!buffer || buffer != mesh->skin->weights->resource || start || stride != 32)
			return false;
		auto &weights = *mesh->corrected;
		weights.Substantiate(dx12_shim->shim_device, D3D11_BIND_VERTEX_BUFFER, D3D11_RESOURCE_MISC_FLAG(0));
		if (!weights.resource || weights.is_null)
			return false;
		buffer = static_cast<ID3D11Buffer *>(weights.resource);
	}
	if (!buffer || ShimResourceOf(buffer)->foreign)
		return true;
	if (reg == 1 && stride == 4 && mod->vb_strides[slot] == 8) {
		buffer = rigid_weights_copy(buffer);
		if (!buffer || start % 8)
			return false;
		start /= 2;
	}
	if (!Dx12ShimGameBufferView(buffer, scope->list, stride, &resource, &offset, &size))
		return false;
	// The shader reads whole elements from the start of a view
	if (start >= size || (offset + start) % stride || size - start < stride)
		return false;

	return skin_bind_buffer(reg, false, resource, (offset + start) / stride, min(vertices, (size - start) / stride), stride);
}

static bool skin_bind_mod_bones()
{
	const auto &stage = dx12_shim->shim_context->mState->stages[DX12_STAGE_CS];
	const auto *view = ShimViewOf(stage.srvs[2]);
	if (!view || view->resource->foreign)
		return true;
	const auto &desc = view->desc12.srv;
	if (desc.ViewDimension != D3D12_SRV_DIMENSION_BUFFER || view->incomplete())
		return false;
	const auto &input = skin_input(2);
	const auto format = (DXGI_FORMAT)input.view.format;
	const UINT element = desc.Buffer.StructureByteStride ? desc.Buffer.StructureByteStride : dxgi_format_size(desc.Format);
	// Root SRVs carry an address only. A replacement can supply its own range.
	const bool root = input.view.kind == DX12_VIEW_SRV && !input.view.dimension && input.view.offset;
	const UINT stride = root ? element : (format != DXGI_FORMAT_UNKNOWN ? dxgi_format_size(format) : input.stride);
	if (!element || !desc.Buffer.NumElements || !stride || (!root && input.view.dimension != D3D12_SRV_DIMENSION_BUFFER))
		return false;

	ID3D12Resource *resource;
	UINT64 offset;
	UINT size;
	if (!Dx12ShimGameBufferView(static_cast<ID3D11Buffer*>(view->resource11), scope->list, stride, &resource, &offset, &size))
		return false;
	if (desc.Buffer.FirstElement >= size / element || desc.Buffer.NumElements > size / element - desc.Buffer.FirstElement)
		return false;
	offset += desc.Buffer.FirstElement * element;
	const UINT bytes = desc.Buffer.NumElements * element;
	if (offset % stride || bytes % stride)
		return false;
	return skin_bind_buffer(2, false, resource, offset / stride, bytes / stride, stride, format);
}

static void note_skin_inputs()
{
	const ShimState *mod = dx12_shim->shim_context->mState;
	UINT i;

	scope->mod_skinned = true;
	for (i = 0; i < ARRAYSIZE(skin_input_slots); i++) {
		scope->skinned_vbs[i] = mod->vbs[skin_input_slots[i]];
		scope->skinned_offsets[i] = mod->vb_offsets[skin_input_slots[i]];
	}
}

// Whether the mod has what it last skinned with bound still
static bool mod_skin_inputs_bound()
{
	const ShimState *mod = dx12_shim->shim_context->mState;
	UINT i;

	if (!scope->mod_skinned)
		return false;
	for (i = 0; i < ARRAYSIZE(skin_input_slots); i++) {
		if (mod->vbs[skin_input_slots[i]] != scope->skinned_vbs[i]
		    || mod->vb_offsets[skin_input_slots[i]] != scope->skinned_offsets[i])
			return false;
	}
	return true;
}

static bool skin_bind_count(const SkinDispatch *skin, UINT vertices)
{
	D3D12_CONSTANT_BUFFER_VIEW_DESC desc;
	D3D12_CPU_DESCRIPTOR_HANDLE descriptor;
	Dx12RegisterLocation location;

	if (skin->constants_parameter >= 0) {
		scope->list->mOrig->SetComputeRoot32BitConstant(skin->constants_parameter, vertices, 0);
		return true;
	}

	desc.BufferLocation = skin_count_va(vertices);
	desc.SizeInBytes = SKIN_COUNT_SIZE;
	if (!desc.BufferLocation || !locate(DX12_STAGE_CS, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 0, &location))
		return false;

	if (!location.table) {
		root_descriptor(&location, D3D12_ROOT_PARAMETER_TYPE_CBV, desc.BufferLocation);
		return true;
	}
	if (!table_descriptor(&location, &descriptor))
		return false;
	dx12_shim->device->CreateConstantBufferView(&desc, descriptor);
	return true;
}

// Keeps the buffer the output has if it holds that many bytes of the stride,
// or makes another. False if none could be made.
static bool skin_output_buffer(SkinOutput *output, UINT64 bytes, UINT stride)
{
	D3D12_RESOURCE_DESC desc = {};

	if (output->buffer && output->bytes >= bytes && output->stride == stride)
		return true;

	// The lists that use it have it pinned
	if (output->buffer)
		output->buffer->Release();
	if (output->stride != stride) {
		if (output->spare)
			output->spare->Release();
		output->spare = NULL;
		output->spare_bytes = 0;
		output->vertices = 0;
	}
	output->buffer = NULL;
	output->bytes = 0;
	output->list = NULL;

	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = bytes;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	if (FAILED(Dx12ShimCreateResource(&desc, &output->buffer))) {
		output->buffer = NULL;
		return false;
	}
	output->bytes = bytes;
	output->stride = stride;
	return true;
}

// A draw of a mod in the scope of a dispatch that skins: skins that many
// vertices of what the mod has bound
static void skin_draw(UINT vertices)
{
	static bool no_buffer;
	static std::unordered_set<std::string> reported;
	const char *failed = NULL;
	const char *reason = nullptr;
	const D3D12_RESOURCE_STATES read_state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER
		| D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE;
	const SkinDispatch *skin = scope->skin;
	ID3D12GraphicsCommandList *list = scope->list->mOrig;
	D3D12_RESOURCE_BARRIER barrier = {};
	if (scope->lod_mesh && scope->skin_draw_override == scope->lod_mesh->weights)
		vertices = scope->lod_mesh->vertices;
	UINT64 bytes = (UINT64)vertices * skin->stride;
	SkinOutput *output;

	if (!vertices)
		return;

	output = &skin_outputs[skin->output_va];
	if (output->written_frame != G->frame_no) {
		std::swap(output->buffer, output->spare);
		std::swap(output->bytes, output->spare_bytes);
		output->list = NULL;
	}

	// What the mod has bound goes first: a mod whose buffers the game's
	// shader cannot be given fails that way every frame, and a buffer made
	// to skin to would be let go of again every time
	restore_overrides();
	if (scope->game_list == Dx12DrawScope::GameList::Failed) {
		failed = "the result of a failed mod command";
		reason = "game_list_failed";
	} else if (!skin_bind_mod_buffer(0, 0, skin->stride, vertices)) {
		failed = "the mod's vertices";
		reason = "vertices";
	} else if (!skin_bind_mod_buffer(1, SKIN_BLEND_SLOT, skin->weight_stride, vertices)) {
		failed = "the mod's bone weights";
		reason = "weights";
	} else if (!skin_bind_mod_bones()) {
		failed = "the mod's bone matrices";
		reason = "bone_matrices";
	} else if (!skin_bind_count(skin, vertices)) {
		failed = "the number of vertices";
		reason = "vertex_count";
	} else if (!skin_output_buffer(output, bytes, skin->stride)) {
		log_once(&no_buffer, "Unable to create a buffer for the vertices of a mod to be skinned to. Not skinned.");
		reason = "output_allocation";
	} else if (!skin_bind_buffer(0, true, output->buffer, 0, vertices, skin->stride)) {
		failed = "the buffer to skin to";
		reason = "output_binding";
	}
	if (reason) {
		DesktopDiagnostics::Record(G->frame_no, {"skin", reason, scope->list});
		const ShimState *mod = dx12_shim->shim_context->mState;

		if (failed)
			stats.skin_failed++;
		if (failed && reported.insert(failed).second) {
			Dx12DumpNote("*** A mod's mesh was not skinned, as the game's shader could not be given %s. (%u vertices where the game "
				"has %u of %u bytes with weights of %u; the mod's buffers have strides %u and %u at offsets %u and %u)\n",
				failed, vertices, skin->count, skin->stride, skin->weight_stride, mod->vb_strides[0],
				mod->vb_strides[SKIN_BLEND_SLOT], mod->vb_offsets[0], mod->vb_offsets[SKIN_BLEND_SLOT]);
		}
		restore_overrides();
		if (skin->constants_parameter >= 0)
			list->SetComputeRoot32BitConstant(skin->constants_parameter, skin->count, 0);
		forget_skin_output(skin->output_va);
		return;
	}
	bind_changed_tables();

	// A buffer goes back to the common state when the lists it was used by
	// have been executed, and from there to any other by being used. Only
	// what this recording did to it before takes a barrier to undo.
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = output->buffer;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	if (output->list == scope->list && output->list_resets == scope->list->mResets) {
		barrier.Transition.StateBefore = read_state;
		barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		list->ResourceBarrier(1, &barrier);
	}
	list->Dispatch((vertices + SKIN_GROUP_VERTICES - 1) / SKIN_GROUP_VERTICES, 1, 1);
	barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
	barrier.Transition.StateAfter = read_state;
	list->ResourceBarrier(1, &barrier);

	// Root constants are not among what restore_list puts back
	if (skin->constants_parameter >= 0)
		list->SetComputeRoot32BitConstant(skin->constants_parameter, skin->count, 0);

	Dx12ShimPin(scope->list, output->buffer);
	output->vertices = vertices;
	output->texcoord_mesh = scope->skin_texcoord && scope->texcoord_override == scope->skin_draw_override
		? scope->skin_mesh : std::nullopt;
	output->lod_index = output->texcoord_mesh && scope->lod_override && scope->lod_override == scope->skin_draw_override
		? scope->skin_texcoord->index : LodIndex{};
	output->pending_skin = scope->pending_skin;
	if (scope->pending_skin)
		output->texcoord_mesh = scope->skin_mesh;
	output->lod_mesh = output->lod_index.hash || scope->pending_skin ? scope->lod_mesh : nullptr;
	output->lod_generation = skin_config_generation;
	if (output->lod_index.hash && (DesktopDiagnostics::active.load(std::memory_order_relaxed) & 2)) {
		scope->list->mLodProgram = G->lod_program;
		scope->list->mLod.append({&scope->lod_skin, 1});
	}
	output->weights_va = skin->weights_va;
	output->weights_stamp = Dx12FindBufferStamp(skin->weights_va);
	UINT64 weights_offset;
	ID3D12Resource *weights_resource;
	Dx12ResourceInfo weights_info;
	output->weights_serial = Dx12FindBuffer(skin->weights_va, &weights_resource, &weights_offset) &&
	    Dx12GetResourceInfo(weights_resource, &weights_info) ? weights_info.serial : 0;
	output->weights_count = skin->count;
	output->weights_stride = skin->weight_stride;
	output->override_hash = scope->skin_draw_override ? scope->skin_draw_override->desktop_hash.value_or(0) : 0;
	output->frame = dx12_frame;
	output->written_frame = G->frame_no;
	output->game = skin->output;
	output->stamp = Dx12FindBufferStamp(skin->output_va);
	output->list = scope->list;
	output->list_resets = scope->list->mResets;
	output->ray_skin = scope->list->mRays.TracksScene() ?
		scope->list->mRays.Skin(scope->list, skin->output_va, output->buffer, vertices, output->stride) : 0;

	InterlockedOr64(&skin_va_filter[skin_filter_bit(skin->output_va) >> 6], 1ll << (skin_filter_bit(skin->output_va) & 63));
	InterlockedExchange(&skin_outputs_live, (LONG)skin_outputs.size());
	stats.mod_draws++;
	stats.skin_replaced++;
	note_skin_inputs();
	note_direct_skin_override(skin);
	if (!skin_noted.empty() && skin_noted.erase(skin->output_va))
		rebuild_noted_filter();

	if (G->dx12_dump_hashes) {
		static std::unordered_set<UINT64> noted;
		const ShimState *mod = dx12_shim->shim_context->mState;

		if (noted.size() < 400 && noted.insert((UINT64)skin->count << 32 | vertices).second) {
			Dx12DumpNote("Skinning: a mod had %u vertices skinned where the game has %u, of %u bytes with weights of %u. "
				"It bound vertices of stride %u and weights of stride %u\n", vertices, skin->count, skin->stride,
				skin->weight_stride, mod->vbs[0] ? mod->vb_strides[0] : 0,
				mod->vbs[SKIN_BLEND_SLOT] ? mod->vb_strides[SKIN_BLEND_SLOT] : 0);
		}
	}
}

// For working out offline what the mods' hashes of the vertices a game skins
// are made of, where those of D3D12 do not match: what no mod took is written
// to a file, once
struct SkinDump {
	ID3D12Resource *readback;
	UINT64 bytes, fence;
	UINT stride, count;
	uint32_t hash;
};
static std::vector<SkinDump> skin_dumps;
static std::unordered_set<UINT64> skin_dumped;

static void dump_skin_source(const SkinDispatch *skin, UINT64 shader)
{
	D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_READBACK };
	D3D12_RESOURCE_DESC desc = {};
	ID3D12GraphicsCommandList *list;
	Dx12BufferHash hash = {}, weights_hash = {};
	ID3D12Resource *resource, *weights;
	UINT64 offset, weights_offset;
	SkinDump dump = {};
	bool hashed, weights_hashed;

	if (skin_dumped.size() >= 600 || !skin_dumped.insert(skin->source_va ^ (UINT64)skin->count << 48).second)
		return;
	if (!Dx12FindBuffer(skin->source_va, &resource, &offset))
		return;
	hashed = Dx12FindBufferHash(resource, offset, &hash);
	weights_hashed = Dx12FindBuffer(skin->weights_va, &weights, &weights_offset) && Dx12FindBufferHash(weights, weights_offset, &weights_hash);

	Dx12DumpNote("Skinning: no mod for %u vertices of %u bytes with weights of %u, shader %016llx. "
		"D3D11 would have hashed the vertices as %08x or %08x (%llu bytes%s) and the weights as %08x or %08x (%llu bytes%s)\n",
		skin->count, skin->stride, skin->weight_stride, shader,
		Dx12BufferDescHash(&hash, D3D11_BIND_VERTEX_BUFFER), Dx12BufferDescHash(&hash, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE),
		hash.bytes, hashed ? "" : ", not uploaded as one",
		Dx12BufferDescHash(&weights_hash, D3D11_BIND_VERTEX_BUFFER), Dx12BufferDescHash(&weights_hash, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE),
		weights_hash.bytes, weights_hashed ? "" : ", not uploaded as one");

	dump.bytes = (UINT64)skin->count * skin->stride;
	if (skin_dumps.size() >= 16 || dump.bytes > (16 << 20) || !reach_readable(resource))
		return;

	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = dump.bytes;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	if (FAILED(dx12_shim->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&dump.readback))))
		return;

	list = Dx12ShimList();
	list->CopyBufferRegion(dump.readback, 0, resource, offset, dump.bytes);
	// As in start_reach
	Dx12ShimDeferRelease(resource);

	dump.fence = Dx12ShimPendingFence();
	dump.stride = skin->stride;
	dump.count = skin->count;
	dump.hash = Dx12BufferDescHash(&hash, D3D11_BIND_VERTEX_BUFFER);
	skin_dumps.push_back(dump);
}

static void finish_skin_dumps()
{
	D3D12_RANGE nothing = {};
	wchar_t path[MAX_PATH], name[64];
	FILE *file;
	BYTE *data;
	size_t i;

	for (i = 0; i < skin_dumps.size();) {
		SkinDump *dump = &skin_dumps[i];
		D3D12_RANGE range = { 0, (SIZE_T)dump->bytes };

		if (!Dx12ShimFenceReached(dump->fence)) {
			i++;
			continue;
		}

		data = NULL;
		file = NULL;
		if (!Dx12ShimSubmissionDiscarded(dump->fence)
		    && SUCCEEDED(dump->readback->Map(0, &range, (void**)&data)) && data) {
			if (GetModuleFileName(migoto_handle, path, MAX_PATH)) {
				wcsrchr(path, L'\\')[1] = 0;
				if (!wcscat_s(path, L"dx12_reach")) {
					CreateDirectoryW(path, NULL);
					swprintf_s(name, L"\\skin_%08x_%u_%u.bin", dump->hash, dump->stride, dump->count);
					if (!wcscat_s(path, name))
						_wfopen_s(&file, path, L"wb");
				}
			}
			if (file) {
				fwrite(data, 1, (size_t)dump->bytes, file);
				fclose(file);
			}
			dump->readback->Unmap(0, &nothing);
		}
		dump->readback->Release();
		skin_dumps.erase(skin_dumps.begin() + i);
	}
}

// A mod's vertex buffer is drawn with the game's pipeline state, whose input
// layout is that of the D3D12 renderer's own buffer. Where the D3D11 renderer
// the mod was made for lays its vertices out differently, the mod's come out
// wrong, and this says how the two differ.
static void note_stride_mismatch(UINT slot, UINT mod_stride)
{
	static std::unordered_set<std::string> reported;
	const D3D12_VERTEX_BUFFER_VIEW *view = &scope->list->mState.vertex_buffers[slot];
	char text[512], element[96];

	if (mod_stride) {
		_snprintf_s(text, _TRUNCATE, "*** A mod binds a vertex buffer of stride %u to slot %u, where the game's has stride %u and the layout",
			mod_stride, slot, view->StrideInBytes);
	} else {
		_snprintf_s(text, _TRUNCATE, "*** A mod binds an index buffer but no vertex buffer to slot %u, where the game's has stride %u and the layout",
			slot, view->StrideInBytes);
	}
	for (const Dx12InputElement &input : scope->pipeline->input_layout) {
		if (input.slot != slot)
			continue;
		_snprintf_s(element, _TRUNCATE, " %s%u:format %d@%u", input.semantic.c_str(), input.index, input.format, input.offset);
		strncat_s(text, element, _TRUNCATE);
	}
	if (reported.insert(text).second)
		Dx12DumpNote("%s\n", text);
}

// The other half of pack_positions: a vertex buffer of a mod made for such a
// D3D11 renderer has halves where the pipeline state of the draw reads floats.
// A copy with floats is made of it by a shader of ours and bound in its place.
// The copy is made again when the mod has written the buffer since, as one
// that animates its mesh with a compute shader does every frame.
static const char unpack_hlsl[] = R"(
Buffer<uint> packed : register(t0);
RWBuffer<uint> unpacked : register(u0);
cbuffer params : register(b0) { uint count; uint words; };

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint from = id.x * words, to = id.x * (words + 1), i;

	if (id.x >= count)
		return;
	uint xy = packed[from], zw = packed[from + 1];
	unpacked[to] = asuint(f16tof32(xy));
	unpacked[to + 1] = asuint(f16tof32(xy >> 16));
	unpacked[to + 2] = asuint(f16tof32(zw));
	for (i = 2; i < words; i++)
		unpacked[to + i + 1] = packed[from + i];
}
)";

struct UnpackedBuffer {
	// NULL where it could not be done
	ID3D11Buffer *copy;
	// ShimResource::version of the mod's buffer the copy was made of
	UINT64 version;
};
// By the mod's buffer, which is referenced so that no other takes its place
static std::unordered_map<ID3D11Buffer*, UnpackedBuffer> unpacked_buffers;

static void forget_unpacked_buffers()
{
	for (auto &entry : unpacked_buffers) {
		entry.first->Release();
		if (entry.second.copy)
			entry.second.copy->Release();
	}
	unpacked_buffers.clear();
}

// Whether the pipeline state reads positions of three floats from the start
// of the vertices in the slot and nothing else from those 12 bytes. What a
// renderer has no data for may be pointed at offset 0.
static bool reads_float_positions(UINT slot, std::string_view semantic)
{
	bool found = false;

	for (const Dx12InputElement &input : scope->pipeline->input_layout) {
		if (input.slot != slot || input.per_instance)
			continue;
		if (input.semantic == semantic && !input.index) {
			if (input.format != DXGI_FORMAT_R32G32B32_FLOAT || input.offset)
				return false;
			found = true;
		} else if (input.offset && input.offset < 12) {
			return false;
		}
	}
	return found;
}

// into is the copy made before, to be written again. The lists of the game
// that draw with it keep what it held, see ShimRenameResource. retry tells a
// failure that is worth trying again: a buffer was not ready (ShimNotReady).
static ID3D11Buffer* unpack_buffer(ID3D11Buffer *buffer, UINT stride, ID3D11Buffer *into, bool *retry)
{
	D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
	D3D11_BUFFER_DESC desc, out_desc = {}, params_desc = {};
	D3D11_SUBRESOURCE_DATA initial = {};
	ID3D11ShaderResourceView *srv = NULL;
	ID3D11UnorderedAccessView *uav = NULL;
	ID3D11Buffer *out = into, *params = NULL;
	ShimResource *resource = ShimResourceOf(buffer);
	ShimState state = {};
	UINT values[4] = {};
	bool done = false;

	*retry = false;
	static const auto unpack_shader = skin_shader(unpack_hlsl, "UnpackPositions");
	buffer->GetDesc(&desc);
	if (!unpack_shader || !resource->resource || resource->foreign || stride % 4 || desc.ByteWidth < stride)
		return NULL;

	values[0] = desc.ByteWidth / stride;
	values[1] = stride / 4;

	out_desc.ByteWidth = values[0] * (stride + 4);
	out_desc.Usage = D3D11_USAGE_DEFAULT;
	out_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_UNORDERED_ACCESS;
	params_desc.ByteWidth = sizeof(values);
	params_desc.Usage = D3D11_USAGE_DYNAMIC;
	params_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	params_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	initial.pSysMem = values;
	srv_desc.Format = DXGI_FORMAT_R32_UINT;
	srv_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	srv_desc.Buffer.NumElements = values[0] * values[1];
	uav_desc.Format = DXGI_FORMAT_R32_UINT;
	uav_desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	uav_desc.Buffer.NumElements = out_desc.ByteWidth / 4;

	if ((out || SUCCEEDED(dx12_shim->shim_device->CreateBuffer(&out_desc, NULL, &out)))
	    && SUCCEEDED(dx12_shim->shim_device->CreateBuffer(&params_desc, &initial, &params))
	    && SUCCEEDED(dx12_shim->shim_device->CreateShaderResourceView(buffer, &srv_desc, &srv))
	    && SUCCEEDED(dx12_shim->shim_device->CreateUnorderedAccessView(out, &uav_desc, &uav))) {
		state.stages[DX12_STAGE_CS].shader = unpack_shader.Get();
		state.stages[DX12_STAGE_CS].cbs[0] = params;
		state.stages[DX12_STAGE_CS].cb_mask = 1;
		state.stages[DX12_STAGE_CS].srvs[0] = srv;
		state.stages[DX12_STAGE_CS].srv_mask[0] = 1;
		state.cs_uavs[0] = uav;
		if (Dx12ShimPrepareDispatch(&state)) {
			Dx12ShimList()->Dispatch((values[0] + 63) / 64, 1, 1);
			stats.buffers_unpacked++;
			done = true;
		}
	}
	if (!done) {
		*retry = ShimNotReady(resource) || (out && ShimNotReady(ShimResourceOf(out)));
		if (out && out != into)
			out->Release();
		out = NULL;
	}
	if (params)
		params->Release();
	if (srv)
		srv->Release();
	if (uav)
		uav->Release();
	return out;
}

// Compact the first word of each 8-byte D3D11 rigid weight to the 4-byte
// layout consumed by the D3D12 skinning shader. Run on the GPU so copies
// and mod-generated buffers do not require a current CPU shadow.
static const char rigid_pack_hlsl[] = R"(
Buffer<uint> source : register(t0);
RWBuffer<uint> result : register(u0);
cbuffer params : register(b0) { uint count; uint words; };
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x < count) result[id.x] = source[id.x * words];
}
)";
static std::unordered_map<ID3D11Buffer*, UnpackedBuffer> rigid_weights_copies;

static void forget_rigid_weights_copies()
{
	for (auto &entry : rigid_weights_copies) {
		entry.first->Release();
		if (entry.second.copy)
			entry.second.copy->Release();
	}
	rigid_weights_copies.clear();
}

// into as for unpack_buffer
static ID3D11Buffer* pack_rigid_buffer(ID3D11Buffer *buffer, UINT stride, ID3D11Buffer *into, bool *retry)
{
	D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
	D3D11_BUFFER_DESC desc, out_desc = {}, params_desc = {};
	D3D11_SUBRESOURCE_DATA initial = {};
	ID3D11ShaderResourceView *srv = NULL;
	ID3D11UnorderedAccessView *uav = NULL;
	ID3D11Buffer *out = into, *params = NULL;
	ShimResource *resource = ShimResourceOf(buffer);
	ShimState state = {};
	UINT values[4] = {};
	bool done = false;

	*retry = false;
	buffer->GetDesc(&desc);
	if (resource->cpu_only) {
		if (stride != 8 || desc.ByteWidth % 8 || resource->shadow.size() < desc.ByteWidth) return NULL;
		std::vector<UINT> indices(desc.ByteWidth / 8);
		for (size_t i = 0; i < indices.size(); ++i)
			memcpy(&indices[i], resource->shadow.data() + i * 8, sizeof(UINT));
		if (into) {
			dx12_shim->shim_context->UpdateSubresource(into, 0, NULL, indices.data(), 0, 0);
			return into;
		}
		D3D11_BUFFER_DESC packed = {};
		packed.ByteWidth = (UINT)(indices.size() * sizeof(UINT));
		packed.Usage = D3D11_USAGE_DEFAULT;
		// The source can move to the GPU later, see ShimBufferToGpu, and this
		// copy is then written by the compute shader below
		packed.BindFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_UNORDERED_ACCESS;
		D3D11_SUBRESOURCE_DATA data = {};
		data.pSysMem = indices.data();
		ID3D11Buffer *copy = NULL;
		if (FAILED(dx12_shim->shim_device->CreateBuffer(&packed, &data, &copy))) return NULL;
		return copy;
	}
	static const auto rigid_pack_shader = skin_shader(rigid_pack_hlsl, "PackRigidWeights");
	buffer->GetDesc(&desc);
	if (!rigid_pack_shader || !resource->resource || resource->foreign || stride % 4 || desc.ByteWidth < stride)
		return NULL;

	values[0] = desc.ByteWidth / 8;
	values[1] = 2;

	out_desc.ByteWidth = values[0] * 4;
	out_desc.Usage = D3D11_USAGE_DEFAULT;
	out_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_UNORDERED_ACCESS;
	params_desc.ByteWidth = sizeof(values);
	params_desc.Usage = D3D11_USAGE_DYNAMIC;
	params_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	params_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	initial.pSysMem = values;
	srv_desc.Format = DXGI_FORMAT_R32_UINT;
	srv_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	srv_desc.Buffer.NumElements = values[0] * values[1];
	uav_desc.Format = DXGI_FORMAT_R32_UINT;
	uav_desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	uav_desc.Buffer.NumElements = out_desc.ByteWidth / 4;

	if ((out || SUCCEEDED(dx12_shim->shim_device->CreateBuffer(&out_desc, NULL, &out)))
	    && SUCCEEDED(dx12_shim->shim_device->CreateBuffer(&params_desc, &initial, &params))
	    && SUCCEEDED(dx12_shim->shim_device->CreateShaderResourceView(buffer, &srv_desc, &srv))
	    && SUCCEEDED(dx12_shim->shim_device->CreateUnorderedAccessView(out, &uav_desc, &uav))) {
		state.stages[DX12_STAGE_CS].shader = rigid_pack_shader.Get();
		state.stages[DX12_STAGE_CS].cbs[0] = params;
		state.stages[DX12_STAGE_CS].cb_mask = 1;
		state.stages[DX12_STAGE_CS].srvs[0] = srv;
		state.stages[DX12_STAGE_CS].srv_mask[0] = 1;
		state.cs_uavs[0] = uav;
		if (Dx12ShimPrepareDispatch(&state)) {
			Dx12ShimList()->Dispatch((values[0] + 63) / 64, 1, 1);
			stats.buffers_unpacked++;
			done = true;
		}
	}
	if (!done) {
		*retry = ShimNotReady(resource) || (out && ShimNotReady(ShimResourceOf(out)));
		if (out && out != into)
			out->Release();
		out = NULL;
	}
	if (params)
		params->Release();
	if (srv)
		srv->Release();
	if (uav)
		uav->Release();
	return out;
}

static ID3D11Buffer *rigid_weights_copy(ID3D11Buffer *buffer)
{
	UINT64 version = ShimResourceOf(buffer)->version;
	auto found = rigid_weights_copies.find(buffer);
	bool retry;

	if (found != rigid_weights_copies.end()) {
		UnpackedBuffer *entry = &found->second;

		if (entry->version == version)
			return entry->copy;
		ID3D11Buffer *out = pack_rigid_buffer(buffer, 8, entry->copy, &retry);
		if (!out) {
			// Left at the version before, to be done at a later draw
			if (retry)
				return entry->copy;
			if (entry->copy)
				entry->copy->Release();
		}
		entry->copy = out;
		entry->version = version;
		return out;
	}

	ID3D11Buffer *out = pack_rigid_buffer(buffer, 8, NULL, &retry);
	if (retry)
		return NULL;
	buffer->AddRef();
	rigid_weights_copies[buffer] = { out, version };
	return out;
}

// What to bind for the vertex buffer of a mod whose vertices are 4 bytes
// shorter than those the game has in the slot. NULL to bind it as it is.
static ID3D11Buffer* unpacked_buffer(ID3D11Buffer *buffer, UINT slot, UINT stride)
{
	static bool reported;
	bool retry;

	if (!reads_float_positions(slot))
		return NULL;

	UINT64 version = ShimResourceOf(buffer)->version;
	auto found = unpacked_buffers.find(buffer);
	if (found != unpacked_buffers.end()) {
		UnpackedBuffer *unpacked = &found->second;

		if (!unpacked->copy || unpacked->version == version)
			return unpacked->copy;
		if (!unpack_buffer(buffer, stride, unpacked->copy, &retry)) {
			// Left at the version before, to be done at a later draw
			if (retry)
				return unpacked->copy;
			unpacked->copy->Release();
			unpacked->copy = NULL;
		}
		unpacked->version = version;
		return unpacked->copy;
	}

	ID3D11Buffer *out = unpack_buffer(buffer, stride, NULL, &retry);
	if (retry)
		return NULL;
	buffer->AddRef();
	unpacked_buffers[buffer] = { out, version };
	if (out) {
		Dx12DumpNote("A mod's vertex buffer of stride %u was copied with its positions as floats for a draw that reads vertices of %u bytes\n",
			stride, stride + 4);
	} else {
		log_once(&reported, "A mod's vertices have halves for positions where the game reads floats, and could not be given those. They are drawn wrong.");
	}
	return out;
}

// The engine goes by the input layout the context has set to make one that
// reads the vertices of a mod as they are (ElementFormat and the like). The
// game's is part of its pipeline state, and is made up for the engine here.
void HackerContext::Dx12PublishInputLayout()
{
	std::vector<D3D11_INPUT_ELEMENT_DESC> elements;
	ID3D11InputLayout *layout = NULL;
	UINT64 hash;

	if (!scope) {
		if (!VkInDrawScope() || VkScopeGameLayout())
			return;
		hash = VkScopeLayoutHash();
		if (hash)
			layout = mHackerDevice->FindCustomInputLayout(hash);
		if (layout) {
			IASetInputLayout(layout);
			VkScopeSetGameLayout(static_cast<HackerInputLayout*>(layout)->GetOrigInputLayout());
			layout->Release();
			return;
		}
		if (!VkScopeInputElements(&elements))
			return;
		VkScopeSetLayoutHash(CalculateInputLayoutHash(elements.data(), (UINT)elements.size(), NULL, 0));
	} else if (scope->compute || scope->skin || scope->game_layout) {
		return;
	}

	for (size_t i = 0; scope && i < scope->pipeline->input_layout.size(); i++) {
		const Dx12InputElement &input = scope->pipeline->input_layout[i];

		elements.push_back({ input.semantic.c_str(), input.index, input.format, input.slot, input.offset,
			input.per_instance ? D3D11_INPUT_PER_INSTANCE_DATA : D3D11_INPUT_PER_VERTEX_DATA, input.step_rate });
	}
	if (elements.empty() || FAILED(mHackerDevice->CreateCustomInputLayout(elements.data(), (UINT)elements.size(), NULL, 0, &layout)) || !layout) {
		static bool reported;

		log_once(&reported, "A mod changes the input layout for a draw whose own could not be made up for it. The game's layout is used.");
		return;
	}

	IASetInputLayout(layout);
	if (scope)
		scope->game_layout = static_cast<HackerInputLayout*>(layout)->GetOrigInputLayout();
	else
		VkScopeSetGameLayout(static_cast<HackerInputLayout*>(layout)->GetOrigInputLayout());
	layout->Release();
}

// What became of an input layout of a mod, once for each pipeline it met
static void note_input_layout(const ShimInputLayout *layout, ID3D12PipelineState *variant)
{
	static std::unordered_set<UINT64> noted;
	const Dx12CmdState *game = &scope->list->mState;
	char text[1024], part[96];

	if (noted.size() >= 64 || !noted.insert((UINT64)(uintptr_t)scope->pipeline ^ layout->mId * 0x9e3779b97f4a7c15ull).second)
		return;

	_snprintf_s(text, _TRUNCATE, "Input layout of a mod for vs %016llx: %s. The game's:",
		scope->pipeline->shaders[DX12_STAGE_VS] ? scope->pipeline->shaders[DX12_STAGE_VS]->hash : 0,
		!scope->game_layout ? "THE GAME'S WAS NOT PUBLISHED" : variant ? "pipeline made" : "NO PIPELINE");
	for (const Dx12InputElement &input : scope->pipeline->input_layout) {
		_snprintf_s(part, _TRUNCATE, " %s%u vb%u+%u fmt %d,", input.semantic.c_str(), input.index, input.slot, input.offset, input.format);
		strncat_s(text, part, _TRUNCATE);
	}
	strncat_s(text, " the mod's:", _TRUNCATE);
	for (const D3D12_INPUT_ELEMENT_DESC &element : layout->mElements) {
		_snprintf_s(part, _TRUNCATE, " %s%u vb%u+%u fmt %d,", element.SemanticName, element.SemanticIndex, element.InputSlot,
			element.AlignedByteOffset, element.Format);
		strncat_s(text, part, _TRUNCATE);
	}
	strncat_s(text, " strides of the game:", _TRUNCATE);
	for (UINT slot = 0; slot < 8 && slot < ARRAYSIZE(game->vertex_buffers); slot++) {
		_snprintf_s(part, _TRUNCATE, " %u", game->vertex_buffers[slot].StrideInBytes);
		strncat_s(text, part, _TRUNCATE);
	}
	Dx12DumpNote("%s\n", text);
}

// What locate and table_size go by for a shader of a mod
static void shader_info_of_mod(const ShimShader *shader, Dx12ShaderInfo *info)
{
	*info = {};
	info->hash = shader->hash;
	info->stage = shader->stage;
	info->size = (UINT32)shader->bytecode.size();
	info->dxil = shader->dxil;
	info->reflected = shader->reflected;
	info->srv[0] = shader->srv_used[0];
	info->srv[1] = shader->srv_used[1];
	memcpy(info->srv_dimension, shader->srv_dimension, sizeof(info->srv_dimension));
	memcpy(info->srv_buffer, shader->srv_buffer, sizeof(info->srv_buffer));
	info->cbv = shader->cbv_used;
	info->uav = shader->uav_used;
	info->samplers = shader->sampler_used;
	memcpy(info->uav_dimension, shader->uav_dimension, min(sizeof(info->uav_dimension), sizeof(shader->uav_dimension)));
	memcpy(info->uav_buffer, shader->uav_buffer, min(sizeof(info->uav_buffer), sizeof(shader->uav_buffer)));
	info->targets = shader->targets;
	info->target_mask = shader->target_mask;
	info->bytecode = shader->bytecode.data();
}

// Why D3D12 may have refused a pipeline with the shaders of a mod: the
// registers they read that the game's root signature has nothing for. Once
// for each pipeline and set of shaders.
static void note_custom_shader_failure(UINT stages, const char *why)
{
	static std::unordered_set<UINT64> noted;
	static const struct {
		D3D12_DESCRIPTOR_RANGE_TYPE type;
		char letter;
		UINT count;
	} kinds[] = {
		{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 't', 128 }, { D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 'b', SHIM_CBV_SLOTS },
		{ D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 'u', 64 }, { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 's', SHIM_SAMPLER_SLOTS },
	};
	const ShimState *mod = dx12_shim->shim_context->mState;
	Dx12RegisterLocation location;
	char text[1024], part[32];
	UINT64 key = (UINT64)(uintptr_t)scope->pipeline;
	bool missing = false, samplers = false;
	UINT reg;

	for (Dx12ShaderStage stage : graphics_stages) {
		if (stages & 1u << stage)
			key = key * 0x9e3779b97f4a7c15ull ^ scope->mod_shaders[stage].hash;
	}
	if (noted.size() >= 64 || !noted.insert(key).second)
		return;

	_snprintf_s(text, _TRUNCATE, "*** A mod's draw was made with the game's shaders instead of its own: %s.", why);
	if (!scope->signature) {
		strncat_s(text, " The game's root signature is not known.", _TRUNCATE);
	} else {
		strncat_s(text, " Registers of the mod's shaders the root signature has nothing for:", _TRUNCATE);
		for (Dx12ShaderStage stage : graphics_stages) {
			const ShimShader *shader = stages & 1u << stage ? ShimShaderOf(mod->stages[stage].shader) : NULL;

			if (!shader)
				continue;
			for (const auto &kind : kinds) {
				for (reg = 0; reg < kind.count; reg++) {
					bool used;

					switch (kind.type) {
					case D3D12_DESCRIPTOR_RANGE_TYPE_SRV: used = !!(shader->srv_used[reg / 64] & 1ull << reg % 64); break;
					case D3D12_DESCRIPTOR_RANGE_TYPE_CBV: used = !!(shader->cbv_used & 1u << reg); break;
					case D3D12_DESCRIPTOR_RANGE_TYPE_UAV: used = !!(shader->uav_used & 1ull << reg); break;
					default: used = !!(shader->sampler_used & 1u << reg); break;
					}
					if (!used || Dx12LocateRegister(scope->signature, stage, kind.type, reg, &location))
						continue;
					_snprintf_s(part, _TRUNCATE, " %s-%c%u", dx12_stage_names[stage], kind.letter, reg);
					strncat_s(text, part, _TRUNCATE);
					missing = true;
					samplers |= kind.type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
				}
			}
		}
		if (!missing)
			strncat_s(text, " none", _TRUNCATE);
		else if (samplers)
			strncat_s(text, " (the static samplers of a root signature are not read, so a sampler may be there after all)", _TRUNCATE);
	}
	Dx12DumpNote("%s\n", text);
}

static bool extra_sampler(Dx12ShaderStage stage, UINT reg, const ShimState *mod, D3D12_STATIC_SAMPLER_DESC *out)
{
	const ShimSamplerState *sampler = mod && reg < SHIM_SAMPLER_SLOTS ? static_cast<const ShimSamplerState*>(mod->stages[stage].samplers[reg]) : NULL;
	D3D11_SAMPLER_DESC desc = {};
	if (sampler) {
		desc = sampler->mDesc;
	} else {
		desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		desc.MaxAnisotropy = 1;
		desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
		desc.BorderColor[0] = desc.BorderColor[1] = desc.BorderColor[2] = desc.BorderColor[3] = 1.0f;
		desc.MinLOD = -FLT_MAX;
		desc.MaxLOD = FLT_MAX;
	}
	*out = {};
	out->Filter = (D3D12_FILTER)desc.Filter;
	out->AddressU = (D3D12_TEXTURE_ADDRESS_MODE)desc.AddressU;
	out->AddressV = (D3D12_TEXTURE_ADDRESS_MODE)desc.AddressV;
	out->AddressW = (D3D12_TEXTURE_ADDRESS_MODE)desc.AddressW;
	out->MipLODBias = desc.MipLODBias;
	out->MaxAnisotropy = desc.MaxAnisotropy;
	out->ComparisonFunc = (D3D12_COMPARISON_FUNC)desc.ComparisonFunc;
	if (desc.BorderColor[0] == 0 && desc.BorderColor[1] == 0 && desc.BorderColor[2] == 0 && desc.BorderColor[3] == 0)
		out->BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
	else if (desc.BorderColor[0] == 0 && desc.BorderColor[1] == 0 && desc.BorderColor[2] == 0 && desc.BorderColor[3] == 1)
		out->BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
	else if (desc.BorderColor[0] == 1 && desc.BorderColor[1] == 1 && desc.BorderColor[2] == 1 && desc.BorderColor[3] == 1)
		out->BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE;
	else if (desc.AddressU == D3D11_TEXTURE_ADDRESS_BORDER || desc.AddressV == D3D11_TEXTURE_ADDRESS_BORDER || desc.AddressW == D3D11_TEXTURE_ADDRESS_BORDER)
		return false;
	out->MinLOD = desc.MinLOD;
	out->MaxLOD = desc.MaxLOD;
	out->ShaderRegister = reg;
	out->ShaderVisibility = visibilities[stage];
	return true;
}

// Only the extra registers and static samplers affect serialization. The shader
// key skips register resolution on repeat draws, independently of the layout limit.
static const Dx12ExtendedSignature* extension_for(const Dx12PipelineVariantDesc *variant, UINT stages,
		const Dx12RootSignatureInfo *signature, ID3D12Device *device, const std::shared_ptr<ShaderRecovery::Queue> &queue,
		bool preparing, const char *&failure)
{
	failure = "incompatible root signature";
	static std::atomic_flag too_many;
	auto &extended = signature->extended;
	Dx12ExtendedSignature entry = {};
	Dx12RegisterLocation location;
	bool missing = false;
	bool original = false;
	UINT64 key = 0;
	UINT reg;

	for (Dx12ShaderStage stage : graphics_stages) {
		if (stages & 1u << stage) {
			key = (key ^ stage) * 0x9e3779b97f4a7c15ull ^ variant->shaders[stage]->hash;
			for (reg = 0; reg < SHIM_SAMPLER_SLOTS; reg++) {
				D3D12_STATIC_SAMPLER_DESC sampler;
				if (!(variant->shaders[stage]->samplers & 1u << reg)
				    || Dx12LocateRegister(signature, stage, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, reg, &location)
				    || Dx12HasStaticSampler(signature, stage, reg).value_or(false))
					continue;
				// Predict the unbound default. A bound sampler changes the key.
				if (!extra_sampler(stage, reg, preparing ? nullptr : dx12_shim->shim_context->mState, &sampler))
					return NULL;
				entry.samplers.push_back(sampler);
				key = (key * 0x9e3779b97f4a7c15ull) ^ fnv_64_buf(&sampler, sizeof(sampler));
			}
		}
	}
	// Reload takes the shim lock before the worker's configuration lock.
	// The worker may only use immutable signature data and this cache.
	std::unique_lock guard(signature->extension_lock);
	signature->extension_ready.wait(guard, [&] { return !signature->extending; });
	constexpr size_t layout_limit = 64;
	constexpr size_t lookup_count = 2 * layout_limit;
	auto &lookups = signature->extension_lookup;
	if (lookups.empty())
		lookups.resize(lookup_count);
	auto &lookup = lookups[key % lookup_count];
	if (lookup.valid && lookup.key == key) {
		if (lookup.original || lookup.extension)
			failure = nullptr;
		if (!preparing && lookup.extension)
			lookup.extension->prepared = false;
		return lookup.extension;
	}

	for (Dx12ShaderStage stage : graphics_stages) {
		const Dx12ShaderInfo *shader = stages & 1u << stage ? variant->shaders[stage] : NULL;

		if (!shader)
			continue;
		if (!shader->reflected)
			goto unextended;
		auto missing_registers = [&](D3D12_DESCRIPTOR_RANGE_TYPE type, UINT64 registers, UINT base = 0) {
			UINT64 extra = 0;
			for (; registers; registers &= registers - 1) {
				const UINT bit = std::countr_zero(registers);
				if (!Dx12LocateRegister(signature, stage, type, base + bit, &location))
					extra |= 1ull << bit;
			}
			return extra;
		};
		entry.extra.uav[stage] = missing_registers(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, shader->uav);
		for (auto mask = entry.extra.uav[stage]; mask; mask &= mask - 1)
			if (!shader->uav_dimension[std::countr_zero(mask)])
				goto unextended;
		entry.extra.cbv[stage] = missing_registers(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, shader->cbv);
		// Root constants occupy b registers but cannot be resolved as CBV descriptors.
		if (entry.extra.cbv[stage]) {
			for (const auto &parameter : signature->parameters) {
				if (parameter.constant_count && !parameter.space && parameter.reg < 64 &&
				    (parameter.visibility == D3D12_SHADER_VISIBILITY_ALL || parameter.visibility == visibilities[stage]))
					entry.extra.cbv[stage] &= ~(1ull << parameter.reg);
			}
		}
		for (UINT word = 0; word < std::size(shader->srv); ++word)
			entry.extra.srv[stage][word] = missing_registers(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, shader->srv[word], word * 64);
		missing |= entry.extra.cbv[stage] || entry.extra.srv[stage][0] || entry.extra.srv[stage][1] || entry.extra.uav[stage];
	}
	if (missing || !entry.samplers.empty()) {
		size_t used = 0;
		for (auto &existing : extended) {
			if (existing == entry) {
				if (!preparing)
					existing.prepared = false;
				failure = nullptr;
				lookup = {key, &existing, false, true};
				return &existing;
			}
			used += !existing.prepared;
		}
		if ((preparing ? extended.size() : used) >= layout_limit) {
			ShaderStats::layout_full.add();
			failure = "root signature extension limit";
			if (!preparing && !too_many.test_and_set())
				Dx12DumpNote("*** Too many distinct root signature extensions.\n");
			return nullptr;
		}
		auto &invalid = signature->invalid_layouts;
		if (std::ranges::find(invalid, entry) != invalid.end())
			goto unextended;
		auto &failures = signature->failed_layouts;
		auto failed = std::ranges::find(failures, entry, &Dx12RootSignatureInfo::FailedLayout::layout);
		if (queue->lost || (failed != failures.end() && !failed->retry->claim())) {
			failure = "root signature unavailable";
			return nullptr;
		}
		signature->extending = true;
		guard.unlock();
		HRESULT hr;
		try {
			hr = Dx12ExtendRootSignature(signature, device, &entry);
		} catch (const std::bad_alloc &) {
			hr = E_OUTOFMEMORY;
		}
		guard.lock();
		signature->extending = false;
		signature->extension_ready.notify_all();
		const auto attempt = failed == failures.end() ? 1 : failed->retry->attempts + 1;
		if (failed != failures.end())
			ShaderStats::retries.add();
		if (FAILED(hr) && hr != E_INVALIDARG) {
			ShaderStats::failures.add();
			if (failed == failures.end()) {
				failures.push_back({entry, std::make_unique<ShaderRecovery::Ticket>(queue)});
				failed = failures.end() - 1;
			}
			failed->retry->fail(Dx12CreationFailure(hr));
			if (ShaderStats::enabled || RenderTrace::enabled())
				RenderTrace::shader({preparing ? "DX12.PrepareLayout" : "DX12.DrawLayout", queue->frame.load(),
					0, 0, key, hr, attempt, failed->retry->due, queue->pending()});
			failure = "root signature creation failed";
			return nullptr;
		}
		if (failed != failures.end()) {
			if (SUCCEEDED(hr))
				ShaderStats::recovered.add();
			if (ShaderStats::enabled || RenderTrace::enabled())
				RenderTrace::shader({preparing ? "DX12.PrepareLayout" : "DX12.DrawLayout", queue->frame.load(),
					0, 0, key, hr, attempt, 0, queue->pending()});
			failures.erase(failed);
		}
		if (hr == S_OK) {
			failure = nullptr;
			entry.prepared = preparing;
			extended.push_back(std::move(entry));
			lookup = {key, &extended.back(), false, true};
			return lookup.extension;
		}
		if (hr == E_INVALIDARG) {
			// Invalid layouts survive shader-key eviction without using a successful extension slot.
			if (invalid.size() == layout_limit)
				invalid.erase(invalid.begin());
			invalid.push_back(std::move(entry));
		} else if (hr == S_FALSE)
			original = true;
		else
			return NULL;
	} else
		original = true;
unextended:
	if (original)
		failure = nullptr;
	if (!preparing)
		lookup = {key, nullptr, original, true};
	return NULL;
}

void Dx12PreparePatchedPipeline(const Dx12PipelineInfo *info, ID3D12DeviceChild *owner)
{
	Dx12PipelineVariantDesc variant{};
	UINT stages = 0;
	for (auto stage : graphics_stages) {
		const UINT64 *added;
		const auto *replacement = DxilGameShader(info->shaders[stage], DxilPatchUse::Prepare, &added);
		if (!replacement)
			continue;
		UINT64 textures[2];
		if (!replacement->optional_patch_textures && patch_added_textures(added, textures))
			continue;
		variant.shaders[stage] = replacement;
		stages |= 1u << stage;
	}
	if (!stages)
		return;

	Microsoft::WRL::ComPtr<ID3D12Device> device;
	if (FAILED(owner->GetDevice(IID_PPV_ARGS(&device))))
		return;
	if (auto signature = Dx12FindRootSignature(info->root_signature)) {
		const char *failure;
		if (auto extension = extension_for(&variant, stages, signature, device.Get(), info->recovery, true, failure)) {
			variant.root_signature = extension->signature;
			variant.root_hash = extension->blob_hash;
		} else if (failure)
			return;
	} else if (info->root_signature)
		return;
	bool retry = false;
	variant.quiet = true;
	Dx12PipelineVariant(info, device.Get(), &variant, nullptr, retry, true);
}

enum class PipelineMode { ExtendSignature, OriginalShaders };

// An input layout of a mod is what the engine set that is not the game's, and
// shaders of a mod are what it set for a draw of its own. On D3D12 either
// takes the game's pipeline state made again with them, which is set on the
// list until the next draw wants another or the scope closes. The game's own
// draw is never made with a mod's shaders.
static void apply_pipeline(const ShimState *mod, bool mod_draw, PipelineMode mode, const Dx12VariantTargets *targets)
{
	ID3D12GraphicsCommandList *list = scope->list->mOrig;
	const Dx12ExtendedSignature *extension = NULL;
	ID3D12PipelineState *variant = NULL;
	Dx12PipelineVariantDesc wanted = {};
	const char *why = NULL;
	bool unsupported_shader = false;
	UINT stages = 0, patched_stages = 0, variant_stages;

	if (scope->game_layout && mod->input_layout && mod->input_layout != scope->game_layout) {
		const ShimInputLayout *layout = static_cast<const ShimInputLayout*>(mod->input_layout);
		UINT64 hash = layout->mElements.size();

		for (const D3D12_INPUT_ELEMENT_DESC &element : layout->mElements) {
			hash = hash * 0x9e3779b97f4a7c15ull ^ fnv_64_buf(element.SemanticName, strlen(element.SemanticName));
			hash = hash * 0x9e3779b97f4a7c15ull
				^ fnv_64_buf(&element.SemanticIndex, sizeof(element) - offsetof(D3D12_INPUT_ELEMENT_DESC, SemanticIndex));
		}
		wanted.layout_hash = hash;
		wanted.elements = layout->mElements.data();
		wanted.element_count = (UINT)layout->mElements.size();
	}
	if (!scope->compute && mod->blend) {
		const auto &blend = *static_cast<const ShimBlendState*>(mod->blend);
		wanted.blend = draw_blend_state(blend);
		wanted.blend_override = true;
		wanted.sample_mask = mod->sample_mask;
		wanted.sample_mask_override = !blend.mInheritSamples;
	}
	const auto *depth = static_cast<const ShimDepthStencilState*>(mod->depth_stencil);
	if (!scope->compute && depth) {
		wanted.depth_stencil = Dx12DrawDepthStencilState(depth, true);
		wanted.depth_stencil_override = true;
	}
	wanted.targets = targets;
	if (!scope->compute && mod->topology != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED) {
		const auto &game = scope->list->mState;
		const auto format = mod->ib && !ShimResourceOf(mod->ib)->foreign ? mod->ib_format : game.index_buffer.Format;
		wanted.strip_cut = Dx12ShimStripCut(mod->topology, format);
		if (mod->topology != game.topology || wanted.strip_cut)
			wanted.topology = Dx12ShimTopologyType(mod->topology);
	}
	if (targets && targets->depth == DXGI_FORMAT_UNKNOWN) {
		wanted.depth_stencil_override = true;
		wanted.depth_stencil.DepthEnable = FALSE;
		wanted.depth_stencil.StencilEnable = FALSE;
	}
	const bool replace_shaders = mode != PipelineMode::OriginalShaders && !scope->compute && !scope->skin;
	if (mod_draw && replace_shaders) {
		for (Dx12ShaderStage stage : graphics_stages) {
			const ShimShader *shader = mod_shader_form(mod, stage);

			if (!shader) {
				if (mod->stages[stage].shader_unbound && scope->pipeline->shaders[stage]) {
					wanted.removed_stages |= 1u << stage;
					continue;
				}
				// A mod draw can keep a game's shader for a stage it does not
				// replace. Apply DXIL ShaderRegex patches to that stage too.
				const Dx12ShaderInfo *patched = patched_game_shader(mod, stage, scope->patched_srvs[stage]);
				if (patched) {
					wanted.shaders[stage] = patched;
					patched_stages |= 1u << stage;
				}
				continue;
			}
			if (!Dx12ShimSupportsShaderBindings(shader)) {
				unsupported_shader = true;
				break;
			}
			shader_info_of_mod(shader, &scope->mod_shaders[stage]);
			wanted.shaders[stage] = &scope->mod_shaders[stage];
			stages |= 1u << stage;
		}
	} else if (replace_shaders && scope->marking != MarkingMode::ORIGINAL) {
		for (Dx12ShaderStage stage : graphics_stages) {
			if (scope->marking == MarkingMode::PINK && stage == DX12_STAGE_PS && scope->pipeline->shaders[stage]) {
				auto &pink = scope->mod_shaders[stage];
				if (scope->pipeline->shaders[stage]->dxil) {
					auto *code = HuntingPixelShader(false);
					if (!code)
						continue;
					pink = {};
					pink.stage = stage;
					pink.dxil = pink.reflected = true;
					pink.bytecode = static_cast<const BYTE*>(code->GetBufferPointer());
					pink.size = (UINT)code->GetBufferSize();
					pink.hash = fnv_64_buf(pink.bytecode, pink.size);
					pink.targets = Dx12ReadPixelTargets(pink.bytecode, pink.size, pink.target_mask);
				} else if (G->mPinkingShader) {
					shader_info_of_mod(ShimShaderOf(G->mPinkingShader), &pink);
				} else {
					continue;
				}
				wanted.shaders[stage] = &pink;
				continue;
			}
			const Dx12ShaderInfo *patched = patched_game_shader(mod, stage, scope->patched_srvs[stage]);

			if (!patched)
				continue;
			wanted.shaders[stage] = patched;
			patched_stages |= 1u << stage;
		}
	}
	if (unsupported_shader) {
		wanted = {};
		stages = patched_stages = 0;
	}
	// A pixel shader of a mod reads what the stage before it wrote in the
	// D3D11 game, which the D3D12 game's may not all write
	if (stages & 1u << DX12_STAGE_PS) {
		static const Dx12ShaderStage upstream_stages[] = { DX12_STAGE_GS, DX12_STAGE_DS, DX12_STAGE_VS };
		const Dx12ShaderInfo *upstream = NULL, *fitted = NULL;
		std::string unfit;

		for (Dx12ShaderStage stage : upstream_stages) {
			if (wanted.removed_stages & 1u << stage)
				continue;
			upstream = wanted.shaders[stage] ? wanted.shaders[stage] : scope->pipeline->shaders[stage];
			if (upstream)
				break;
		}
		if (upstream && Dx12DxcFitPixelShader(wanted.shaders[DX12_STAGE_PS], upstream, &fitted,
				G->dx12_dump_hashes ? &unfit : NULL) < 0) {
			wanted.shaders[DX12_STAGE_PS] = NULL;
			stages &= ~(1u << DX12_STAGE_PS);
			stats.custom_failed++;
			scope->custom_failed = true;
			if (G->dx12_dump_hashes)
				note_custom_shader_failure(1u << DX12_STAGE_PS, unfit.c_str());
		} else if (fitted) {
			wanted.shaders[DX12_STAGE_PS] = fitted;
		}
	}

	variant_stages = stages | patched_stages;
	if (variant_stages && mode == PipelineMode::ExtendSignature && scope->signature) {
		extension = extension_for(&wanted, variant_stages, scope->signature, dx12_shim->device, scope->pipeline->recovery, false, why);
		if (why) {
			scope->fallback = why;
			if (stages || wanted.removed_stages) {
				stats.custom_failed++;
				scope->custom_failed = true;
			}
			return apply_pipeline(mod, mod_draw, PipelineMode::OriginalShaders, targets);
		}
	}
	if (extension) {
		wanted.root_signature = extension->signature;
		wanted.root_hash = extension->blob_hash;
	}

	// A state the game's pipeline cannot be made with costs the mod its
	// states, not its shaders or layout. Only the second try's failure is
	// noted, as that is the shaders' or layout's.
	wanted.quiet = !targets && (wanted.blend_override || wanted.depth_stencil_override)
		&& (wanted.elements || variant_stages || wanted.removed_stages);
	bool retry_patch = false;
	if (wanted.targets || wanted.topology || wanted.elements || variant_stages || wanted.shaders[DX12_STAGE_PS]
			|| wanted.removed_stages || wanted.blend_override || wanted.depth_stencil_override)
		variant = Dx12PipelineVariant(scope->pipeline, dx12_shim->device, &wanted, &why, retry_patch);
	if (!variant && wanted.quiet) {
		wanted.blend_override = wanted.sample_mask_override = wanted.depth_stencil_override = false;
		wanted.quiet = false;
		variant = Dx12PipelineVariant(scope->pipeline, dx12_shim->device, &wanted, &why, retry_patch);
		if (variant) {
			static bool noted;
			log_once(&noted, "A mod's blend or depth/stencil state cannot be applied to the game's pipeline. The draw uses the mod's shaders with the game's state.");
		}
	}
	if (retry_patch)
		return apply_pipeline(mod, mod_draw, mode, targets);
	if (!variant && why)
		scope->fallback = why;
	scope->blend_overridden = variant && wanted.blend_override;
	scope->depth_write_override.reset();
	if (variant && wanted.depth_stencil_override)
		scope->depth_write_override = Dx12DepthStencilAccess::From(wanted.depth_stencil).writes != 0;
	scope->stencil_ref_overridden = variant && wanted.depth_stencil_override && depth && !depth->mInheritRef;
	if (variant && extension)
		scope->extension = *extension;
	else
		scope->extension.signature = NULL;

	for (Dx12ShaderStage stage : graphics_stages) {
		if (variant && (wanted.removed_stages & 1u << stage))
			scope->shaders[stage] = NULL;
		else
			scope->shaders[stage] = variant && wanted.shaders[stage] ? wanted.shaders[stage] : scope->pipeline->shaders[stage];
	}
	scope->custom_stages = variant ? stages : 0;
	scope->patched_stages = variant ? patched_stages : 0;
	scope->pixel_patch_only = scope->patched_stages == (1u << DX12_STAGE_PS) && !stages &&
		!wanted.removed_stages && !wanted.elements && !wanted.topology && !wanted.targets &&
		!wanted.blend_override && !wanted.depth_stencil_override;
	if (stages && variant) {
		stats.custom_draws++;
		stats.custom_extended += scope->extension.signature != NULL;
	} else if (unsupported_shader || stages || wanted.removed_stages && !variant) {
		stats.custom_failed++;
		scope->custom_failed = true;
		if (!unsupported_shader && G->dx12_dump_hashes)
			note_custom_shader_failure(stages, why);
	}
	if (patched_stages && !variant && G->dx12_dump_hashes) {
		static bool noted;
		log_once(&noted, why ? why : "A patched DXIL shader's pipeline variant could not be made. The original shader was used.");
	}

	if (G->dx12_dump_hashes && mod->input_layout && mod->input_layout != scope->game_layout)
		note_input_layout(static_cast<const ShimInputLayout*>(mod->input_layout), variant);

	if (variant == scope->variant)
		return;
	list->SetPipelineState(variant ? variant : scope->list->mState.pipeline);
	if (variant)
		Dx12ShimPin(scope->list, variant);
	scope->variant = variant;
}

static bool apply_bound_resources(const ShimState *mod, std::optional<Dx12GameListResources> &resources)
{
	const auto *stages = scope->compute ? compute_stages : graphics_stages;
	const size_t stage_count = scope->compute ? ARRAYSIZE(compute_stages) : ARRAYSIZE(graphics_stages);
	for (auto stage : std::span(stages, stage_count)) {
		const auto &bound = mod->stages[stage];
		for (UINT word = 0; word < ARRAYSIZE(bound.srv_mask); ++word) {
			auto mask = bound.srv_mask[word];
			for (; mask; mask &= mask - 1) {
				const auto slot = word * 32 + std::countr_zero(mask);
				const auto *view = ShimViewOf(bound.srvs[slot]);
				const auto *resource = view->resource;
				const bool incomplete = view->incomplete();
				if ((incomplete || (resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
				    && !resource->foreign && scope->shaders[stage] && srv_may_be_declared(scope->shaders[stage], slot)) {
					if (incomplete || scope->list->mInRenderPass || scope->list->mBundle)
						return false;
					if (!resources)
						resources.emplace(scope->list);
					const auto state = scope->compute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
						: D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
					if (!resources->TransitionView(view, state))
						return false;
				}
				// Patch-only slots must pass the shared-table check before any descriptor is written.
				if ((scope->patched_stages & (1u << stage)) && (scope->patched_srvs[stage][slot / 64] & (1ull << (slot % 64))))
					continue;
				apply_shader_resource(stage, slot, bound.srvs[slot]);
			}
		}
		for (auto mask = bound.cb_mask | bound.cb_unbound; mask; mask &= mask - 1) {
			if (!apply_constant_buffer(stage, std::countr_zero(mask), &bound))
				return false;
		}
	}
	return true;
}

// Makes the next draw or dispatch on the list use what the mod has bound in
// place of what the game has, as far as that can be done. Whatever an earlier
// call left on the list goes first: the mod may have unbound it since.
static bool apply_overrides(bool mod_draw, std::optional<Dx12GameListResources> &writes, const Dx12VariantTargets *targets = nullptr)
{
	const ShimState *mod = dx12_shim->shim_context->mState;
	const Dx12CmdState *game = &scope->list->mState;
	ID3D12GraphicsCommandList *list = scope->list->mOrig;
	D3D12_GPU_DESCRIPTOR_HANDLE extra_tables[DX12_STAGE_COUNT];
	D3D12_VERTEX_BUFFER_VIEW vb;
	D3D12_INDEX_BUFFER_VIEW ib;
	SkinOutput *first_output = NULL;
	UINT slot, size, mask;
	unsigned long bit;

	auto &batch = scope->list->mDeferredWrites;
	const UINT reads = batch ? batch->guarded_reads : 0;
	auto guard_inputs = [&] {
		if (batch && batch->guarded_reads != reads) {
			if (!writes)
				writes.emplace(scope->list);
			writes->GuardWrites();
		}
	};
	restore_overrides();
	// Before the bindings, which go by the shaders of the draw
	scope->custom_failed = false;
	scope->fallback = "";
	std::ranges::fill(scope->bound_srvs, TextureSlots{});
	if (RenderTrace::enabled())
		memset(scope->patched_srvs, 0, sizeof(scope->patched_srvs));
	apply_pipeline(mod, mod_draw, PipelineMode::ExtendSignature, targets);
	auto discard_custom_pipeline = [&] {
		writes.reset();
		if (scope->custom_stages) {
			stats.custom_draws--;
			stats.custom_extended -= scope->extension.signature != nullptr;
			stats.custom_failed++;
			scope->custom_failed = true;
		}
	};
	if (scope->extension.signature && !write_extra_tables(mod, extra_tables, writes)) {
		static bool no_room;

		log_once(&no_room, "Extra descriptors for the mod's shaders were unavailable or a writable UAV was bound.");
		discard_custom_pipeline();
		scope->fallback = "extension bindings unavailable";
		apply_pipeline(mod, mod_draw, PipelineMode::OriginalShaders, targets);
	}
	// With the game's heaps and tables the draw reads all it would have,
	// but for what a mod binds through a table
	if (scope->heaps_changed && !grow_side_tables()) {
		static bool no_growth;

		log_once(&no_growth, "The tables of a draw could not be copied again to a heap of ours for shaders that read further. What a mod replaces in them was ignored.");
		restore_heaps();
		scope->side_impossible = true;
		// Those are in the side heap as well
		if (scope->extension.signature) {
			discard_custom_pipeline();
			scope->fallback = "descriptor heap unavailable";
			apply_pipeline(mod, mod_draw, PipelineMode::OriginalShaders, targets);
		}
	}
	use_root_signature(scope->extension.signature);
	for (Dx12ShaderStage stage : graphics_stages) {
		if (scope->extension.signature && scope->extension.parameters[stage] >= 0)
			list->SetGraphicsRootDescriptorTable(scope->extension.parameters[stage], extra_tables[stage]);
	}

	bool ready = apply_bound_resources(mod, writes);
	if (ready && (scope->custom_stages || scope->patched_stages) && !apply_shader_resources(mod, writes)) {
		discard_custom_pipeline();
		restore_list();
		scope->custom_failed = true;
		scope->fallback = "patch bindings unavailable";
		apply_pipeline(mod, mod_draw, PipelineMode::OriginalShaders, targets);
		ready = apply_bound_resources(mod, writes);
	}
	if (!ready || (!scope->compute && !scope->variant && mod->topology != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED
	    && Dx12ShimTopologyType(mod->topology) != Dx12ShimTopologyType(game->topology))) {
		writes.reset();
		restore_list();
		return false;
	}
	bind_changed_tables();

	if (scope->compute) {
		guard_inputs();
		return true;
	}
	if (scope->blend_overridden) {
		const auto inherit = static_cast<const ShimBlendState*>(mod->blend)->mInheritFactors;
		FLOAT factors[4];
		for (UINT i = 0; i < 4; ++i)
			factors[i] = inherit & (1u << i) ? game->blend_factor[i] : mod->blend_factor[i];
		list->OMSetBlendFactor(factors);
		scope->blend_factor_changed = true;
	}
	if (scope->stencil_ref_overridden) {
		list->OMSetStencilRef(mod->stencil_ref);
		scope->stencil_ref_changed = true;
	}

	for (slot = 0; slot < ARRAYSIZE(mod->vbs) && slot < ARRAYSIZE(game->vertex_buffers); slot++) {
		if (!mod->vbs[slot])
			continue;
		const auto *resource = ShimResourceOf(mod->vbs[slot]);
		if (resource->skin_va) {
			// What the mod kept of another draw, see Dx12ScopeVertexBuffer
			SkinOutput *output = skin_outputs.empty() ? NULL : find_skin_output(resource->skin_va);

			if (!output || !output->vertices)
				continue;
			vb.BufferLocation = output->buffer->GetGPUVirtualAddress();
			vb.SizeInBytes = output->vertices * output->stride;
			vb.StrideInBytes = output->stride;
			list->IASetVertexBuffers(slot, 1, &vb);
			if (!slot && scope->list->mRays.TracksScene()) {
				scope->list->mRays.vb = vb;
				scope->list->mRays.skin = output->ray_skin;
			}
			scope->vbs_changed |= 1u << slot;
			if (slot == 0) {
				scope->skin_vb0_for_game = resource->skin_va == game->vertex_buffers[0].BufferLocation;
				scope->skin_vb0_replaced = !scope->skin_vb0_for_game;
			}
			Dx12ShimPin(scope->list, output->buffer);
			output->frame = dx12_frame;
			stats.skin_swapped++;
			continue;
		}
		if (resource->foreign)
			continue;
		ID3D11Buffer *bound = mod->vbs[slot], *unpacked = NULL;

		vb.StrideInBytes = mod->vb_strides[slot];
		if (vb.StrideInBytes && game->vertex_buffers[slot].StrideInBytes == vb.StrideInBytes + 4 && !mod->vb_offsets[slot])
			unpacked = unpacked_buffer(bound, slot, vb.StrideInBytes);
		if (unpacked) {
			bound = unpacked;
			vb.StrideInBytes += 4;
		}
		vb.BufferLocation = Dx12ShimGameBufferAddress(bound, scope->list, &size);
		if (!vb.BufferLocation || mod->vb_offsets[slot] >= size)
			continue;
		vb.BufferLocation += mod->vb_offsets[slot];
		vb.SizeInBytes = size - mod->vb_offsets[slot];
		if (G->dx12_dump_hashes && game->vertex_buffers[slot].StrideInBytes
		    && game->vertex_buffers[slot].StrideInBytes != vb.StrideInBytes)
			note_stride_mismatch(slot, vb.StrideInBytes);
		list->IASetVertexBuffers(slot, 1, &vb);
		if (!slot && scope->list->mRays.TracksScene()) {
			scope->list->mRays.vb = vb;
			scope->list->mRays.skin = 0;
		} else if (slot && scope->list->mRays.TracksMaterials() &&
				(!scope->variant || !mod->input_layout || mod->input_layout == scope->game_layout)) {
			auto *buffer = static_cast<ShimBuffer*>(bound);
			const auto &r = buffer->r;
			auto *immutable = r.cpu_only ? r.game_upload : r.read_only_file ? r.resource : nullptr;
			scope->list->mRays.streams.push_back({slot, mod->vb_offsets[slot], r.byte_width,
				buffer->id, r.version, vb, immutable});
		}
		scope->vbs_changed |= 1u << slot;
		if (slot == 0)
			scope->skin_vb0_replaced = vb.BufferLocation != game->vertex_buffers[0].BufferLocation
				|| vb.StrideInBytes != game->vertex_buffers[0].StrideInBytes;
		else if (slot == 1)
			scope->skin_uv_applied = true;
	}

	// Where the game has a buffer bound that a mod had skinned to another
	// instead, see skin_draw
	for (mask = skin_outputs.empty() ? 0 : scope->pipeline->vb_slots & ~scope->vbs_changed; _BitScanForward(&bit, mask); mask &= mask - 1) {
		SkinOutput *output;

		if (bit >= ARRAYSIZE(game->vertex_buffers) || !game->vertex_buffers[bit].BufferLocation)
			continue;
		output = find_skin_output(game->vertex_buffers[bit].BufferLocation);
		// Another buffer of the mesh as it was skinned, which the game
		// keeps of an earlier frame to tell how far the vertices moved.
		// With no vertices of the mod in it, those of this frame do
		// better than the game's, which the mod's indices do not go with.
		if ((!output || !output->vertices) && first_output && bit
		    && game->vertex_buffers[bit].StrideInBytes == game->vertex_buffers[0].StrideInBytes
		    && game->vertex_buffers[bit].SizeInBytes == game->vertex_buffers[0].SizeInBytes) {
			output = first_output;
			stats.skin_stood_in++;
		}
		if (!output || !output->vertices)
			continue;
		if (!bit) {
			first_output = output;
			scope->skin_vb0_for_game = true;
		}
		vb.BufferLocation = output->buffer->GetGPUVirtualAddress();
		vb.SizeInBytes = output->vertices * output->stride;
		vb.StrideInBytes = game->vertex_buffers[bit].StrideInBytes;
		list->IASetVertexBuffers(bit, 1, &vb);
		if (!bit && scope->list->mRays.TracksScene()) {
			scope->list->mRays.vb = vb;
			scope->list->mRays.skin = output->ray_skin;
		}
		scope->vbs_changed |= 1u << bit;
		Dx12ShimPin(scope->list, output->buffer);
		output->frame = dx12_frame;
		stats.skin_swapped++;
	}

	// Only for a mod's own draws: the game's own are of its mesh, which
	// goes with what the game wrote
	for (mask = mod_draw && dx12_standins_live ? scope->pipeline->vb_slots & ~scope->vbs_changed : 0; _BitScanForward(&bit, mask); mask &= mask - 1) {
		D3D11_BUFFER_DESC written_desc;
		Published *written;
		UINT64 offset;

		if (bit >= ARRAYSIZE(game->vertex_buffers) || !game->vertex_buffers[bit].BufferLocation)
			continue;
		written = written_buffer_at(game->vertex_buffers[bit], &offset);
		if (!written)
			continue;
		written->standin->GetDesc(&written_desc);
		vb.BufferLocation = Dx12ShimGameBufferAddress(written->standin, scope->list, &size);
		if (!vb.BufferLocation || offset >= written_desc.ByteWidth)
			continue;
		vb.BufferLocation += offset;
		vb.SizeInBytes = written_desc.ByteWidth - (UINT)offset;
		vb.StrideInBytes = game->vertex_buffers[bit].StrideInBytes;
		list->IASetVertexBuffers(bit, 1, &vb);
		if (!bit && scope->list->mRays.TracksScene()) {
			scope->list->mRays.vb = vb;
			scope->list->mRays.skin = 0;
		}
		scope->vbs_changed |= 1u << bit;
		written->frame = dx12_frame;
		written->standin_drawn = true;
		stats.written_swapped++;
	}

	if (mod->ib && !ShimResourceOf(mod->ib)->foreign) {
		ib.BufferLocation = Dx12ShimGameBufferAddress(mod->ib, scope->list, &size);
		const UINT width = Dx12IndexWidth(mod->ib_format);
		// CPU uploads include constant-buffer alignment padding.
		const UINT bytes = ShimResourceOf(mod->ib)->byte_width;
		if (ib.BufferLocation && width && !(mod->ib_offset % width) && mod->ib_offset < size &&
				(!bytes || mod->ib_offset < bytes)) {
			ib.BufferLocation += mod->ib_offset;
			ib.SizeInBytes = (bytes ? min(size, bytes) : size) - mod->ib_offset;
			ib.Format = mod->ib_format;
			list->IASetIndexBuffer(&ib);
			scope->index_replacement = ib;
			if (scope->list->mRays.TracksScene())
				scope->list->mRays.ib = ib;
			// The hash of the vertex buffer the mod has for these
			// indices did not match, most likely
			if (G->dx12_dump_hashes && !(scope->vbs_changed & 1) && game->vertex_buffers[0].BufferLocation)
				note_stride_mismatch(0, 0);
		}
	}

	if (mod->topology != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED && (D3D12_PRIMITIVE_TOPOLOGY)mod->topology != game->topology) {
		list->IASetPrimitiveTopology((D3D12_PRIMITIVE_TOPOLOGY)mod->topology);
		scope->topology_changed = true;
	}
	guard_inputs();
	return true;
}

static void note_skin_draw_bindings(bool indexed, bool submitted = true)
{
	if (scope->skin_vb0_replaced)
		return;
	scope->skin_draw_submitted |= submitted;
	const auto &state = *dx12_shim->shim_context->mState;
	if (indexed && scope->index_replacement.BufferLocation && state.skin_ib.command)
		scope->skin_draw_bindings.push_back(state.skin_ib);
	if (scope->skin_uv_applied && state.skin_uv.command)
		scope->skin_draw_bindings.push_back(state.skin_uv);
}

static bool matches_pending_skin_index(bool check_positions)
{
	if (!scope->confirm_skin || !scope->index_replacement.BufferLocation)
		return false;
	const auto &state = *dx12_shim->shim_context->mState;
	const auto &binding = state.skin_ib;
	if (!binding.override)
		return false;
	const auto noted = skin_noted.find(scope->list->mState.vertex_buffers[0].BufferLocation);
	if (noted == skin_noted.end())
		return false;
	const SkinNoted &mesh = noted->second;
	const auto matches = [&](const Dx12SkinCandidate &candidate, UINT capacity_bytes) {
		if (!candidate.ib || candidate.original_position == mesh.weights_hash
		    || (mesh.position && mesh.position != candidate.position) || !skin_candidate_fits(mesh, candidate, capacity_bytes))
			return false;
		const bool matches_index = candidate.binding ? binding == SkinBindingSource{ candidate.override, candidate.binding }
			: matches_skin_group(candidate, *binding.override, SkinRole::INDEX);
		if (!matches_index || !check_positions)
			return matches_index;
		const auto &resources = G->dx12_inferred_skin_candidates.position_resources;
		const auto positions = resources.find(candidate.original_position ? candidate.original_position : candidate.position);
		return positions != resources.end() && std::ranges::any_of(positions->second, [&](const CustomResource *resource) {
			return resource->resource == state.vbs[0] && resource->offset == state.vb_offsets[0]
				&& (!resource->stride || resource->stride == state.vb_strides[0]);
		});
	};
	const auto candidates = find_skin_candidates(mesh.output_hash);
	const auto &groups = G->dx12_inferred_skin_candidates.groups;
	return std::ranges::any_of(candidates.explicit_candidates, [&](const auto &candidate) { return matches(candidate, 0); })
	    || std::ranges::any_of(candidates.inferred_groups, [&](const auto &group) {
		return std::ranges::any_of(groups[group.group], [&](const auto &candidate) { return matches(candidate, group.capacity_bytes); });
	});
}

static bool defer_skin_index_draw()
{
	if ((scope->vbs_changed & 1) || !matches_pending_skin_index(false))
		return false;

	note_skin_draw_bindings(true, false);
	restore_list();
	return true;
}

// What a draw of a mod came to, once for each kind of them
static void note_mod_draw(bool indexed, UINT count, UINT start, bool apart = false)
{
	static std::unordered_set<UINT64> noted;
	const ShimState *mod = dx12_shim->shim_context->mState;
	const Dx12CmdState *game = &scope->list->mState;
	const Dx12PipelineInfo *pipeline = scope->pipeline;
	const ShimStageState *ps = &mod->stages[DX12_STAGE_PS];
	char text[1024], part[96];
	unsigned long bit;
	UINT mask, word;
	UINT64 key;

	key = (pipeline->shaders[DX12_STAGE_VS] ? pipeline->shaders[DX12_STAGE_VS]->hash : 0) * 31
		+ game->index_buffer.BufferLocation * 7 + game->vertex_buffers[0].BufferLocation + count * 0x9e3779b97f4a7c15ull + start;
	// Once more for other formats of the game's textures or other textures
	// of the mod, which is what differs where a mod picks them by format,
	// and for shaders of the mod's
	key = key * 31 + ps->srv_mask[0];
	key = key * 31 + apart;
	for (Dx12ShaderStage stage : graphics_stages) {
		if (apart) {
			const ShimShader *shader = ShimShaderOf(mod->stages[stage].shader);
			key = key * 31 + (shader ? shader->hash : 0);
		} else {
			key = key * 31 + (scope->custom_stages & 1u << stage ? scope->shaders[stage]->hash : 0);
		}
	}
	for (word = 0; word < 8 && scope->signature; word++) {
		Dx12DescriptorSlot view = {};

		if (Dx12ResolveRegister(game, scope->signature, DX12_STAGE_PS, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, word, &view) && view.resource)
			key = key * 131 + view.format + 1;
		else
			key *= 131;
	}
	if (noted.size() >= 3000 || !noted.insert(key).second)
		return;

	if (apart) {
		const ShimShader *vs = ShimShaderOf(mod->stages[DX12_STAGE_VS].shader);
		const ShimShader *pixel = ShimShaderOf(ps->shader);
		Dx12DumpNote("Mod draw: %u from %u%s offscreen, vs %016llx ps %016llx\n",
			count, start, indexed ? " indexed" : "", vs->hash, pixel ? pixel->hash : 0);
		return;
	}

	_snprintf_s(text, _TRUNCATE, "Mod draw: %u from %u%s, vs %016llx%s ps %016llx%s, the game's index buffer %s%s. Vertex buffers:",
		count, start, indexed ? " indexed" : "",
		scope->shaders[DX12_STAGE_VS] ? scope->shaders[DX12_STAGE_VS]->hash : 0,
		scope->custom_stages & 1u << DX12_STAGE_VS ? " (the mod's)" : "",
		scope->shaders[DX12_STAGE_PS] ? scope->shaders[DX12_STAGE_PS]->hash : 0,
		scope->custom_stages & 1u << DX12_STAGE_PS ? " (the mod's)" : scope->custom_failed ? " (the mod's could not be)" : "",
		scope->index_replacement.BufferLocation ? "replaced" : "kept", scope->heaps_changed ? ", tables in our heap" : "");
	for (mask = pipeline->vb_slots; _BitScanForward(&bit, mask); mask &= mask - 1) {
		const D3D12_VERTEX_BUFFER_VIEW *view;

		if (bit >= ARRAYSIZE(game->vertex_buffers))
			break;
		view = &game->vertex_buffers[bit];
		if (mod->vbs[bit] && ShimResourceOf(mod->vbs[bit])->skin_va && (scope->vbs_changed & 1u << bit))
			_snprintf_s(part, _TRUNCATE, " %lu=skinned for a mod and kept (the game's stride %u)", bit, view->StrideInBytes);
		else if (mod->vbs[bit] && (scope->vbs_changed & 1u << bit))
			_snprintf_s(part, _TRUNCATE, " %lu=the mod's of stride %u (the game's %u)", bit, mod->vb_strides[bit], view->StrideInBytes);
		else if (mod->vbs[bit])
			_snprintf_s(part, _TRUNCATE, " %lu=THE GAME'S, the mod's could not be bound (stride %u, %u bytes)", bit, view->StrideInBytes, view->SizeInBytes);
		else if (scope->vbs_changed & 1u << bit)
			_snprintf_s(part, _TRUNCATE, " %lu=skinned for a mod (stride %u)", bit, view->StrideInBytes);
		else
			_snprintf_s(part, _TRUNCATE, " %lu=the game's (stride %u, %u bytes)", bit, view->StrideInBytes, view->SizeInBytes);
		strncat_s(text, part, _TRUNCATE);
	}
	strncat_s(text, ". Textures of the mod at ps-t", _TRUNCATE);
	for (word = 0; word < ARRAYSIZE(ps->srv_mask); word++) {
		for (mask = ps->srv_mask[word]; _BitScanForward(&bit, mask); mask &= mask - 1) {
			_snprintf_s(part, _TRUNCATE, " %lu", word * 32 + bit);
			strncat_s(text, part, _TRUNCATE);
		}
	}
	Dx12DumpNote("%s\n", text);

	// What a mod that picks its textures by the format of the game's had
	// to go by, and what it bound: format of the view/of the resource
	_snprintf_s(text, _TRUNCATE, "  ps textures of %u from %u:", count, start);
	for (word = 0; word < 12; word++) {
		Dx12DescriptorSlot view = {};
		Dx12ResourceInfo info = {};
		ID3D11ShaderResourceView *bound = ps->srvs[word];

		if (!scope->signature || !Dx12ResolveRegister(game, scope->signature, DX12_STAGE_PS, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, word, &view)
		    || !view.resource)
			continue;
		Dx12GetResourceInfo(view.resource, &info);
		_snprintf_s(part, _TRUNCATE, " t%u game %u/%d %llux%u", word, view.format, info.desc.Format, info.desc.Width, info.desc.Height);
		strncat_s(text, part, _TRUNCATE);
		if (bound) {
			const ShimView *mod_view = ShimViewOf(bound);

			_snprintf_s(part, _TRUNCATE, " mod %d/%d %llux%u%s", static_cast<ShimShaderResourceView*>(bound)->mDesc.Format,
				mod_view->resource->desc.Format, mod_view->resource->desc.Width, mod_view->resource->desc.Height,
				mod_view->resource->foreign ? " (the game's)" : !mod_view->resource->resource ? " NO RESOURCE" : "");
			strncat_s(text, part, _TRUNCATE);
		}
		strncat_s(text, ",", _TRUNCATE);
	}
	Dx12DumpNote("%s\n", text);
}

static bool has_draw_targets(const ShimState &state)
{
	if (!state.targets_set)
		return false;
	if (state.stages[DX12_STAGE_VS].shader && (state.dsv || std::ranges::any_of(state.rtvs, [](auto *view) { return view != nullptr; })))
		return true;
	if (state.dsv != Dx12ScopeDepthStencil())
		return true;
	for (UINT i = 0; i < ARRAYSIZE(state.rtvs); ++i)
		if (state.rtvs[i] != Dx12ScopeRenderTarget(i))
			return true;
	return false;
}

static bool check_mod_indices(std::span<const ModDraw> draws, bool game_target)
{
	auto *ib = dx12_shim->shim_context->mState->ib;
	const auto &view = ib && !ShimResourceOf(ib)->foreign ? scope->index_replacement : scope->list->mState.index_buffer;
	for (const auto &draw : draws) {
		if (!draw.count || !draw.instances || Dx12ContainsIndices(view, draw.start, draw.count))
			continue;
		DesktopDiagnostics::Record(G->frame_no, {"draw", "invalid_indices", scope->list});
		if (game_target) {
			scope->rejected_indices = true;
			if (scope->list->mRays.TracksScene())
				scope->list->mRays.RejectedIndices(scope->list, view, draw.start, draw.count);
		}
		return false;
	}
	return true;
}

static void trace_shader_draw()
{
	if (!RenderTrace::enabled())
		return;
	auto &game = scope->list->mState;
	for (auto stage : graphics_stages) {
		const auto *original = scope->pipeline->shaders[stage];
		const auto *active = scope->variant ? scope->shaders[stage] : original;
		if (!original && !active)
			continue;
		const auto &bound = scope->bound_srvs[stage].words;
		const bool patched = scope->variant && (scope->patched_stages & (1u << stage));
		RenderTrace::draw(scope->pipeline->recovery->frame.load(), {
			original ? original->hash : 0, active ? active->hash : 0, UINT64(scope->variant ? scope->variant : game.pipeline),
			UINT64(scope->root_signature ? scope->root_signature : game.graphics.signature),
			{scope->patched_srvs[stage][0], scope->patched_srvs[stage][1]},
			{patched ? bound[0] : 0, patched ? bound[1] : 0}, scope->fallback, unsigned(stage)});
	}
}

static bool record_mod_draw(bool indexed, const ModDraw &draw);

bool Dx12DrawHasSamples(const ShimState &mod, bool inherit_pipeline)
{
	const UINT mask = inherit_pipeline && (!mod.blend || static_cast<ShimBlendState*>(mod.blend)->mInheritSamples)
		? scope->pipeline->sample_mask : mod.sample_mask;
	if (mask & 1)
		return true;
	if (!mask)
		return false;
	const auto *view = ShimViewOf(mod.dsv);
	if (!view) {
		for (auto *rtv : mod.rtvs)
			if ((view = ShimViewOf(rtv)))
				break;
	}
	return !view || UINT(std::countr_zero(mask)) < view->resource->desc.SampleDesc.Count;
}

static Dx12DepthStencilAccess draw_depth_stencil_access(const ShimState &mod, bool inherit_pipeline)
{
	if (!Dx12DrawHasSamples(mod, inherit_pipeline))
		return {0, 0, true};
	if (!mod.dsv)
		return {0, 0};
	const auto *depth = static_cast<const ShimDepthStencilState*>(mod.depth_stencil);
	return Dx12DepthStencilAccess::From(Dx12DrawDepthStencilState(depth, inherit_pipeline));
}

UINT Dx12DrawColorWrites(const ShimState &mod, bool inherit_pipeline)
{
	if (draw_depth_stencil_access(mod, inherit_pipeline).blocks_color)
		return 0;
	const auto &ps = mod.stages[DX12_STAGE_PS];
	UINT colors;
	if (ps.shader) {
		const auto *shader = inherit_pipeline ? mod_shader_form(&mod, DX12_STAGE_PS) : ShimShaderOf(ps.shader);
		colors = shader->target_mask;
	} else {
		if (!inherit_pipeline || ps.shader_unbound || !Dx12ScopeHasShader(DX12_STAGE_PS))
			return 0;
		UINT64 added[2];
		const auto *patched = patched_game_shader(&mod, DX12_STAGE_PS, added);
		colors = (patched ? patched : scope->pipeline->shaders[DX12_STAGE_PS])->target_mask;
	}
	if (mod.blend) {
		const auto &blend = *static_cast<ShimBlendState*>(mod.blend);
		return colors & (inherit_pipeline ? Dx12ColorWriteMask(draw_blend_state(blend)) : Dx12ColorWriteMask(blend.mDesc));
	}
	return inherit_pipeline ? colors & scope->pipeline->color_writes : colors;
}

static bool draw_with_game_pipeline(const ShimState &mod, bool indexed, const ModDraw &draw)
{
	const auto &game = scope->list->mState;
	if (!mod.viewport_count && !game.viewport_count)
		return false;
	Dx12VariantTargets targets = {};
	if (mod.rasterizer)
		targets.rasterizer = Dx12ShimRasterizer(static_cast<ShimRasterizerState*>(mod.rasterizer)->mDesc);

	const auto *depth = ShimViewOf(mod.dsv);
	const ShimView *first = nullptr;
	auto compatible = [&](const ShimView *view) {
		if (!view->handle.ptr || view->read_only_planes)
			return false;
		const auto &desc = view->resource->desc;
		if (!first) {
			first = view;
			targets.samples = desc.SampleDesc;
			return true;
		}
		const auto &other = first->resource->desc;
		return desc.SampleDesc.Count == targets.samples.Count && desc.SampleDesc.Quality == targets.samples.Quality
			&& max(1ull, desc.Width >> view->range.mip) == max(1ull, other.Width >> first->range.mip)
			&& max(1u, desc.Height >> view->range.mip) == max(1u, other.Height >> first->range.mip)
			&& view->range.slices == first->range.slices;
	};
	for (UINT i = 0; i < ARRAYSIZE(mod.rtvs); ++i) {
		const auto *view = ShimViewOf(mod.rtvs[i]);
		if (!view)
			continue;
		if (i != targets.colors.NumRenderTargets || !compatible(view))
			return false;
		if (view->incomplete() && (Dx12DrawColorWrites(mod, true) & (1u << i)))
			return false;
		targets.colors.RTFormats[targets.colors.NumRenderTargets++] = view->format;
	}
	if (depth) {
		if (depth->incomplete(draw_depth_stencil_access(mod, true).tests) || !compatible(depth))
			return false;
		targets.depth = depth->format;
	}
	if (!first || (indexed && !mod.ib && !game.index_buffer.BufferLocation))
		return false;

	Dx12GameListResources outputs(scope->list);
	D3D12_CPU_DESCRIPTOR_HANDLE handles[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT];
	for (UINT i = 0; i < targets.colors.NumRenderTargets; ++i) {
		const auto *view = ShimViewOf(mod.rtvs[i]);
		if (!outputs.TransitionView(view, D3D12_RESOURCE_STATE_RENDER_TARGET))
			return false;
		handles[i] = view->handle;
	}
	if (depth && !outputs.TransitionView(depth, D3D12_RESOURCE_STATE_DEPTH_WRITE))
		return false;

	std::optional<Dx12GameListResources> writes;
	if (!apply_overrides(true, writes, &targets))
		return false;
	bool recorded = false;
	if (scope->variant && !scope->custom_failed && (!indexed || check_mod_indices({&draw, 1}, false))) {
		auto *list = scope->list->mOrig;
		list->OMSetRenderTargets(targets.colors.NumRenderTargets, handles, FALSE, depth ? &depth->handle : nullptr);
		Dx12ShimSetViewports(list, mod, &game);
		recorded = record_mod_draw(indexed, draw);
		if (recorded) {
			outputs.CommitWrites();
			if (writes)
				writes->CommitWrites();
		}
	}
	restore_list();
	return recorded;
}

static Dx12GraphicsCommandList *draw_game_list(const ShimState &mod, bool indexed)
{
	if (auto *list = Dx12ScopeGameList())
		return list;
	for (auto *rtv : mod.rtvs)
		if (rtv && Dx12ScopeGameList(ShimViewOf(rtv)->resource))
			return scope->list;
	if (mod.dsv && Dx12ScopeGameList(ShimViewOf(mod.dsv)->resource))
		return scope->list;
	if (indexed && mod.ib && Dx12ScopeGameList(ShimResourceOf(mod.ib)))
		return scope->list;
	if (mod.vbs_set)
		for (auto *vb : mod.vbs)
			if (vb && Dx12ScopeGameList(ShimResourceOf(vb)))
				return scope->list;
	for (auto stage : graphics_stages)
		if (mod.stages[stage].shader && Dx12ScopeShaderList(mod, stage))
			return scope->list;
	return nullptr;
}

static bool inherits_game_pipeline(const ShimState &mod, bool indexed)
{
	const bool inherit_index = indexed && (!mod.ib || ShimResourceOf(mod.ib)->foreign);
	const auto &ps = mod.stages[DX12_STAGE_PS];
	const bool inherit_ps = !ps.shader && !ps.shader_unbound && Dx12ScopeHasShader(DX12_STAGE_PS);
	return !mod.stages[DX12_STAGE_VS].shader || inherit_ps || inherit_index;
}

static void invalidate_draw_outputs(const ShimState &mod, bool inherit_pipeline)
{
	for (auto colors = Dx12DrawColorWrites(mod, inherit_pipeline); colors; colors &= colors - 1)
		if (auto *view = ShimViewOf(mod.rtvs[std::countr_zero(colors)]))
			view->set_incomplete(true);
	if (auto *depth = ShimViewOf(mod.dsv))
		depth->set_incomplete(true, draw_depth_stencil_access(mod, inherit_pipeline).writes);

	if (!mod.om_uav_mask)
		return;
	UINT64 used = 0;
	for (auto stage : graphics_stages) {
		const auto &bound = mod.stages[stage];
		if (bound.shader) {
			const auto *shader = inherit_pipeline ? mod_shader_form(&mod, stage) : ShimShaderOf(bound.shader);
			used |= shader->reflected && !shader->unsupported_srv_range ? shader->uav_used : UINT64_MAX;
		} else if (inherit_pipeline && !bound.shader_unbound) {
			UINT64 added[2];
			const auto *shader = patched_game_shader(&mod, stage, added);
			if (!shader)
				shader = scope->pipeline->shaders[stage];
			if (shader)
				used |= shader->reflected && !shader->unmasked ? shader->uav : UINT64_MAX;
		}
	}
	Dx12ScopeFailedUavs(mod.om_uavs, used & mod.om_uav_mask, Dx12ScopeGameList() != nullptr);
}

static bool draw_apart(const ShimState &mod, bool indexed, const ModDraw &draw, bool inherit_pipeline)
{
	if (inherit_pipeline || !mod.viewport_count)
		scope->game_list = Dx12DrawScope::GameList::Active;
	auto draw_custom = [&](Dx12GameListResources *resources) {
		if (!dx12_shim->shim_context->DrawApart(indexed, draw.count, draw.instances, draw.start, draw.base_vertex, draw.start_instance, resources))
			return false;
		stats.mod_draws++;
		if (G->dx12_dump_hashes)
			note_mod_draw(indexed, draw.count, draw.start, true);
		return true;
	};
	auto *recording = draw_game_list(mod, indexed);
	const auto *stencil = static_cast<const ShimDepthStencilState*>(mod.depth_stencil);
	if (!recording && mod.dsv && stencil && stencil->mInherit) {
		// Only the game list carries dynamic depth bounds and separate front/back references.
		const auto &game = scope->list->mState;
		if ((stencil->mInheritRef && game.stencil_ref != game.back_stencil_ref) || scope->pipeline->DepthStencil().DepthBoundsTestEnable) {
			if (game_list_bindings_fixed())
				return false;
			scope->game_list = Dx12DrawScope::GameList::Active;
			recording = scope->list;
		}
	}
	if (!recording)
		return draw_custom(nullptr);
	if (!Dx12ScopeBeginPipelineChange())
		return false;
	const auto &state = recording->mState;
	D3D12_CPU_DESCRIPTOR_HANDLE targets[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT], depth = {};
	for (UINT i = 0; i < state.render_target_count; i++) {
		auto *view = ShimViewOf(Dx12ScopeRenderTarget(i));
		if (!view)
			return false;
		targets[i] = view->handle;
	}
	if (state.has_depth_stencil) {
		auto *view = ShimViewOf(Dx12ScopeDepthStencil());
		if (!view)
			return false;
		depth = view->handle;
	}

	bool recorded;
	if (inherit_pipeline)
		recorded = draw_with_game_pipeline(mod, indexed, draw);
	else {
		Dx12GameListResources resources(recording);
		recorded = draw_custom(&resources);
		Dx12ScopeRestorePipeline(false);
	}
	auto *list = recording->mOrig;
	list->OMSetRenderTargets(state.render_target_count, targets, FALSE, state.has_depth_stencil ? &depth : nullptr);
	list->OMSetBlendFactor(state.blend_factor);
	if (state.stencil_ref == state.back_stencil_ref)
		list->OMSetStencilRef(state.stencil_ref);
	else
		list->OMSetFrontAndBackStencilRef(state.stencil_ref, state.back_stencil_ref);
	list->RSSetViewports(state.viewport_count, state.viewports);
	list->RSSetScissorRects(state.scissor_count, state.scissors);
	list->IASetPrimitiveTopology(state.topology);
	if (!inherit_pipeline && mod.vbs_set)
		list->IASetVertexBuffers(0, ARRAYSIZE(state.vertex_buffers), state.vertex_buffers);
	if (!inherit_pipeline && indexed)
		list->IASetIndexBuffer(state.index_buffer.BufferLocation ? &state.index_buffer : nullptr);
	return recorded;
}

bool Dx12CanBatchDraws()
{
	if (!scope || scope->compute || scope->confirm_skin || scope->game_list != Dx12DrawScope::GameList::Inactive ||
			G->dx12_dump_hashes || !scope->pipeline->shaders_known)
		return false;
	const auto &mod = *dx12_shim->shim_context->mState;
	if (has_draw_targets(mod))
		return false;
	for (auto stage : graphics_stages) {
		const auto *shader = scope->pipeline->shaders[stage];
		if (mod.stages[stage].shader || mod.stages[stage].shader_unbound || (shader && (!shader->reflected || shader->has_uav)))
			return false;
	}
	return true;
}

static void check_depth_write()
{
	if (!scope->list->mDepthCopy.source)
		return;
	if (!scope->variant || !scope->depth_write_override.has_value())
		scope->list->CheckDepthWrite();
	else if (*scope->depth_write_override)
		scope->list->mDepthCopy.source = nullptr;
}

static bool record_mod_draw(bool indexed, const ModDraw &draw)
{
	auto *list = scope->list->mOrig;
	const auto &mod = *dx12_shim->shim_context->mState;
	const bool game_target = !has_draw_targets(mod);
	if (indexed && !scope->index_replacement.BufferLocation && !scope->list->mState.index_buffer.BufferLocation) {
		if (draw.count && draw.instances)
			DesktopDiagnostics::Record(G->frame_no, {"draw", "missing_index_buffer", scope->list});
		return false;
	}
	if (game_target && scope->skin_predicate) {
		if (scope->list->mDeferredWrites && scope->list->mDeferredWrites->bound) {
			scope->rejected_indices = true;
			return false;
		}
		set_skin_predicate(scope->list, scope->skin_predicate, D3D12_PREDICATION_OP_EQUAL_ZERO);
	}
	stats.mod_draws++;
	if (G->dx12_dump_hashes)
		note_mod_draw(indexed, draw.count, draw.start);
	if (!indexed)
		list->DrawInstanced(draw.count, draw.instances, draw.start, draw.start_instance);
	else
		list->DrawIndexedInstanced(draw.count, draw.instances, draw.start, draw.base_vertex, draw.start_instance);
	if (game_target && scope->skin_predicate)
		list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
	trace_shader_draw();
	if (game_target)
		check_depth_write();
	if (G->analyse_frame) {
		UINT64 hashes[DX12_STAGE_COUNT]{};
		for (auto stage : graphics_stages)
			if (auto *shader = scope->pipeline->shaders[stage])
				hashes[stage] = shader->hash;
		FrameCapture::Begin("D3D12", scope->list, draw.call_info(indexed), hashes, true);
		if (game_target)
			Dx12RecordPass(scope->list, scope->pipeline, true);
	}
	if (draw.count && draw.instances && game_target)
		scope->mod_draw_submitted = true;
	if (scope->list->mRays.TracksScene()) {
		const bool game_geometry = !scope->variant || scope->pixel_patch_only;
		using Kind = Dx12RayRecording::DrawKind;
		const auto kind = !indexed ? Kind::Unsupported :
			game_geometry && !scope->topology_changed && game_target ? Kind::Mod : Kind::Auxiliary;
		scope->list->mRays.Draw(scope->list, kind,
			draw.count, draw.instances, draw.start, draw.base_vertex, draw.start_instance,
			static_cast<ShimBuffer*>(mod.ib), scope->shaders[DX12_STAGE_PS]);
	}
	return true;
}

void Dx12ScopeDrawBatch(bool indexed, std::span<const ModDraw> draws)
{
	ShaderStats::mod_batches.add();
	if (indexed && dx12_shim->shim_context->mState->ib_unbound)
		return;
	std::optional<Dx12GameListResources> writes;
	if (!apply_overrides(true, writes)) {
		if (std::ranges::any_of(draws, [](const ModDraw &draw) { return draw.count && draw.instances; }))
			DesktopDiagnostics::Record(G->frame_no, {"draw", "override_failed", scope->list});
		return;
	}
	if (indexed && !check_mod_indices(draws, true))
		return;
	bool recorded = false;
	for (const auto &draw : draws) {
		if (writes && recorded) {
			D3D12_RESOURCE_BARRIER barrier = {};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			scope->list->mOrig->ResourceBarrier(1, &barrier);
		}
		recorded |= record_mod_draw(indexed, draw);
	}
	if (writes && recorded)
		writes->CommitWrites();
}

static void begin_material_callbacks(MaterialDrawCallbacks &callbacks, DrawCallInfo &info)
{
	if (!MaterialCallbacksPending())
		return;
	const auto *shader = scope->pipeline->shaders[DX12_STAGE_PS];
	if (!shader || !shader->dxil)
		return;
	const auto materials = ActiveMaterialSlots(dx12_shim->shim_context->mState->stages[DX12_STAGE_PS]);
	if (materials.count)
		DxilBeginMaterialCallbacks(shader, materials, callbacks, info);
}

void Dx12ScopeDraw(bool indexed, UINT count, UINT instances, UINT start, INT base_vertex, UINT start_instance)
{
	const ShimState *mod = dx12_shim->shim_context->mState;

	if (!scope) {
		const ModDraw draw{count, instances, start, base_vertex, start_instance};
		VkScopeDraw(indexed, {&draw, 1});
		return;
	}

	ShaderStats::mod_batches.add();
	if (scope->skin) {
		scope->skin_draw_requested = true;
		if (indexed)
			Dx12ScopeUnsupported("to draw with an index buffer where the game skins a mesh");
		else
			skin_draw(count);
		return;
	}
	if (scope->compute) {
		Dx12ScopeUnsupported("to draw");
		return;
	}

	// D3D11 reads every index as 0 without an index buffer, which draws
	// nothing. The game's is still bound to its list here and would draw
	// the game's mesh.
	if (scope->game_list == Dx12DrawScope::GameList::Failed || (indexed && mod->ib_unbound))
		return;

	if (has_draw_targets(*mod)) {
		// Ordinary zero-count draws can still pin resources on the game list.
		if (!count || !instances)
			return;
		const bool inherit_pipeline = inherits_game_pipeline(*mod, indexed);
		if (!draw_apart(*mod, indexed, {count, instances, start, base_vertex, start_instance}, inherit_pipeline)) {
			DesktopDiagnostics::Record(G->frame_no, {"draw", "render_target_failed", scope->list});
			invalidate_draw_outputs(*mod, inherit_pipeline);
			Dx12ScopeUnsupported("to draw to the mod's own render targets with the current bindings");
		}
		return;
	}

	const ModDraw args{count, instances, start, base_vertex, start_instance};
	auto info = args.call_info(indexed);
	MaterialDrawCallbacks callbacks;
	begin_material_callbacks(callbacks, info);
	if (info.skip || (indexed && mod->ib_unbound))
		return;
	std::optional<Dx12GameListResources> writes;
	if (!apply_overrides(true, writes)) {
		if (count && instances)
			DesktopDiagnostics::Record(G->frame_no, {"draw", "override_failed", scope->list});
		return;
	}
	if (indexed && !check_mod_indices({&args, 1}, true))
		return;
	const auto replacement = scope->index_replacement.BufferLocation;
	const bool track_skin_draw = indexed && count && instances && scope->confirm_skin && replacement && mod->skin_ib.override;
	const SkinIndexDraw draw = { mod->skin_ib.override, replacement, mod->ib_format, count, instances, start, base_vertex, start_instance };
	if (track_skin_draw && !writes && defer_skin_index_draw()) {
		scope->deferred_skin_draws.push_back(draw);
		return;
	}
	// A mod whose shaders could not be given to the game's pipeline is
	// drawn with the game's: seen without its effect rather than not at all
	static const bool draw_with_game_shaders_instead = true;
	if (scope->custom_failed && !draw_with_game_shaders_instead)
		return;
	if (!record_mod_draw(indexed, args))
		return;
	if (writes)
		writes->CommitWrites();
	if (track_skin_draw && (scope->skin_vb0_for_game
	    || (scope->skin_vb0_replaced && !ShimResourceOf(mod->vbs[0])->skin_va && matches_pending_skin_index(true))))
		scope->submitted_skin_draws.push_back(draw);
	if (scope->confirm_skin && count && instances)
		note_skin_draw_bindings(indexed);
}

// What the engine finds bound when it starts on a draw of the game: nothing
// but IniParams and the like, which it keeps bound on a D3D11 context whatever
// the game does. The context is only put back to that after a draw that
// changed a binding, which few of them do.
static ID3D11ShaderResourceView *scope_ini_params;
static int scope_ini_params_reg;
static bool scope_state_ready;

static void reset_scope_state()
{
	dx12_shim->shim_context->ClearState();
	dx12_shim->hacker_context->Bind3DMigotoResources();

	// All that Bind3DMigotoResources goes by
	scope_ini_params = dx12_shim->hacker_device->mIniResourceView;
	scope_ini_params_reg = G->IniParamsReg;
	scope_state_ready = true;
}

static void open_scope(Dx12DrawScope *opened, Dx12GraphicsCommandList *list, const Dx12PipelineInfo *pipeline, bool compute)
{
	opened->list = list;
	opened->compute = compute;
	opened->checked_skin_position = false;
	opened->primed_vbs = 0;
	opened->primed_ib = false;
	opened->marking = MarkingMode::INVALID;
	opened->confirm_skin = !compute && (pipeline->vb_slots & 1) && skin_noted.contains(list->mState.vertex_buffers[0].BufferLocation);
	opened->rejected_skin_output = 0;
	opened->skin_vb0_replaced = false;
	opened->skin_vb0_for_game = false;
	opened->skin_uv_applied = false;
	opened->skin_draw_submitted = false;
	opened->deferred_skin_draws.clear();
	opened->submitted_skin_draws.clear();
	opened->skin_draw_bindings.clear();
	opened->game_list = Dx12DrawScope::GameList::Inactive;
	opened->skin = NULL;
	opened->lod_mesh = nullptr;
	opened->pending_skin = 0;
	opened->skin_predicate = nullptr;
	opened->unknown_skin = false;
	opened->skin_draw_override = nullptr;
	opened->direct_skin_draw = false;
	opened->learned_skin_hash = 0;
	opened->running_inferred_skin_override = false;
	opened->checking_native_skin_weights = false;
	opened->inferred_skin_slots = 0;
	opened->native_skin_writes = 0;
	opened->mod_skinned = false;
	opened->pipeline = pipeline;
	opened->signature = Dx12ListRootSignature(list, compute);
	opened->pixel_srvs_located = 0;
	opened->material_srvs_checked = 0;
	memcpy(opened->shaders, pipeline->shaders, sizeof(opened->shaders));
	opened->custom_stages = 0;
	opened->patched_stages = 0;
	memset(opened->patched_srvs, 0, sizeof(opened->patched_srvs));
	opened->custom_failed = false;
	opened->extension.signature = NULL;
	opened->root_signature = NULL;
	opened->fallback = "";
	opened->vbs_changed = 0;
	opened->index_replacement = {};
	opened->rejected_indices = false;
	opened->mod_draw_submitted = false;
	opened->topology_changed = false;
	opened->blend_factor_changed = false;
	opened->stencil_ref_changed = false;
	opened->blend_overridden = false;
	opened->stencil_ref_overridden = false;
	opened->variant = NULL;
	opened->game_layout = NULL;
	opened->parameters.clear();
	opened->side_impossible = false;
	opened->heaps_changed = false;

	Dx12OpenForeignScope();
	scope = opened;
}

void Dx12OpenForeignScope()
{
	ShimContext *context = dx12_shim->shim_context;

	// What the frame's own command lists have bound is theirs
	context->mState = &context->mScopeState;
	if (!scope_state_ready || scope_ini_params != dx12_shim->hacker_device->mIniResourceView
	    || scope_ini_params_reg != G->IniParamsReg)
		reset_scope_state();
	context->mChanged = false;

	scope_serial++;
}

static void refresh_guards();

void Dx12CloseForeignScope()
{
	ShimContext *context = dx12_shim->shim_context;

	if (context->mChanged)
		reset_scope_state();
	context->mState = &context->mFrameState;
	refresh_guards();
}

static void close_scope()
{
	restore_list();
	scope->bone_rows.reset();
	dx12_skin_variable_tracking = false;
	scope->inferred_skin_variables.clear();
	scope->targets.reset();
	scope = NULL;
	Dx12CloseForeignScope();
}

// -----------------------------------------------------------------------------
// The draws not worth stopping for
//
// A mod that goes by meshes rather than shaders has a command list run for
// every draw that asks for the TextureOverride section of its vertex buffer,
// which few have. Rather than wait on each other for the engine to find that
// out, the threads recording find out themselves where it is certain: the
// command lists of the shaders can do nothing but ask about buffers
// (Dx12DrawFilter, per pipeline state), and each of those buffers was asked
// about before with nothing changed since (the buffer cache and
// boring_constants).

static volatile LONG fast_draws, fast_draws_pending;
// Dispatches that skin let through the same way, see skin_is_boring
static volatile LONG fast_skins;

void Dx12FlushFastDraws(Dx12GraphicsCommandList *list)
{
	if (!list->mFastDraws)
		return;
	InterlockedAdd(&fast_draws, list->mFastDraws);
	InterlockedAdd(&fast_draws_pending, list->mFastDraws);
	list->mFastDraws = 0;
}

// Why the others were, for the report
enum SlowReason {
	SLOW_SETTINGS,
	SLOW_FILTER,
	SLOW_LISTS,
	SLOW_GUARD,
	SLOW_INI_PARAMS,
	SLOW_VB_UNKNOWN,
	SLOW_VB_WANTED,
	SLOW_VB_CHANGED,
	SLOW_IB,
	SLOW_CB,
	SLOW_SKIN,
	SLOW_TEXTURE,
	SLOW_REASONS,
	SLOW_NOT = SLOW_REASONS,
};
static volatile LONG slow_draws[SLOW_REASONS];

static const wchar_t *const slow_reason_names[SLOW_REASONS] = {
	L"settings", L"pipeline not looked at", L"lists doing more than asking", L"a condition", L"IniParams",
	L"vb not known", L"vb wanted", L"vb written since", L"ib", L"cb", L"skinned buffer", L"texture",
};

bool Dx12ShaderStageFromType(wchar_t shader_type, Dx12ShaderStage *stage)
{
	switch (shader_type) {
	case L'v': *stage = DX12_STAGE_VS; return true;
	case L'p': *stage = DX12_STAGE_PS; return true;
	case L'g': *stage = DX12_STAGE_GS; return true;
	case L'h': *stage = DX12_STAGE_HS; return true;
	case L'd': *stage = DX12_STAGE_DS; return true;
	case L'c': *stage = DX12_STAGE_CS; return true;
	}
	return false;
}

// A command list may do more than ask about buffers only if a condition of its
// own holds, which is rare for the lists that put back what a mod has set.
// Those conditions (guards, see CommandListCheckedSlots) are evaluated with
// the lock held whenever the engine has run, and kept as one bit each in a
// word for the threads recording, which cannot evaluate them: the expressions
// go away when the configuration is read again. Bit numbers are good while
// config_generation stays the same.

// A condition to be true or false, or an assignment to be of the value in place
struct Guard {
	CommandListExpression *expression;
	CommandListCheckedAssignment assignment;
};
static Guard guard_conditions[64];
static unsigned guard_count;
static volatile LONG64 guard_bits;

static bool guard_holds(unsigned guard)
{
	const CommandListCheckedAssignment *assignment = &guard_conditions[guard].assignment;
	float value;

	// As IfCommand::run decides
	if (guard_conditions[guard].expression)
		return !!guard_conditions[guard].expression->evaluate(NULL, dx12_shim->hacker_device);

	value = assignment->expression ? assignment->expression->evaluate(NULL, dx12_shim->hacker_device) : assignment->val;
	// A later === test can distinguish a write of -0 from the current +0.
	const float current = assignment->var ? assignment->var->fval : G->iniParams[assignment->param_idx].*assignment->param_component;
	return std::bit_cast<uint32_t>(current) == std::bit_cast<uint32_t>(value);
}

// With the lock held
static void refresh_guards()
{
	LONG64 bits = 0;
	unsigned i;

	for (i = 0; i < guard_count; i++)
		bits |= (LONG64)guard_holds(i) << i;
	if (bits != guard_bits)
		InterlockedExchange64(&guard_bits, bits);
}

void Dx12DrawPathEngineRan()
{
	refresh_guards();
}

// assignment is for where there is no expression
static bool register_guard(CommandListExpression *expression, const CommandListCheckedAssignment *assignment, unsigned *guard)
{
	unsigned i;

	for (i = 0; i < guard_count; i++) {
		if (guard_conditions[i].expression == expression && (expression || guard_conditions[i].assignment == *assignment)) {
			*guard = i;
			return true;
		}
	}
	if (guard_count == ARRAYSIZE(guard_conditions))
		return false;

	guard_conditions[guard_count].expression = expression;
	if (!expression)
		guard_conditions[guard_count].assignment = *assignment;
	*guard = guard_count++;
	// No filter refers to the bit yet
	if (guard_holds(*guard))
		InterlockedOr64(&guard_bits, 1ll << *guard);
	return true;
}

// Linked callbacks invalidate only their own override. Reload destroys the
// overrides together with the expressions referenced by the guards.
static bool shader_draw_checks(ShaderOverride &shader, CommandListCheckedSlots &slots)
{
	if (!shader.draw_checks || shader.draw_checks->slots.dx12_graphics != slots.dx12_graphics) {
		RenderTrace::Span analysis("Shader.DrawChecks", UINT64(&shader));
		auto checks = std::make_unique<ShaderOverride::DrawChecks>();
		checks->slots.dx12_graphics = slots.dx12_graphics;
		checks->only_checks = CommandListOnlyChecksTextureOverrides(&shader.command_list, &checks->slots)
			&& CommandListOnlyChecksTextureOverrides(&shader.post_command_list, &checks->slots);
		shader.draw_checks = std::move(checks);
	}
	if (!shader.draw_checks->only_checks)
		return false;
	const auto &extra = shader.draw_checks->slots;
	// When combined lists might exceed a limit, keep the original analysis
	// which can coalesce duplicate slots and select alternate branch guards.
	if (slots.condition_count + extra.condition_count > std::size(slots.conditions)
			|| slots.cb_count + extra.cb_count > std::size(slots.cbs)
			|| slots.texture_count + extra.texture_count > std::size(slots.textures)
			|| slots.guard_count + extra.guard_count > std::size(slots.guards)
			|| slots.assignment_count + extra.assignment_count > std::size(slots.assignments))
		return CommandListOnlyChecksTextureOverrides(&shader.command_list, &slots)
			&& CommandListOnlyChecksTextureOverrides(&shader.post_command_list, &slots);
	const unsigned shift = 2 * slots.condition_count;
	std::copy_n(extra.conditions, extra.condition_count, slots.conditions + slots.condition_count);
	slots.condition_count += extra.condition_count;
	// A VB or IB requested by both stages must be checked if either stage needs it.
	for (UINT bits = extra.vbs; bits; bits &= bits - 1) {
		const auto slot = std::countr_zero(bits);
		slots.vb_conditions[slot] = (slots.vbs & (1u << slot)) ? 0 : extra.vb_conditions[slot] << shift;
	}
	if (extra.ib)
		slots.ib_conditions = slots.ib ? 0 : extra.ib_conditions << shift;
	slots.vbs |= extra.vbs;
	slots.ib |= extra.ib;
	auto append = [shift](auto *dest, const auto *regs, unsigned count) {
		for (unsigned i = 0; i < count; ++i) {
			dest[i] = regs[i];
			dest[i].conditions <<= shift;
		}
	};
	append(slots.cbs + slots.cb_count, extra.cbs, extra.cb_count);
	append(slots.textures + slots.texture_count, extra.textures, extra.texture_count);
	std::copy_n(extra.guards, extra.guard_count, slots.guards + slots.guard_count);
	std::copy_n(extra.assignments, extra.assignment_count, slots.assignments + slots.assignment_count);
	slots.cb_count += extra.cb_count;
	slots.texture_count += extra.texture_count;
	slots.guard_count += extra.guard_count;
	slots.assignment_count += extra.assignment_count;
	return true;
}

// With the lock held
// The hashes are of the shaders the engine is told of, by stage and 0 for
// none
static void work_out_filter(Dx12DrawFilter *filter, const UINT64 *hashes, const Dx12PipelineInfo *graphics = nullptr,
		bool patched_shader = false)
{
	CommandListCheckedSlots slots = {};
	slots.dx12_graphics = graphics != nullptr;
	bool only_checks = !patched_shader;
	Dx12ShaderStage stage;
	unsigned i, guard;

	InterlockedExchange(&filter->generation, 0);

	// The shaders HackerContext::BeforeDraw looks up
	for (Dx12ShaderStage graphics_stage : graphics_stages) {
		if (!only_checks)
			break;
		if (!hashes[graphics_stage] && graphics_stage != DX12_STAGE_VS && graphics_stage != DX12_STAGE_PS)
			continue;
		auto found = lookup_shaderoverride(hashes[graphics_stage]);
		if (found == G->mShaderOverrideMap.end())
			continue;
		if (found->second.depth_filter != DepthBufferFilter::NONE
		    || !shader_draw_checks(found->second, slots)) {
			only_checks = false;
			break;
		}
	}

	filter->cb_count = 0;
	for (i = 0; only_checks && i < slots.cb_count; i++) {
		if (!Dx12ShaderStageFromType(slots.cbs[i].shader_type, &stage) || slots.cbs[i].slot > 255) {
			only_checks = false;
			break;
		}
		const UINT slot = slots.cbs[i].slot;
		if (graphics && (stage == DX12_STAGE_CS || !constant_buffer_bytes(graphics->shaders[stage], slot)))
			continue;
		slots.cbs[filter->cb_count].conditions = slots.cbs[i].conditions;
		filter->cbs[filter->cb_count++] = { (BYTE)stage, (BYTE)slot };
	}

	filter->texture_count = 0;
	for (i = 0; only_checks && i < slots.texture_count; i++) {
		if (!Dx12ShaderStageFromType(slots.textures[i].shader_type, &stage) || slots.textures[i].slot > 255) {
			only_checks = false;
			break;
		}
		const UINT slot = slots.textures[i].slot;
		if (graphics && (stage == DX12_STAGE_CS || !srv_may_be_declared(graphics->shaders[stage], slot)))
			continue;
		slots.textures[filter->texture_count].conditions = slots.textures[i].conditions;
		filter->textures[filter->texture_count++] = { (BYTE)stage, (BYTE)slot };
	}

	filter->guards_zero = filter->guards_nonzero = 0;
	for (i = 0; only_checks && i < slots.guard_count; i++) {
		if (!register_guard(slots.guards[i].expression, NULL, &guard)) {
			only_checks = false;
			break;
		}
		*(slots.guards[i].nonzero ? &filter->guards_nonzero : &filter->guards_zero) |= 1ull << guard;
	}
	for (i = 0; only_checks && i < slots.assignment_count; i++) {
		if (!register_guard(NULL, &slots.assignments[i], &guard)) {
			only_checks = false;
			break;
		}
		filter->guards_nonzero |= 1ull << guard;
	}

	// Vulkan's filter can rely on a buffer check opening a scope for
	// textures and vertex buffers. Keep that dependency for mixed lists.
	filter->condition_count = 0;
	if (only_checks && (graphics || (!slots.vbs && !filter->texture_count))) {
		for (unsigned bit = 0; bit < 2 * slots.condition_count; ++bit) {
			Dx12DrawFilter::ConditionalSlots group = {};
			const UINT mask = 1u << bit;
			for (UINT bits = slots.vbs; bits; bits &= bits - 1) {
				const auto slot = std::countr_zero(bits);
				if (slots.vb_conditions[slot] & mask)
					group.vbs |= 1u << slot;
			}
			group.ib = (slots.ib_conditions & mask) != 0;
			for (i = 0; i < filter->cb_count; ++i)
				if (slots.cbs[i].conditions & mask)
					group.cbs |= 1u << i;
			for (i = 0; i < filter->texture_count; ++i)
				if (slots.textures[i].conditions & mask)
					group.textures |= 1u << i;
			if (!group.vbs && !group.ib && !group.cbs && !group.textures)
				continue;
			// Unrepresented conditions leave their slots in the full set.
			if (filter->condition_count == std::size(filter->conditions)
			    || !register_guard(slots.conditions[bit / 2], nullptr, &guard))
				break;
			group.guard = guard;
			group.nonzero = !(bit & 1);
			filter->conditions[filter->condition_count++] = group;
		}
	}
	filter->only_checks = only_checks;
	filter->vbs = slots.vbs;
	filter->ib = slots.ib;
	filter->override_generation = G->shader_override_generation;
	InterlockedExchange(&filter->generation, (LONG)config_generation);
}

static void work_out_filter(const Dx12PipelineInfo *pipeline)
{
	const auto &shaders = pipeline->shaders;
	UINT64 hashes[DX12_STAGE_COUNT] = {}, textures[2];
	const UINT64 *added;
	bool patched_shader = false;

	pipeline->filter.dxil_patched_stages = 0;
	for (Dx12ShaderStage stage : graphics_stages) {
		hashes[stage] = shaders[stage] ? shaders[stage]->hash : 0;
		if (!shader_regex_dxil_groups || !shaders[stage])
			continue;
		const auto *patched = DxilGameShader(shaders[stage], DxilPatchUse::Draw, &added);
		if (!patched)
			continue;
		pipeline->filter.dxil_patched_stages |= 1u << stage;
		patched_shader |= patched->optional_patch_textures || !patch_added_textures(added, textures);
	}
	work_out_filter(&pipeline->filter, hashes, pipeline, patched_shader);
}

void Dx12WorkOutFilter(Dx12DrawFilter *filter, const UINT64 *shader_hashes)
{
	if (filter->generation != (LONG)config_generation || filter->override_generation != G->shader_override_generation)
		work_out_filter(filter, shader_hashes);
}

// IniParams is bound for every draw the engine looks at, which matters if a
// shader of the game can be given something for its register
static bool ini_params_reach_shaders(const Dx12RootSignatureInfo *signature)
{
	int reg = G->IniParamsReg;
	LONG state = signature->ini_params;
	Dx12RegisterLocation location;
	bool located = false;

	if (reg < 0)
		return false;
	if ((state >> 1) == reg + 1)
		return state & 1;

	for (Dx12ShaderStage stage : graphics_stages)
		located |= Dx12LocateRegister(signature, stage, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, reg, &location);
	InterlockedExchange(&signature->ini_params, (reg + 1) << 1 | (LONG)located);
	return located;
}

// What a draw found boring went by, as far as its buffers go: the counters
// that the stamps of their cache entries were the sums of, each with how many
// times it was in them, and the sum of those stamps. While the counters come
// to that sum the entries would say the same of the same buffers, see
// DrawMemo.
const UINT DRAW_MEMO_BUFFERS = 4;
const UINT DRAW_MEMO_COUNTERS = 14 + DRAW_MEMO_BUFFERS + 1;

struct DrawBufferRange {
	ID3D12Resource *resource;
	UINT64 offset, bytes;
};

struct DrawBufferRanges {
	DrawBufferRange ranges[2 * DRAW_MEMO_BUFFERS + 1];
	UINT count;
	bool complete;
};

struct DrawStamps {
	const volatile LONG64 *counters[DRAW_MEMO_COUNTERS];
	BYTE times[DRAW_MEMO_COUNTERS];
	UINT count;
	UINT64 total;
	// Not if a buffer was not answered for by its cache entry, or the
	// counters are more than there is room for
	bool whole;
	DrawBufferRanges buffers;
};

static void add_draw_buffer_range(DrawBufferRanges *buffers, ID3D12Resource *resource, UINT64 offset, UINT64 bytes)
{
	if (!buffers->complete)
		return;
	for (UINT i = 0; i < buffers->count; i++) {
		const DrawBufferRange &range = buffers->ranges[i];
		if (range.resource == resource && range.offset == offset && range.bytes == bytes)
			return;
	}
	if (buffers->count == ARRAYSIZE(buffers->ranges)) {
		buffers->complete = false;
		return;
	}
	buffers->ranges[buffers->count++] = { resource, offset, bytes };
}

static void add_draw_stamp_counters(DrawStamps *stamps, const volatile LONG64 *const *counters, UINT count)
{
	UINT i, j;

	for (i = 0; i < count; i++) {
		for (j = 0; j < stamps->count && stamps->counters[j] != counters[i]; j++)
			;
		if (j == stamps->count) {
			if (j == DRAW_MEMO_COUNTERS) {
				stamps->whole = false;
				return;
			}
			stamps->counters[j] = counters[i];
			stamps->times[j] = 0;
			stamps->count++;
		}
		if (stamps->times[j] == 255) {
			stamps->whole = false;
			return;
		}
		stamps->times[j]++;
	}
}

// The counters buffer_cache_stamp adds up for an entry, and what they came to
// when the entry was found to go by them
static void add_draw_stamps(DrawStamps *stamps, const BufferCacheEntry *cached, UINT64 stamp)
{
	const UINT hash_counters = 17;
	const volatile LONG64 *counters[DX12_VA_STAMP_COUNTERS + hash_counters];
	UINT count;

	if (!stamps->whole)
		return;

	Dx12FindBufferStampCounters(cached->va, counters);
	count = Dx12BufferHashStampCounters(cached->resource, cached->offset, cached->span,
		counters + DX12_VA_STAMP_COUNTERS, hash_counters);
	if (!count) {
		stamps->whole = false;
		return;
	}
	add_draw_stamp_counters(stamps, counters, DX12_VA_STAMP_COUNTERS + count);
	add_draw_buffer_range(&stamps->buffers, cached->resource, cached->offset, cached->span);

	if (cached->ib_asked) {
		Dx12FindBufferStampCounters(cached->ib_va, counters);
		count = 0;
		if (cached->ib_found) {
			count = Dx12BufferHashStampCounters(cached->ib, cached->ib_offset, cached->ib_span,
				counters + DX12_VA_STAMP_COUNTERS, hash_counters);
			if (!count) {
				stamps->whole = false;
				return;
			}
			add_draw_buffer_range(&stamps->buffers, cached->ib, cached->ib_offset, cached->ib_span);
		} else {
			stamps->buffers.complete = false;
		}
		add_draw_stamp_counters(stamps, counters, DX12_VA_STAMP_COUNTERS + count);
	}
	stamps->total += stamp;
}

static SlowReason buffer_is_boring(const Dx12ListBufferWrites *writes, UINT64 va, UINT64 bytes, UINT kind, UINT stride,
		const D3D12_INDEX_BUFFER_VIEW *indices, DrawStamps *stamps = NULL, bool reach_only = false)
{
	BufferCacheEntry asked = {}, cached;
	UINT64 stamp, tag;
	BufferCacheSlot *slot = buffer_cache_slot(&asked, va, bytes, kind, stride, indices, &tag);
	const volatile UINT64 *tags = &buffer_cache_tags[slot - buffer_cache];
	LONG seq;
	UINT way;

	for (way = 0; way < BUFFER_CACHE_WAYS; way++, slot++) {
		if (tags[way] != tag)
			continue;
		seq = slot->seq;
		if (seq & 1)
			continue;
		memcpy(&cached, &slot->data, offsetof(BufferCacheEntry, entry));
		if (slot->seq != seq || !same_buffer_asked(&cached, &asked))
			continue;

		// None of the pointers are followed, so the generation they
		// are good for does not matter. What they pointed to going
		// away does not change what the buffer is.
		if (!cached.generation || cached.config != config_generation)
			break;
		if (cached.unsettled_window) {
			if (cached.unsettled_window != reach_window())
				break;
			// A draw memo only tracks resource writes, not reach completion.
			if (stamps)
				stamps->whole = false;
		}
		if (list_wrote(writes, &cached)) {
			if (stamps)
				stamps->whole = false;
			return uncached_buffer_is_boring(writes, va, bytes, kind, reach_only) ? SLOW_NOT : SLOW_VB_CHANGED;
		}
		if (!reach_only && !cached.boring)
			return SLOW_VB_WANTED;
		stamp = buffer_cache_stamp(&cached);
		if (stamp == cached.stamp) {
			if (stamps)
				add_draw_stamps(stamps, &cached, stamp);
			return SLOW_NOT;
		}
		// A stamp that moved says something was written near the
		// buffer, which is rarely the buffer. That takes the rest of
		// what the slot has.
		cached = slot->data;
		if (slot->seq != seq)
			return SLOW_VB_CHANGED;
		if (!buffer_as_remembered(&cached))
			return SLOW_VB_CHANGED;
		// The lookups came to the same after the stamp was taken, so it
		// goes for them: left as it was, every draw to come would make
		// them again
		if (InterlockedCompareExchange(&slot->seq, seq + 1, seq) == seq) {
			slot->data.stamp = stamp;
			InterlockedExchange(&slot->seq, seq + 2);
		}
		if (stamps)
			add_draw_stamps(stamps, &cached, stamp);
		return SLOW_NOT;
	}
	if (stamps)
		stamps->whole = false;
	return uncached_buffer_is_boring(writes, va, bytes, kind, reach_only) ? SLOW_NOT : SLOW_VB_UNKNOWN;
}

// The buffers of a draw all at once: most draws of a frame are of meshes drawn
// the frame before, with the same vertex and index buffers, and asking the
// cache for each of those is most of what a draw not stopped for costs. So
// what the entries of all of them went by is kept together, by what was asked.
struct DrawMemoKey {
	D3D12_INDEX_BUFFER_VIEW ib;
	UINT vb_slots;
	UINT ib_asked;
	D3D12_VERTEX_BUFFER_VIEW vbs[DRAW_MEMO_BUFFERS];
};
struct alignas(64) DrawMemo {
	// Odd while being written
	volatile LONG seq;
	UINT config;
	UINT64 tag;
	UINT64 total;
	UINT count;
	// From draw_memos to the counters
	INT32 counters[DRAW_MEMO_COUNTERS];
	BYTE times[DRAW_MEMO_COUNTERS];
	DrawMemoKey key;
};
const UINT DRAW_MEMO_WAYS = 2;
static DrawMemo draw_memos[8192];
// Published under the corresponding memo's sequence. Only lists with writes need it.
static DrawBufferRanges draw_memo_ranges[ARRAYSIZE(draw_memos)];

static DrawMemo* draw_memo_bucket(const DrawMemoKey &key, UINT vb_count, UINT64 *tag)
{
	constexpr UINT64 mix = 0xff51afd7ed558ccdull;
	// An empty trailing view only multiplies the four-slot hash.
	static constexpr UINT64 empty_view_factors[] = { 1, mix, mix * mix, mix * mix * mix, mix * mix * mix * mix };
	static_assert(ARRAYSIZE(empty_view_factors) == DRAW_MEMO_BUFFERS + 1);
	UINT64 mixed = index_view_hash(key.ib.BufferLocation, key.ib.SizeInBytes, key.ib.Format)
		^ key.vb_slots ^ ((UINT64)key.ib_asked << 40);

	for (UINT i = 0; i < vb_count; i++) {
		const D3D12_VERTEX_BUFFER_VIEW &vb = key.vbs[i];
		mixed = (mixed ^ vb.BufferLocation ^ ((UINT64)vb.SizeInBytes << 32) ^ vb.StrideInBytes) * mix;
	}
	mixed *= empty_view_factors[DRAW_MEMO_BUFFERS - vb_count];
	mixed ^= mixed >> 32;
	*tag = mixed | 1;
	return &draw_memos[(mixed >> 20) & (ARRAYSIZE(draw_memos) - DRAW_MEMO_WAYS)];
}

// Without the lock: whether the buffers asked were found boring before with
// nothing they went by changed since
static bool draw_memo_holds(DrawMemo *slot, UINT64 tag, const DrawMemoKey *key, UINT vb_count,
		const Dx12ListBufferWrites *writes)
{
	DrawMemo memo;
	UINT64 total;
	UINT way, i;
	LONG seq;

	for (way = 0; way < DRAW_MEMO_WAYS; way++, slot++) {
		if (slot->tag != tag)
			continue;
		seq = slot->seq;
		if (seq & 1)
			continue;
		// Only the views of the key that were filled in; one of another
		// number of views differs in vb_slots
		if (memcmp(&slot->key, key, offsetof(DrawMemoKey, vbs) + vb_count * sizeof(D3D12_VERTEX_BUFFER_VIEW)))
			continue;
		memcpy(&memo.config, &slot->config, offsetof(DrawMemo, key) - offsetof(DrawMemo, config));
		if (slot->seq != seq || memo.tag != tag)
			continue;
		if (memo.config != config_generation || memo.count > DRAW_MEMO_COUNTERS)
			return false;

		total = 0;
		for (i = 0; i < memo.count; i++)
			total += (UINT64)*(const volatile LONG64*)((const BYTE*)draw_memos + memo.counters[i]) * memo.times[i];
		if (total != memo.total)
			return false;
		if (writes->recorded.empty())
			return true;

		DrawBufferRanges buffers = draw_memo_ranges[slot - draw_memos];
		if (slot->seq != seq || !buffers.complete || buffers.count > ARRAYSIZE(buffers.ranges))
			return false;
		for (i = 0; i < buffers.count; i++) {
			const DrawBufferRange &range = buffers.ranges[i];
			if (Dx12ListWroteBuffer(writes, range.resource, range.offset, range.bytes))
				return false;
		}
		return true;
	}
	return false;
}

static void remember_draw(DrawMemo *bucket, UINT64 tag, const DrawMemoKey *key, UINT vb_count, const DrawStamps *stamps)
{
	DrawMemo *slot = NULL;
	UINT way, i;
	LONG seq;

	for (way = 0; way < DRAW_MEMO_WAYS && !slot; way++) {
		if (bucket[way].tag == tag || !bucket[way].tag || bucket[way].config != config_generation)
			slot = &bucket[way];
	}
	if (!slot)
		slot = &bucket[(tag >> 1) % DRAW_MEMO_WAYS];

	seq = slot->seq;
	if ((seq & 1) || InterlockedCompareExchange(&slot->seq, seq + 1, seq) != seq)
		return;
	slot->tag = tag;
	slot->config = config_generation;
	slot->total = stamps->total;
	slot->count = stamps->count;
	for (i = 0; i < stamps->count; i++) {
		slot->counters[i] = (INT32)((const BYTE*)stamps->counters[i] - (const BYTE*)draw_memos);
		slot->times[i] = stamps->times[i];
	}
	// A key of fewer views leaves the rest of the field zeroed: those are
	// never compared, but keep the memos deterministic
	slot->key.ib = key->ib;
	slot->key.vb_slots = key->vb_slots;
	slot->key.ib_asked = key->ib_asked;
	memcpy(slot->key.vbs, key->vbs, vb_count * sizeof(key->vbs[0]));
	if (vb_count < DRAW_MEMO_BUFFERS)
		memset(slot->key.vbs + vb_count, 0, (DRAW_MEMO_BUFFERS - vb_count) * sizeof(slot->key.vbs[0]));
	DrawBufferRanges &buffers = draw_memo_ranges[slot - draw_memos];
	buffers.count = stamps->buffers.count;
	buffers.complete = stamps->buffers.complete;
	memcpy(buffers.ranges, stamps->buffers.ranges, buffers.count * sizeof(*buffers.ranges));
	InterlockedExchange(&slot->seq, seq + 2);
}

// A frame being analysed has the dumps of the command lists do something,
// which the filter takes them not to
static bool settings_slow()
{
	return G->hunting == HUNTING_MODE_ENABLED || !G->fix_enabled || G->track_region_hashes || G->track_implicit_index_buffers
	    || G->analyse_frame;
}

// Without the lock: whether the command lists of the pipeline would do nothing
// but ask about buffers, as of now. Only narrow the local copy: skinning
// inference needs to distinguish an unchecked slot from a disabled check.
static SlowReason filter_is_boring(const Dx12DrawFilter *filter, Dx12DrawFilter *worked_out, UINT *inactive_vbs = nullptr)
{
	LONG generation;
	UINT64 guards;

	generation = filter->generation;
	if (!generation || generation != (LONG)config_generation)
		return SLOW_FILTER;
	memcpy(worked_out, filter, offsetof(Dx12DrawFilter, conditions));
	if (worked_out->condition_count)
		std::copy_n(filter->conditions, worked_out->condition_count, worked_out->conditions);
	if (filter->generation != generation || worked_out->override_generation != G->shader_override_generation)
		return SLOW_FILTER;
	if (!worked_out->only_checks)
		return SLOW_LISTS;

	guards = (UINT64)guard_bits;
	if ((guards & worked_out->guards_zero) || (guards & worked_out->guards_nonzero) != worked_out->guards_nonzero)
		return SLOW_GUARD;
	// The bits were those the filter means only if the configuration was
	// not read again before they were read, which clears them after
	// moving the generation on
	if ((LONG)config_generation != generation)
		return SLOW_FILTER;
	if (worked_out->condition_count) {
		UINT disabled_vbs = 0, inactive_cbs = 0, inactive_textures = 0;
		for (unsigned i = 0; i < worked_out->condition_count; ++i) {
			const auto &group = worked_out->conditions[i];
			if (((guards >> group.guard) & 1) == group.nonzero)
				continue;
			disabled_vbs |= group.vbs;
			if (group.ib)
				worked_out->ib = false;
			inactive_cbs |= group.cbs;
			inactive_textures |= group.textures;
		}
		worked_out->vbs &= ~disabled_vbs;
		if (inactive_vbs)
			*inactive_vbs = disabled_vbs;
		auto compact = [](auto &regs, BYTE &count, UINT inactive) {
			if (!inactive)
				return;
			BYTE kept = 0;
			for (BYTE i = 0; i < count; ++i)
				if (!(inactive & (1u << i)))
					regs[kept++] = regs[i];
			count = kept;
		};
		compact(worked_out->cbs, worked_out->cb_count, inactive_cbs);
		compact(worked_out->textures, worked_out->texture_count, inactive_textures);
	}
	return SLOW_NOT;
}

bool Dx12FilterOnlyChecks(const Dx12DrawFilter *filter, Dx12DrawFilter *worked_out)
{
	return filter_is_boring(filter, worked_out) == SLOW_NOT;
}

// SLOW_NOT only if the engine would look at the draw and leave it at that.
static SlowReason draw_is_boring(Dx12GraphicsCommandList *list, const Dx12PipelineInfo *pipeline, bool retry = false)
{
	SlowReason reason;
	const Dx12CmdState *game = &list->mState;
	const Dx12RootSignatureInfo *signature;
	Dx12DrawFilter worked_out;
	unsigned long slot;
	LONG64 word;
	UINT vbs, i;

	if (settings_slow())
		return SLOW_SETTINGS;
	if (LodProgram::packed_components.load(std::memory_order_relaxed) && (pipeline->vb_slots & 7) == 7 &&
	    !(pipeline->instance_slots & 7) && game->topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST &&
	    LodProgram::component_layout(game->vertex_buffers[0].StrideInBytes, game->vertex_buffers[1].StrideInBytes,
	        game->vertex_buffers[2].StrideInBytes))
		return SLOW_VB_UNKNOWN;
	if (pipeline->shaders[DX12_STAGE_VS] &&
	    LodProgram::observing(pipeline->shaders[DX12_STAGE_VS]->hash, pipeline->vb_slots))
		return SLOW_VB_UNKNOWN;

	// What a dispatch skinned that a mod may be for, see
	// confirm_skin_candidate
	if (skin_noted_live && (pipeline->vb_slots & 1) && game->vertex_buffers[0].BufferLocation
	    && va_filter_has(skin_noted_filter, game->vertex_buffers[0].BufferLocation))
		return SLOW_SKIN;

	// A vertex buffer to be swapped for what a mod had skinned
	for (vbs = skin_outputs_live ? pipeline->vb_slots : 0; _BitScanForward(&slot, vbs); vbs &= vbs - 1) {
		if (slot < ARRAYSIZE(game->vertex_buffers) && game->vertex_buffers[slot].BufferLocation
		    && skin_filter_has(game->vertex_buffers[slot].BufferLocation))
			return SLOW_SKIN;
	}

	UINT inactive_vbs = 0;
	reason = filter_is_boring(&pipeline->filter, &worked_out, &inactive_vbs);
	if (reason != SLOW_NOT)
		return reason;

	signature = Dx12ListRootSignature(list, false);
	if (signature && ini_params_reach_shaders(signature))
		return SLOW_INI_PARAMS;

	const UINT checked_vbs = worked_out.vbs & pipeline->vb_slots;
	const bool check_ib = worked_out.ib && game->index_buffer.BufferLocation;
	if (checked_vbs || check_ib) {
		Profiling::Spike::SampledScope spike_buffers(Profiling::Spike::DX12_FILTER_BUFFERS);
		DrawMemoKey memo_key;
		DrawStamps stamps;
		UINT memo_buffers = 0;
		stamps.count = 0;
		stamps.total = 0;
		stamps.whole = true;
		stamps.buffers.count = 0;
		stamps.buffers.complete = true;

		// What is not there is not looked up, see the Dx12Scope functions
		memo_key.ib = game->index_buffer;
		memo_key.ib_asked = check_ib;
		memo_key.vb_slots = 0;
		for (vbs = checked_vbs; _BitScanForward(&slot, vbs); vbs &= vbs - 1) {
			if (slot >= ARRAYSIZE(game->vertex_buffers) || !game->vertex_buffers[slot].BufferLocation)
				continue;
			if (memo_buffers == DRAW_MEMO_BUFFERS) {
				stamps.whole = false;
				break;
			}
			memo_key.vbs[memo_buffers] = game->vertex_buffers[slot];
			memo_key.vb_slots |= 1u << slot;
			memo_buffers++;
		}
		UINT64 tag = 0;
		DrawMemo *bucket = stamps.whole ? draw_memo_bucket(memo_key, memo_buffers, &tag) : NULL;
		const bool answered = bucket && draw_memo_holds(bucket, tag, &memo_key, memo_buffers, &list->mBufferWrites);
		if (!retry) {
			if (!list->mBufferWrites.recorded.empty())
				Profiling::Spike::reason(14, L"draws on a list that copied to buffers before them");
			if (answered)
				Profiling::Spike::reason(12, L"draws whose buffers the draw memo answered for");
			else
				Profiling::Spike::reason(13, L"draws whose buffers the draw memo did not answer for");
		}
		if (!answered) {
			for (vbs = checked_vbs; _BitScanForward(&slot, vbs); vbs &= vbs - 1) {
				if (slot >= ARRAYSIZE(game->vertex_buffers) || !game->vertex_buffers[slot].BufferLocation)
					continue;
				reason = buffer_is_boring(&list->mBufferWrites, game->vertex_buffers[slot].BufferLocation,
						game->vertex_buffers[slot].SizeInBytes, PUBLISHED_VERTEX_BUFFER, game->vertex_buffers[slot].StrideInBytes,
						&game->index_buffer, &stamps);
				if (reason != SLOW_NOT)
					return reason;
			}
			if (check_ib
			    && buffer_is_boring(&list->mBufferWrites, game->index_buffer.BufferLocation, game->index_buffer.SizeInBytes,
					PUBLISHED_INDEX_BUFFER, 0, NULL, &stamps) != SLOW_NOT)
				return SLOW_IB;
			if (stamps.whole)
				remember_draw(bucket, tag, &memo_key, memo_buffers, &stamps);
		}
	}

	// A disabled slot needs its index reach on activation. Its matches cannot
	// be treated as misses in a draw memo shared with active checks.
	if (inactive_vbs && game->index_buffer.BufferLocation && game->index_buffer.SizeInBytes) {
		for (vbs = inactive_vbs & pipeline->vb_slots; _BitScanForward(&slot, vbs); vbs &= vbs - 1) {
			const auto &view = game->vertex_buffers[slot];
			if (!view.BufferLocation || !view.StrideInBytes)
				continue;
			reason = buffer_is_boring(&list->mBufferWrites, view.BufferLocation, view.SizeInBytes,
				PUBLISHED_VERTEX_BUFFER, view.StrideInBytes, &game->index_buffer, nullptr, true);
			if (reason != SLOW_NOT)
				return reason;
		}
	}
	if (!worked_out.cb_count && !worked_out.texture_count)
		return SLOW_NOT;
	Profiling::Spike::SampledScope spike_views(Profiling::Spike::DX12_FILTER_VIEWS);
	for (i = 0; i < worked_out.cb_count; i++) {
		Dx12ShaderStage stage = (Dx12ShaderStage)worked_out.cbs[i].stage;
		UINT cb = worked_out.cbs[i].slot;

		auto cached = boring_constants_slot(stage, cb, pipeline->shaders[stage]->cb_bytes[cb], &word);
		if (*cached != word && (!signature || (signature->cbv_registers[stage] & (1u << cb))))
			return SLOW_CB;
	}

	// What the engine is not shown is left out as it is there, see
	// Dx12ScopeShaderResource
	for (i = 0; signature && i < worked_out.texture_count; i++) {
		Dx12ShaderStage stage = (Dx12ShaderStage)worked_out.textures[i].stage;
		UINT reg = worked_out.textures[i].slot;
		Dx12DescriptorSlot view;

		if (!Dx12ResolveRegister(game, signature, stage, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, reg, &view) || !view.resource)
			continue;
		if (!texture_is_boring(view.resource))
			return SLOW_TEXTURE;
	}
	return SLOW_NOT;
}

// Without the lock. SLOW_NOT only if the engine would look at the dispatch
// that skins and leave it at that, and nothing of ours stands in for what it
// skins to. The scope of such a dispatch answers for vertex buffer slots 0 and
// SKIN_BLEND_SLOT, no index buffer and the constant buffers of the compute
// shader, see the Dx12Scope functions.
static SlowReason skin_is_boring(Dx12GraphicsCommandList *list, const Dx12PipelineInfo *pipeline, const SkinDispatch *skin)
{
	Dx12DrawFilter worked_out;
	SlowReason reason;
	UINT i;

	if (settings_slow())
		return SLOW_SETTINGS;
	if (LodProgram::observes_skin(skin->stride, skin->weight_stride))
		return SLOW_SKIN;
	// What a mod had skinned to the buffer is to be let go of, see
	// Dx12Dispatch
	if (skin_outputs_live && skin_filter_has(skin->output_va))
		return SLOW_SKIN;
	// What draws said are a mod's vertices, see confirm_skin_candidate
	if (skin_learned_live && va_filter_has(skin_learned_filter, skin->source_va))
		return SLOW_SKIN;
	// What may be another mesh skinned to where one was noted, see
	// forget_noted_other
	if (skin_noted_live && va_filter_has(skin_noted_filter, skin->output_va))
		return SLOW_SKIN;

	reason = filter_is_boring(&pipeline->filter, &worked_out);
	if (reason != SLOW_NOT)
		return reason;

	if (worked_out.vbs & 1) {
		reason = buffer_is_boring(&list->mBufferWrites, skin->source_va, (UINT64)skin->count * skin->stride, PUBLISHED_SKIN_BUFFER,
				skin->stride, NULL);
		if (reason != SLOW_NOT)
			return reason;
	}
	if (worked_out.vbs & 1u << SKIN_BLEND_SLOT) {
		reason = buffer_is_boring(&list->mBufferWrites, skin->weights_va, (UINT64)skin->count * skin->weight_stride,
				PUBLISHED_SKIN_BUFFER, skin->weight_stride, NULL);
		if (reason != SLOW_NOT)
			return reason;
	}
	for (i = 0; i < worked_out.cb_count; i++) {
		if (worked_out.cbs[i].stage == DX12_STAGE_CS)
			return SLOW_CB;
	}
	for (i = 0; i < worked_out.texture_count; i++) {
		const auto &texture = worked_out.textures[i];
		if (texture.stage == DX12_STAGE_CS || (texture.stage == DX12_STAGE_VS && !texture.slot))
			return SLOW_TEXTURE;
	}
	return SLOW_NOT;
}

// Warm the filter for checks the command lists may not have reached.
static void prime_filter(const Dx12PipelineInfo *pipeline)
{
	const Dx12DrawFilter *filter = &pipeline->filter;
	Dx12DrawFilter active;
	unsigned long slot;
	DXGI_FORMAT format;
	UINT vbs, i, stride;

	if (!filter->only_checks)
		return;

	// Skinning inference also needs the slots of disabled checks.
	UINT inactive_vbs = 0;
	if (!scope->compute && filter->condition_count && filter_is_boring(filter, &active, &inactive_vbs) == SLOW_NOT)
		filter = &active;

	// Only skip warming a cache hit. A first lookup can publish the buffer
	// without installing a cache entry until the next lookup.
	vbs = filter->vbs;
	if (inactive_vbs && scope->list->mState.index_buffer.BufferLocation)
		vbs |= inactive_vbs & pipeline->vb_slots;
	for (vbs &= ~scope->primed_vbs; _BitScanForward(&slot, vbs); vbs &= vbs - 1)
		Dx12ScopeVertexBuffer(slot, &stride);
	if (filter->ib && !scope->primed_ib)
		Dx12ScopeIndexBuffer(&format);
	for (i = 0; i < filter->cb_count; i++) {
		Dx12ShaderStage stage = (Dx12ShaderStage)filter->cbs[i].stage;
		UINT cb = filter->cbs[i].slot;

		if (stage == DX12_STAGE_CS)
			continue;
		if (UINT bytes = constant_buffer_bytes(pipeline->shaders[stage], cb)) {
			LONG64 word;
			auto cached = boring_constants_slot(stage, cb, bytes, &word);
			if (*cached != word)
				publish_constants(stage, cb, bytes);
		}
	}
	for (i = 0; i < filter->texture_count; i++) {
		Dx12DescriptorSlot view;
		publish_scope_srv((Dx12ShaderStage)filter->textures[i].stage, filter->textures[i].slot, &view);
	}
}

// -----------------------------------------------------------------------------
// The calls of the game

// Keep the same lifetime as the visited sets, including after a PSO is released.
static std::vector<std::shared_ptr<const Dx12ShaderInfo>> visited_shaders;

static void visit_shader(std::set<UINT64> &visited, UINT64 hash)
{
	if (!hash || !visited.insert(hash).second)
		return;
	auto shader = Dx12FindShader(hash);
	if (shader && shader->bytecode) {
		visited_shaders.push_back(shader);
		ShaderStats::pinned_source_bytes += shader->size;
	}
}

void Dx12ClearVisitedShaders()
{
	visited_shaders.clear();
	ShaderStats::pinned_source_bytes = 0;
}

void HackerContext::Dx12BeforeDraw(DrawContext &data, const UINT64 *shader_hashes, bool hunting_only)
{
	// The draws that were not stopped for count as well
	draw_number += InterlockedExchange(&fast_draws_pending, 0);

	mCurrentVertexShader = shader_hashes[DX12_STAGE_VS];
	mCurrentPixelShader = shader_hashes[DX12_STAGE_PS];
	mCurrentGeometryShader = shader_hashes[DX12_STAGE_GS];
	mCurrentHullShader = shader_hashes[DX12_STAGE_HS];
	mCurrentDomainShader = shader_hashes[DX12_STAGE_DS];

	// What the Set*Shader and IASet* methods do for hunting under D3D11
	if (G->hunting == HUNTING_MODE_ENABLED) {
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		UINT slot, stride = 0;

		mCurrentIndexBuffer = 0;
		if (data.call_info.IndexCount) {
			auto *buffer = Dx12ScopeIndexBuffer(&format);
			mCurrentIndexBuffer = ScopeMeshHash(buffer, data.call_info, format, 0);
		}
		for (slot = 0; slot < ARRAYSIZE(mCurrentVertexBuffers); slot++) {
			auto *buffer = Dx12ScopeVertexBuffer(slot, &stride);
			mCurrentVertexBuffers[slot] = ScopeMeshHash(buffer, data.call_info, DXGI_FORMAT_UNKNOWN, stride);
		}
		mCurrentRenderTargets.clear();
		for (slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++slot) {
			if (auto *target = Dx12ScopeRenderTarget(slot))
				RecordRenderTargetInfo(target, slot);
		}

		EnterCriticalSectionPretty(&G->mCriticalSection);
		RegisterVisitedIndexBufferNoLock(mCurrentIndexBuffer);
		for (slot = 0; slot < ARRAYSIZE(mCurrentVertexBuffers); slot++)
			RegisterVisitedVertexBufferNoLock(mCurrentVertexBuffers[slot], slot);
		visit_shader(G->mVisitedVertexShaders, mCurrentVertexShader);
		visit_shader(G->mVisitedPixelShaders, mCurrentPixelShader);
		visit_shader(G->mVisitedGeometryShaders, mCurrentGeometryShader);
		visit_shader(G->mVisitedHullShaders, mCurrentHullShader);
		visit_shader(G->mVisitedDomainShaders, mCurrentDomainShader);
		LeaveCriticalSection(&G->mCriticalSection);
	}

	BeforeDraw(data, hunting_only);
}

void HackerContext::Dx12AfterDraw(DrawContext &data)
{
	AfterDraw(data);
	material_restores.clear();
	material_matches.clear();
}

UINT64 HackerContext::Dx12CurrentShader(wchar_t shader_type)
{
	bool compute = scope && scope->compute;

	if (!Dx12InDrawScope())
		return 0;

	switch (shader_type) {
	case L'v': return compute && !scope->skin ? 0 : mCurrentVertexShader;
	case L'h': return compute ? 0 : mCurrentHullShader;
	case L'd': return compute ? 0 : mCurrentDomainShader;
	case L'g': return compute ? 0 : mCurrentGeometryShader;
	case L'p': return compute ? 0 : mCurrentPixelShader;
	case L'c': return compute ? mCurrentComputeShader : 0;
	}
	return 0;
}

bool HackerContext::IsDx12ShimContext() const
{
	return dx12_shim && dx12_shim->hacker_context == this;
}

const ShaderBindings* HackerContext::Dx12CurrentShaderBindings(wchar_t shader_type)
{
	Dx12ShaderStage stage;
	if (!Dx12ShaderStageFromType(shader_type, &stage))
		return nullptr;
	if (!scope)
		return VkScopeShaderBindings(stage);
	if (scope->skin && stage == DX12_STAGE_VS)
		stage = DX12_STAGE_CS;
	const auto *shader = Dx12AnalyzeShader(scope->pipeline->shaders[stage]);
	return shader ? shader->bindings : nullptr;
}

bool HackerContext::Dx12BeforeDispatch(DispatchContext *context, UINT64 shader_hash)
{
	mCurrentComputeShader = shader_hash;

	if (G->hunting == HUNTING_MODE_ENABLED && shader_hash) {
		EnterCriticalSectionPretty(&G->mCriticalSection);
		visit_shader(G->mVisitedComputeShaders, shader_hash);
		LeaveCriticalSection(&G->mCriticalSection);
	}

	return BeforeDispatch(context);
}

void HackerContext::Dx12AfterDispatch(DispatchContext *context)
{
	AfterDispatch(context);
}

// Scopes are opened and closed often enough to keep the vector's memory
static Dx12DrawScope scope_storage;

bool Dx12Draw(Dx12GraphicsCommandList *list, bool indexed, UINT count, UINT instances, UINT start,
		INT base_vertex, UINT start_instance)
{
	const Dx12PipelineInfo *pipeline = Dx12ListPipeline(list);
	UINT64 hashes[DX12_STAGE_COUNT];
	UINT64 times[5];
	bool timed = G->dx12_dump_hashes;
	SlowReason reason;
	int stage;

	if (!pipeline || pipeline->shaders[DX12_STAGE_CS])
		return false;
	{
		Profiling::Spike::Scope spike_filter(Profiling::Spike::DX12_FILTER);
		reason = draw_is_boring(list, pipeline);
	}
	if (reason == SLOW_NOT) {
		list->mFastDraws++;
		return false;
	}
	Dx12FlushFastDraws(list);
	Profiling::Spike::reason(reason, slow_reason_names[reason]);

	for (stage = 0; stage < DX12_STAGE_COUNT; stage++)
		hashes[stage] = pipeline->shaders[stage] ? pipeline->shaders[stage]->hash : 0;

	Profiling::Spike::Scope spike(Profiling::Spike::DX12_DRAW, L"draw with vs", hashes[DX12_STAGE_VS]);

	if (timed)
		times[0] = ticks();
	const auto acquisition = Dx12ShimLock();
	if (!dx12_shim || scope) {
		Dx12ShimUnlock();
		return false;
	}
	if (timed) {
		times[1] = ticks();
		stats.wait_ticks += times[1] - times[0];
	}

	// The previous owner may have published this buffer while we waited.
	if (acquisition == Dx12LockAcquisition::Contended && reason == SLOW_VB_UNKNOWN
	    && draw_is_boring(list, pipeline, true) == SLOW_NOT) {
		Dx12ShimUnlock();
		list->mFastDraws++;
		return false;
	}
	if (timed)
		InterlockedIncrement(&slow_draws[reason]);

	if (pipeline->filter.generation != (LONG)config_generation
	    || pipeline->filter.override_generation != G->shader_override_generation)
		work_out_filter(pipeline);

	if (reason == SLOW_SKIN) {
		// Whether the filter was right, to size it by
		unsigned long slot;
		UINT vbs;
		bool any = false;

		for (vbs = pipeline->vb_slots; _BitScanForward(&slot, vbs); vbs &= vbs - 1) {
			if (slot < ARRAYSIZE(list->mState.vertex_buffers) && list->mState.vertex_buffers[slot].BufferLocation
			    && skin_output_at(list->mState.vertex_buffers[slot].BufferLocation))
				any = true;
		}
		if (skin_noted.count(list->mState.vertex_buffers[0].BufferLocation)
		    || tracked_skin_outputs.contains(list->mState.vertex_buffers[0].BufferLocation))
			any = true;
		stats.skin_filter_misses += !any;
	}

	DrawContext c = indexed
		? DrawContext(DrawCall::DrawIndexedInstanced, 0, count, instances, base_vertex, start, start_instance, NULL, 0)
		: DrawContext(DrawCall::DrawInstanced, count, 0, instances, start, 0, start_instance, NULL, 0);

	open_scope(&scope_storage, list, pipeline, false);

	std::optional<SkinObservation> observation;
	if (count && instances && !tracked_skin_outputs.empty())
		observation = check_skin_texcoord(indexed, c);
	if (G->lod_program && (G->lod_program->indexed() || G->lod_program->has_components()) &&
	    indexed && count && instances == 1 && !base_vertex &&
	    !start_instance && (pipeline->vb_slots & G->lod_program->common_slots) == G->lod_program->common_slots &&
	    !list->mRays.predicated && !observation) {
		const auto &ib = list->mState.index_buffer;
		const auto input = skin_buffer_view(ib.BufferLocation, ib.SizeInBytes, 0, PUBLISHED_INDEX_BUFFER);
		LodIndex index{input.hash, start, count, instances, Dx12IndexWidth(ib.Format)};
		const auto slots = G->lod_program->slots_for(index.hash, hashes[DX12_STAGE_VS], c.call_info);
		if (index.covers(input.bytes) && slots && (pipeline->vb_slots & slots.mask()) == slots.mask() &&
		    !(pipeline->instance_slots & slots.mask())) {
			const auto stream = [&](UINT slot) {
				const auto &vb = list->mState.vertex_buffers[slot];
				return skin_buffer_view(vb.BufferLocation, vb.SizeInBytes, vb.StrideInBytes);
			};
			const auto position = stream(slots.position), uv = stream(slots.uv), weights = stream(slots.blend);
			if (count * index.width == input.bytes && list->mState.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST)
				index.data_hash = input.data_hash;
			if (position.hash && uv.hash && weights.data_hash)
				c.lod = LodObservation{G->lod_program->generation, hashes[DX12_STAGE_VS], index,
					position.hash, uv.hash, weights.data_hash, position.stride, uv.stride, weights.stride,
					weights.bytes, position.serial, hashes[DX12_STAGE_PS], LodBackend::Dx12, LodSubmission::Original,
					position.data_hash, uv.data_hash, slots};
		}
	}
	DesktopAnalysis::CommandScope trace(G->analyse_frame);
	dx12_shim->hacker_context->Dx12BeforeDraw(c, hashes);
	scope->marking = c.marking;
	std::optional<MaterialDrawCallbacks> callbacks;
	if (!c.call_info.skip && !(indexed && dx12_shim->shim_context->mState->ib_unbound))
		begin_material_callbacks(callbacks.emplace(), c.call_info);
	// D3D11 draws no triangles when the index buffer is explicitly unbound.
	// The D3D12 command list still has the game's index buffer bound.
	const bool index_unbound = indexed && dx12_shim->shim_context->mState->ib_unbound;
	const bool skip_draw = c.call_info.skip || index_unbound;
	DesktopAnalysis::PassDraw *record = nullptr;
	if (G->analyse_frame) {
		auto call = c.call_info;
		call.skip = skip_draw;
		Dx12FrameDumpDraw(list, pipeline, call);
		if (auto *passes = DesktopAnalysis::Passes())
			record = passes->Current();
	}
	if (timed)
		times[2] = ticks();
	stats.draws++;
	const auto draw_game = [&] {
		check_depth_write();
		trace_shader_draw();
		const auto native = [&] {
			const bool pending = !skip_draw && scope->skin_predicate;
			const bool predicate = !pending && !skip_draw && !tracked_skin_outputs.empty() &&
				(!list->mDeferredWrites || !list->mDeferredWrites->bound) && predicate_skin_draw(list, indexed);
			if (pending)
				set_skin_predicate(list, scope->skin_predicate, D3D12_PREDICATION_OP_EQUAL_ZERO);
			if (indexed)
				list->mOrig->DrawIndexedInstanced(count, instances, start, base_vertex, start_instance);
			else
				list->mOrig->DrawInstanced(count, instances, start, start_instance);
			if (pending || predicate)
				list->mOrig->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
		};
		if (indexed) {
			const bool raster = list->mRays.TracksCommands() && !skip_draw && !scope->skin_predicate &&
				!scope->rejected_indices && !scope->mod_draw_submitted &&
				!scope->vbs_changed && !scope->index_replacement.BufferLocation && !scope->topology_changed &&
				(scope->variant ? scope->pixel_patch_only : !scope->root_signature) && !scope->heaps_changed &&
				std::ranges::all_of(scope->parameters, [](const ChangedParameter &change) {
					return scope->signature && change.parameter < scope->signature->parameters.size() &&
						scope->signature->parameters[change.parameter].visibility == D3D12_SHADER_VISIBILITY_PIXEL;
				}) &&
				scope->game_list != Dx12DrawScope::GameList::Failed &&
				list->mRays.DrawRaster(list, count, start, {scope->variant, scope->shaders[DX12_STAGE_PS]});
			if (!raster)
				native();
			if (observation)
				record_skin_observation(list, *observation);
			if (list->mRays.TracksScene() || list->mRays.pending_unmatched)
				list->mRays.Draw(list, Dx12RayRecording::DrawKind::ProcessedNative, count, instances, start, base_vertex, start_instance);
		} else
			native();
	};
	stats.skipped += skip_draw;
	if (G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Outcome(index_unbound ? "index_unbound" : skip_draw ? "skipped" : "issued");
	if (!skip_draw) {
		Profiling::Spike::Scope spike_apply(Profiling::Spike::DX12_APPLY);
		bool deferred = false;
		std::optional<Dx12GameListResources> writes;
		if (scope->game_list == Dx12DrawScope::GameList::Failed || scope->rejected_indices) {
			if (G->analyse_frame && DesktopAnalysis::commands)
				DesktopAnalysis::commands->Outcome("restored");
			restore_list();
		} else if (apply_overrides(false, writes)) {
			const ModDraw args{count, instances, start, base_vertex, start_instance};
			if (indexed && dx12_shim->shim_context->mState->ib && !check_mod_indices({&args, 1}, true)) {
				if (G->analyse_frame && DesktopAnalysis::commands)
					DesktopAnalysis::commands->Outcome("restored");
				writes.reset();
				restore_list();
			} else
				deferred = !writes && indexed && count && instances && defer_skin_index_draw();
		} else {
			if (count && instances)
				DesktopDiagnostics::Record(G->frame_no, {"draw", "override_failed", list});
			if (G->analyse_frame && DesktopAnalysis::commands)
				DesktopAnalysis::commands->Outcome("override_failed");
		}
		if (c.lod) {
			if (c.lod_plan && (scope->vbs_changed & (1u << c.lod->slots.blend)) &&
			    dx12_shim->shim_context->mState->vbs[c.lod->slots.blend] == c.lod_plan->weights->resource)
				c.lod->submission = LodSubmission::Blend;
			list->mLodProgram = G->lod_program;
			list->mLodDevice = uintptr_t(dx12_shim->hacker_device);
			list->mLod.append({&*c.lod, 1});
		}
		if (scope->skin_predicate && list->mDeferredWrites && list->mDeferredWrites->bound) {
			writes.reset();
			restore_list();
		}
		draw_game();
		if (writes)
			writes->CommitWrites();
		if (G->analyse_frame) {
			writes.reset();
			Dx12FrameDumpOutputs(list, pipeline);
		}
		if (!deferred && scope->confirm_skin && count && instances)
			note_skin_draw_bindings(indexed);
	}
	if (timed)
		times[3] = ticks();
	callbacks.reset();
	dx12_shim->hacker_context->Dx12AfterDraw(c);
	const auto &submitted = scope->submitted_skin_draws;
	if (skip_draw && observation && scope->mod_draw_submitted && G->lod_program) {
		const auto *output = find_skin_output(list->mState.vertex_buffers[0].BufferLocation);
		if (output && (output->lod_index.hash || output->lod_mesh))
			record_skin_observation(list, *observation);
	}
	if (scope->skin_predicate && !index_unbound && (!skip_draw || scope->mod_draw_submitted)) {
		restore_list();
		set_skin_predicate(list, scope->skin_predicate, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
		list->mOrig->DrawIndexedInstanced(count, instances, start, base_vertex, start_instance);
		list->mOrig->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
	}
	if (skip_draw && !index_unbound && (!indexed || list->mState.index_buffer.BufferLocation)
	    && ((scope->rejected_indices && !scope->mod_draw_submitted) ||
	        std::ranges::any_of(scope->deferred_skin_draws, [&](const SkinIndexDraw &draw) {
		return std::ranges::find(submitted, draw) == submitted.end();
	}))) {
		Profiling::Spike::Scope spike_apply(Profiling::Spike::DX12_APPLY);
		restore_list();
		draw_game();
		DesktopDiagnostics::Record(G->frame_no, {"fallback",
			scope->rejected_indices && !scope->mod_draw_submitted ? "rejected_indices" : "missing_skin_draw", list});
		if (record)
			record->fallback = true;
		stats.skipped--;
		if (G->analyse_frame && DesktopAnalysis::commands)
			DesktopAnalysis::commands->Outcome("fallback");
	} else if (list->mRays.TracksScene() && indexed && skip_draw && !index_unbound &&
			scope->game_list != Dx12DrawScope::GameList::Failed) {
		list->mRays.Skipped(list);
		if (dx12_track_ray_meshes && !skin_outputs.empty()) {
			const auto *vs = pipeline->shaders[DX12_STAGE_VS];
			auto *output = find_skin_output(list->mState.vertex_buffers[0].BufferLocation);
			if (output && output->buffer && output->ray_skin && output->written_frame == G->frame_no && vs && vs->reads_position &&
					std::ranges::any_of(pipeline->input_layout, [](const auto &input) {
						return input.slot == 0 && !input.index && !input.offset && !input.per_instance &&
							input.format == DXGI_FORMAT_R32G32B32_FLOAT && !_stricmp(input.semantic.c_str(), "POSITION");
					}))
				list->mRays.BuildMesh(list, output->buffer, output->ray_skin, output->vertices, output->stride);
		}
	}
	if (scope->confirm_skin)
		confirm_skin_candidate(indexed || !scope->deferred_skin_draws.empty(), &c.call_info);

	trace.Finish();
	prime_filter(pipeline);
	close_scope();
	if (timed) {
		times[4] = ticks();
		stats.before_ticks += times[2] - times[1];
		stats.draw_ticks += times[3] - times[2];
		stats.after_ticks += times[4] - times[3];
	}
	Dx12ShimUnlock();
	return true;
}

bool Dx12Dispatch(Dx12GraphicsCommandList *list, UINT x, UINT y, UINT z, const Dx12IndirectCommand *indirect)
{
	const Dx12PipelineInfo *pipeline = Dx12ListPipeline(list);
	DispatchContext c = indirect ? DispatchContext(nullptr, 0) : DispatchContext(x, y, z);
	SkinDispatch skin;

	bool skinning, unconfirmed = false, ran;
	SlowReason reason;

	if (!pipeline || !pipeline->shaders[DX12_STAGE_CS])
		return false;

	// Settled without the lock: the dispatch may be one the engine would
	// do nothing about, see skin_is_boring
	reason = SLOW_NOT;
	{
		Profiling::Spike::Scope spike_filter(Profiling::Spike::DX12_FILTER);

		skinning = !indirect && is_skinning_shader(pipeline->shaders[DX12_STAGE_CS]);
		if (skinning && !resolve_skin(list, Dx12ListRootSignature(list, true), x, y, z, &skin)) {
			skinning = false;
			unconfirmed = true;
		}
		if (skinning)
			reason = skin_is_boring(list, pipeline, &skin);
	}
	if (skinning) {
		if (reason == SLOW_NOT) {
			if (G->dx12_dump_hashes)
				InterlockedIncrement(&fast_skins);
			list->mFastDraws++;
			return false;
		}
		if (G->dx12_dump_hashes)
			InterlockedIncrement(&slow_draws[reason]);
		Profiling::Spike::reason(16 + reason, slow_reason_names[reason]);
	} else {
		Profiling::Spike::reason(31, L"dispatch that does not skin");
	}

	Dx12FlushFastDraws(list);

	Profiling::Spike::Scope spike(Profiling::Spike::DX12_DISPATCH, L"dispatch with cs", pipeline->shaders[DX12_STAGE_CS]->hash);

	Dx12ShimLock();
	if (!dx12_shim || scope) {
		Dx12ShimUnlock();
		return false;
	}
	stats.skin_unconfirmed += unconfirmed;
	const auto *compute = pipeline->shaders[DX12_STAGE_CS];
	const UINT64 *added = nullptr;
	const auto *replacement = G->fix_enabled && DxilMayPatchBase(compute)
		? DxilGameShader(compute, DxilPatchUse::Draw, &added) : nullptr;
	auto dispatch = [&](bool modified) {
		ID3D12PipelineState *variant = nullptr;
		if (replacement && !added[0] && !added[1]) {
			Dx12PipelineVariantDesc wanted{};
			wanted.shaders[DX12_STAGE_CS] = replacement;
			bool retry = false;
			variant = Dx12PipelineVariant(pipeline, dx12_shim->device, &wanted, nullptr, retry);
			if (variant) {
				list->mOrig->SetPipelineState(variant);
				Dx12ShimPin(list, variant);
			}
		}
		if (indirect)
			indirect->Issue(list, modified || variant);
		else if (list->mRays.TracksCommands())
			list->mRays.Dispatch(list, x, y, z, modified || variant);
		else
			list->mOrig->Dispatch(x, y, z);
		if (variant)
			list->mOrig->SetPipelineState(list->mState.pipeline);
		return modified || variant;
	};

	if (skinning) {
		UINT64 hashes[DX12_STAGE_COUNT] = {};
		DrawContext draw(DrawCall::Draw, skin.count, 0, 0, 0, 0, 0, NULL, 0);

		if (!skin_noted.empty())
			forget_noted_other(&skin);

		// The shader that skins is what a mod's command lists for
		// vertex shaders are run for
		hashes[DX12_STAGE_VS] = compute->hash;
		if (pipeline->filter.generation != (LONG)config_generation
		    || pipeline->filter.override_generation != G->shader_override_generation)
			work_out_filter(&pipeline->filter, hashes, nullptr, replacement != nullptr);

		open_scope(&scope_storage, list, pipeline, true);
		scope_storage.skin = &skin;
		scope_storage.skip_skin_position = false;
		scope_storage.skin_draw_requested = false;
		scope_storage.skin_capture.original_position = 0;
		if (G->analyse_frame)
			scope_storage.skin_capture = { skin.count, skin.stride, skin_output_hash(skin.count, skin.stride) };
		scope_storage.skin_inputs_read = 0;
		scope_storage.requested_texcoord = false;
		scope_storage.lod_override = nullptr;
		scope_storage.texcoord_override = nullptr;
		scope_storage.skin_mesh.reset();
		scope_storage.skin_texcoord.reset();

		bool skip_dispatch = false;
		if (G->hunting == HUNTING_MODE_ENABLED) {
			CriticalSectionGuard(&G->mCriticalSection);
			UINT64 hash = hashes[DX12_STAGE_VS];
			visit_shader(G->mVisitedComputeShaders, hash);
			skip_dispatch = G->mSelectedComputeShader == hash && G->marking_mode == MarkingMode::SKIP;
		}
		DesktopAnalysis::CommandScope trace(G->analyse_frame);
		dx12_shim->hacker_context->Dx12BeforeDraw(draw, hashes);
		// Keep the game's dispatch intact until the indexed fetch validates the pending mesh.
		if (scope->lod_mesh && scope->unknown_skin && !skip_dispatch && !draw.call_info.skip && !scope->skin_draw_requested &&
		    !scope->mod_skinned && !dx12_shim->shim_context->mState->vbs[0] &&
		    !dx12_shim->shim_context->mState->vbs[SKIN_BLEND_SLOT]) {
			static UINT64 next_skin;
			scope->pending_skin = ++next_skin;
			skin_draw(scope->lod_mesh->vertices);
		}
		if (G->analyse_frame && DesktopAnalysis::commands)
			DesktopAnalysis::commands->Outcome(skip_dispatch ? "skipped" : "issued");
		stats.skin_dispatches++;
		if (G->analyse_frame) {
			auto &capture = scope_storage.skin_capture;
			// Unchecked slots must not trigger alias learning just to populate the log.
			if (!capture.position)
				capture.position = skin_buffer_view(skin.source_va, skin.count * skin.stride, skin.stride).hash;
			if (!capture.blend)
				capture.blend = skin_buffer_view(skin.weights_va, skin.count * skin.weight_stride, skin.weight_stride).hash;
			c.call_info.skip = skip_dispatch;
			capture.output_va = skip_dispatch ? 0 : skin.output_va;
			Dx12FrameDumpDraw(list, pipeline, c.call_info, &capture);
		}
		// A mod's replacement vertices live in a separate buffer. The game's
		// output is still needed unless hunting explicitly suppresses its CS.
		restore_list();
		if (!skip_dispatch) {
			dispatch(false);
			if (G->analyse_frame)
				Dx12FrameDumpOutputs(list, pipeline);
			if (dx12_standins_live)
				game_wrote_buffers(list, scope_serial);
		}
		// A mod that skinned its own vertices without skipping the
		// game's still has them drawn on D3D11 while it leaves them
		// bound: the game's draw that follows skins what is bound, to
		// the same buffer. One that bound something else has that
		// drawn, which nothing of ours holds.
		if (!draw.call_info.skip && !mod_skin_inputs_bound()) {
			forget_skin_output(skin.output_va);
			if (G->dx12_dump_hashes)
				dump_skin_source(&skin, hashes[DX12_STAGE_VS]);
		}
		dx12_shim->hacker_context->Dx12AfterDraw(draw);
		// A failed replacement still needs the original mesh as a fallback.
		const bool hide = scope->skip_skin_position && !scope->skin_draw_requested && !skip_dispatch && !list->mRays.predicated;
		if (hide)
			forget_skin_output(skin.output_va);
		if (hide || scope->skin_mesh || !tracked_skin_outputs.empty())
			record_skin_producer(skin, hide);

		trace.Finish();
		prime_filter(pipeline);
		close_scope();
		Dx12ShimUnlock();
		return true;
	}

	open_scope(&scope_storage, list, pipeline, true);

	DesktopAnalysis::CommandScope trace(G->analyse_frame);
	ran = dx12_shim->hacker_context->Dx12BeforeDispatch(&c, pipeline->shaders[DX12_STAGE_CS]->hash);
	const size_t previous = list->mRays.cache_dispatches.size();
	bool modified = false;
	if (G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Outcome(ran ? "issued" : "skipped");
	if (G->analyse_frame) {
		auto call = c.call_info;
		call.skip = !ran;
		Dx12FrameDumpDraw(list, pipeline, call, nullptr, indirect);
	}
	if (ran) {
		std::optional<Dx12GameListResources> writes;
		apply_overrides(false, writes);
		modified = dispatch(scope->heaps_changed || scope->variant || !scope->parameters.empty());
		if (G->analyse_frame)
			Dx12FrameDumpOutputs(list, pipeline);
	}
	dx12_shim->hacker_context->Dx12AfterDispatch(&c);
	ID3D12Resource *cache_output = nullptr;
	if (ran && x && y == 1 && z == 1 && !modified && !list->mRays.predicated &&
			pipeline->shaders[DX12_STAGE_CS]->skin_cache && !standalone_skin_skips.empty())
		cache_output = record_cache_producer(list, x, previous);
	if (ran && (indirect || (x && y && z)) && Dx12TrackGameWrites()) {
		if (indirect && indirect->info.writes_uav)
			forget_game_writes(list, scope_serial);
		else
			game_wrote_buffers(list, scope_serial, cache_output);
	}

	trace.Finish();
	close_scope();
	Dx12ShimUnlock();
	return true;
}

void Dx12ToggleMods()
{
	if (mods_faulted) {
		Dx12LogInfo("disable_dx12_mods pressed - mods stay off: a command list of theirs failed to close\n");
		return;
	}
	dx12_mods_disabled = !dx12_mods_disabled;
	if (dx12_mods_disabled)
		ModAudio::StopAll();
	Dx12LogInfo("disable_dx12_mods pressed - mods %s\n", dx12_mods_disabled ? "disabled" : "enabled");
}

void Dx12ModsFaulted(HRESULT hr)
{
	if (mods_faulted)
		return;
	mods_faulted = true;
	dx12_mods_disabled = true;
	ModAudio::StopAll();
	dx12_draw_path_active = false;

	Dx12DumpNote("*** Frame %u: a command list of the mods failed to close (0x%x) and was not executed. "
		"Mods are off until the game restarts.\n", dx12_frame, hr);
	LogOverlay(LOG_WARNING, "Mods are off until the game restarts: a command list of the mods failed to close (0x%x). "
		"Details are in the log.\n", hr);
}

// The hashes in a form to copy from, which the overlay is not
static void log_selected_shaders()
{
	static const char *const names[] = { "vertex", "pixel", "geometry", "hull", "domain", "compute" };
	static UINT64 logged[ARRAYSIZE(names)];
	const UINT64 selected[ARRAYSIZE(names)] = {
		G->mSelectedVertexShader, G->mSelectedPixelShader, G->mSelectedGeometryShader,
		G->mSelectedHullShader, G->mSelectedDomainShader, G->mSelectedComputeShader,
	};
	size_t i;

	for (i = 0; i < ARRAYSIZE(names); i++) {
		if (selected[i] == logged[i])
			continue;
		logged[i] = selected[i];
		if (selected[i] != (UINT64)-1)
			Dx12LogInfo("Selected %s shader: hash_dx12 = %016llx\n", names[i], selected[i]);
	}
}

// A [ShaderRegex] section without patterns applies to every shader of the
// models it names, which is how a mod gets to look at every draw. Under D3D11
// that is settled as shaders are created. The game's shaders are not ours
// here, so the ones it has made pipelines of since the last frame are linked
// up now.
static size_t regex_linked_shaders;
static std::unordered_map<UINT64, std::weak_ptr<const Dx12ShaderInfo>> completed_shaders;
static HashSet patches_without_callbacks;
static bool patches_changed;
static LONGLONG regex_config_ready;

void Dx12DrawPathConfigReloaded()
{
	refresh_skin_state();
	regex_linked_shaders = 0;
	completed_shaders.clear();
	patches_changed |= !patches_without_callbacks.empty();
	patches_without_callbacks.clear();
	regex_config_ready = shader_regex_dxil_groups ? ShaderStats::now() : 0;
	Dx12PrepareExistingPipelines();
	forget_unpacked_buffers();
	forget_rigid_weights_copies();
	bone_buffers.clear();
	// What the mods wrote before is not what the ones there now would
	// write, if they write at all. The lists that use it have it pinned.
	for (auto &entry : published)
		release_standin(&entry.second);
	written_ranges.clear();
	for (auto &word : written_filter)
		InterlockedExchange64(&word, 0);

	// Which part of a vertex buffer counts depended on what the mods
	// ask for, as does all that was worked out from their sections
	config_generation++;
	guard_count = 0;
	InterlockedExchange64(&guard_bits, 0);
	for (auto i = reaches.begin(); i != reaches.end();) {
		if (i->second.state != REACH_PENDING)
			i = reaches.erase(i);
		else
			++i;
	}
}

static UINT reported_epoch;

static void note_memory()
{
	DXGI_QUERY_VIDEO_MEMORY_INFO process = {};
	UINT64 skinned = 0, standin_bytes = 0;
	unsigned standins = 0;
	LARGE_INTEGER frequency;

	for (const auto &output : skin_outputs)
		skinned += (output.second.buffer ? output.second.bytes : 0) + (output.second.spare ? output.second.spare_bytes : 0);
	for (const auto &entry : published) {
		D3D11_BUFFER_DESC desc;

		if (!entry.second.standin)
			continue;
		entry.second.standin->GetDesc(&desc);
		standin_bytes += desc.ByteWidth;
		standins++;
	}
	Dx12ShimProcessMemory(&process);
	QueryPerformanceFrequency(&frequency);
	Dx12DumpNote("  Memory of the GPU: mods have %ld textures of %lld MB and %ld buffers of %lld MB (%ld of them under 64 KB, "
		"which take %lld MB for %lld KB; %u stand in for buffers of the game, %llu MB), and %ld more for writes while the game's lists "
		"use %ld of them, %lld MB; %llu MB of vertices skinned for mods in %Iu places; the process uses %llu MB of the GPU's memory, "
		"which it was given %llu MB of\n",
		dx12_memory.textures, dx12_memory.texture_bytes >> 20, dx12_memory.buffers, dx12_memory.buffer_bytes >> 20,
		dx12_memory.small_buffers, ((LONG64)dx12_memory.small_buffers * D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT) >> 20,
		dx12_memory.small_buffer_asked >> 10, standins, standin_bytes >> 20, dx12_memory.spares, dx12_memory.renamed,
		dx12_memory.spare_bytes >> 20, skinned >> 20, skin_outputs.size(), process.CurrentUsage >> 20, process.Budget >> 20);
	Dx12DumpNote("  Evicted mod resources: %ld of %lld MB now; since the last report %ld of %lld MB evicted, %ld of %lld MB made "
		"resident again in %.1f ms, %ld uses left out as that failed\n",
		dx12_memory.evicted, dx12_memory.evicted_bytes >> 20, dx12_memory.evictions, dx12_memory.eviction_bytes >> 20,
		dx12_memory.restores, dx12_memory.restore_bytes >> 20, dx12_memory.restore_ticks * 1000.0 / frequency.QuadPart,
		dx12_memory.restore_failures);
	dx12_memory.evictions = dx12_memory.restores = dx12_memory.restore_failures = 0;
	dx12_memory.eviction_bytes = dx12_memory.restore_bytes = dx12_memory.restore_ticks = 0;
	Dx12DumpNote("  Evicted by the game: since the last report %ld resources, %ld of them held back as lists of ours had read them "
		"lately, %ld held back before passed on; %ld resources the game had evicted were made resident again for a list of ours to "
		"read, %ld reads left out as that failed\n",
		InterlockedExchange(&dx12_memory.game_evictions, 0), InterlockedExchange(&dx12_memory.game_evictions_held, 0),
		InterlockedExchange(&dx12_memory.game_evictions_passed, 0), dx12_memory.game_restores, dx12_memory.game_restore_failures);
	dx12_memory.game_restores = dx12_memory.game_restore_failures = 0;
}

void Dx12RelinkShader(const Dx12ShaderInfo *shader)
{
	completed_shaders.insert_or_assign(shader->hash, Dx12ShaderOwner(*shader));
}

static void link_shader_regex()
{
	std::vector<std::shared_ptr<const Dx12ShaderInfo>> found;
	regex_linked_shaders = Dx12GetShaders(regex_linked_shaders, &found);
	for (const auto &source : found)
		completed_shaders.insert_or_assign(source->hash, source);
	for (auto &[hash, owner] : completed_shaders) {
		auto source = owner.lock();
		if (!source)
			continue;
		auto shader = Dx12AnalyzeShader(source.get());
		if (!shader || (!shader_regex_d3d_groups && !shader_regex_dxil_groups))
			continue;
		auto matches = DxilMatchedGroups(shader);
		if (unlink_shader_regex_command_lists_and_filter_index(hash))
			++G->shader_override_generation;
		auto links = link_shader_regex_groups(dx12_stage_names[shader->stage], hash, shader->declarations, shader, matches);
		if (!matches.empty() && !links.linked)
			patches_changed |= patches_without_callbacks.insert(hash).second;
		else
			patches_changed |= patches_without_callbacks.erase(hash) != 0;

		if (is_skinning_shader(shader) && link_shader_regex_groups("vs", hash, nullptr).linked)
			Dx12DumpNote("Skinning: compute shader %016llx is taken to skin meshes, its dispatches are draws to the mods\n", hash);
	}
	completed_shaders.clear();
}

void Dx12DrawPathFrameEnded()
{
	bool all = G->hunting == HUNTING_MODE_ENABLED && !dx12_mods_disabled;
	LARGE_INTEGER frequency;
	LONG reasons[SLOW_REASONS];
	double per_frame;
	HashSet *hashes;
	Profiling::Spike::Scope spike(Profiling::Spike::DX12_UPKEEP, L"upkeep");

	if (G->hunting == HUNTING_MODE_ENABLED)
		log_selected_shaders();

	link_shader_regex();
	if (ShaderRecords::pending.load(std::memory_order_acquire))
		ShaderRecords::LinkCommands();
	if (regex_config_ready) {
		QueryPerformanceFrequency(&frequency);
		Dx12LogInfo("Frame %u: %.3f ms from configuration load to linking %zu shaders\n",
			dx12_frame, (ticks() - regex_config_ready) * 1000.0 / frequency.QuadPart, regex_linked_shaders);
		regex_config_ready = 0;
	}
	ShaderStats::report(dx12_frame);
	update_reaches();
	if (!skin_dumps.empty())
		finish_skin_dumps();
	// Of the frame that ended, whose count the engine has reset
	InterlockedExchange(&fast_draws_pending, 0);

	if (G->dx12_dump_hashes && !(G->frame_no % 300)) {
		Dx12DumpNote("Frame %u, since the last of these lines: the engine saw %u draws and skipped %u, mods drew %u times and dispatched %u; "
			"vertex buffers newly matched %u, constant buffer lookups matched %u, index reach worked out %u, failed %u, pending %Iu; "
			"%Iu shaders linked to ShaderRegex, %Iu ShaderOverride hashes; %u submissions of our own list\n",
			dx12_frame, stats.draws, stats.skipped, stats.mod_draws, stats.mod_dispatches,
			stats.vertex_buffers_matched, stats.constant_buffers_matched, stats.reaches_known, stats.reaches_failed,
			pending_reaches.size(), regex_linked_shaders, G->mShaderOverrideMap.size(),
			dx12_shim_epoch - reported_epoch);
		QueryPerformanceFrequency(&frequency);
		per_frame = 1000.0 / frequency.QuadPart / 300;
		Dx12DumpNote("  Per frame the draws took %.2f ms waiting for the lock, %.2f ms before the draw (%.2f ms of that asking about "
			"vertex buffers), %.2f ms applying and drawing, %.2f ms after; %u buffers were answered as before, %u looked up; "
			"%u more draws and %u dispatches that skin were not stopped for\n",
			stats.wait_ticks * per_frame, stats.before_ticks * per_frame, stats.buffer_ticks * per_frame,
			stats.draw_ticks * per_frame, stats.after_ticks * per_frame, stats.buffers_remembered, stats.buffers_looked_up,
			(unsigned)InterlockedExchange(&fast_draws, 0), (unsigned)InterlockedExchange(&fast_skins, 0));
		for (LONG &count : reasons)
			count = InterlockedExchange(&slow_draws[&count - reasons], 0);
		Dx12DumpNote("  The others were stopped for because of: settings %d, a pipeline not looked at yet %d, command lists doing more "
			"than asking %d, a condition of a command list %d (%u watched), IniParams %d, a vertex buffer not known %d, wanted by a mod %d, "
			"written since %d, the index buffer %d, "
			"a constant buffer %d, a buffer a mod had skinned %d, a texture %d; of the buffers looked up %u were none known, %u not settled, "
			"%u changed during validation, %u new\n",
			reasons[SLOW_SETTINGS], reasons[SLOW_FILTER], reasons[SLOW_LISTS], reasons[SLOW_GUARD], guard_count,
			reasons[SLOW_INI_PARAMS], reasons[SLOW_VB_UNKNOWN],
			reasons[SLOW_VB_WANTED], reasons[SLOW_VB_CHANGED], reasons[SLOW_IB], reasons[SLOW_CB], reasons[SLOW_SKIN], reasons[SLOW_TEXTURE],
			stats.lookups_missing, stats.lookups_unsettled, stats.lookups_unstamped, stats.lookups_new);
		Dx12DumpNote("  Skinning: %u dispatches of the game were shown to the mods as draws and %u with such a shader were not, "
			"mods had their own vertices skinned %u times and failed to %u times, %u vertex buffers of draws were swapped for those, "
			"%Iu of them are kept, %u draws the filter stopped for one had none. Descriptor tables copied: %u in the game's reserve, "
			"%u in the side heap for mods and %u for the game's own, of %u descriptors in all, switching to that heap %u times; "
			"%u tables could not be for having no end or no known heap, %u for want of room\n",
			stats.skin_dispatches, stats.skin_unconfirmed, stats.skin_replaced, stats.skin_failed, stats.skin_swapped,
			skin_outputs.size(), stats.skin_filter_misses, stats.table_copies, stats.side_copies, stats.side_base_copies,
			stats.table_descriptors, stats.side_switches, stats.table_unbounded, stats.table_no_room);
		if (stats.bone_reads)
			Dx12DumpNote("  Skinning vs-t0: %u reads, %u conversions, %u failed conversions\n",
				stats.bone_reads, stats.bone_conversions, stats.bone_failures);
		Dx12DumpNote("  Buffers of the game that mods write: %u have one of ours standing in, which %u vertex buffers of mod draws were swapped for\n",
			dx12_standins_live, stats.written_swapped);
		Dx12DumpNote("  Mod draws with shaders of their own: %u made with them, %u of those with the game's root signature extended for them, %u with the game's for want of a pipeline with them\n",
			stats.custom_draws, stats.custom_extended, stats.custom_failed);
		if (stats.republished) {
			Dx12DumpNote("  Buffers a mod matches were worked out again %u times, %u of them without a line for being too many\n",
				stats.republished, stats.republished_unnoted);
		}
		Dx12DumpNote("  The fence was signalled %lld times for what game lists had pinned, which %lld times were executed on "
			"another queue than ours, which was made to wait for ours %lld times and %lld times ran them without, not being able to; "
			"%lld pages of upload memory were created and %lld released; %lld times a resource "
			"of a mod was given another D3D12 resource for a write while game lists use it\n",
			InterlockedExchange64(&dx12_stats.pin_signals, 0), InterlockedExchange64(&dx12_stats.pin_lates, 0),
			InterlockedExchange64(&dx12_stats.queue_waits, 0), InterlockedExchange64(&dx12_stats.queue_waits_skipped, 0),
			InterlockedExchange64(&dx12_stats.upload_pages_created, 0),
			InterlockedExchange64(&dx12_stats.upload_pages_released, 0),
			InterlockedExchange64(&dx12_stats.resources_renamed, 0));
		Dx12DumpNote("  DX12 buffer replacements made %lld synchronous allocation attempts\n",
			InterlockedExchange64(&dx12_stats.rename_allocations, 0));
		note_memory();
		stats = {};
		reported_epoch = dx12_shim_epoch;
	}

	if (patches_changed || seen_override_generation != G->shader_override_generation) {
		patches_changed = false;
		seen_override_generation = G->shader_override_generation;

		hashes = new HashSet(patches_without_callbacks);
		if (ShaderRecords::fixes)
			for (auto hash : ShaderRecords::FixHashes())
				hashes->insert(hash);
		for (const auto &entry : G->mShaderOverrideMap)
			hashes->insert(entry.first);

		AcquireSRWLockExclusive(&wanted_lock);
		std::swap(wanted_hashes, hashes);
		ReleaseSRWLockExclusive(&wanted_lock);
		delete hashes;
		config_generation++;
		dx12_draw_generation++;
	}

	if (want_all != all) {
		want_all = all;
		dx12_draw_generation++;
	}

	// The key for comparing against the game as it is switches the
	// overrides off, but hunting carries on
	dx12_draw_path_active = all || (!dx12_mods_disabled && G->fix_enabled && wanted_hashes && !wanted_hashes->empty());

	// Native suballocations can move every frame. Retain only recently used
	// expanded buffers. Submitted lists pin their own references.
	std::erase_if(written_ranges, [](auto &item) {
		std::erase_if(item.second, [](const auto &range) {
			auto *entry = range.second;
			if (dx12_frame - entry->frame <= 1)
				return false;
			release_standin(entry);
			return true;
		});
		return item.second.empty();
	});
	if (!(G->frame_no & 255)) {
		forget_unused_published();
		forget_unused_skin_outputs();
		std::erase_if(bone_buffers, [frame = (UINT64)G->frame_no.load()](const auto &entry) {
			return ShimResourceOf(entry.second.Get())->game_write_frame + 256 < frame;
		});
	}
	if (!tracked_skin_outputs.empty())
		dx12_skin_meshes.Expire(G->frame_no);
	if (skin_noted_live)
		expire_skin_candidates();

	refresh_guards();
}
