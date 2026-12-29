// A D3D12 renderer shaped like the game's, for timing the engine shim without
// the game: about a thousand small draws a frame over a few passes, a buffer
// per vertex stream of every mesh, descriptors copied into the shader visible
// heap for every draw, constant buffers and some vertex buffers handed out
// anew from an upload buffer every frame, and buffers uploaded every frame.
//
// harness.exe [frames=3000] [nodll] [meshes=350] [passes=3] [draw-from=K] [dump=file.bmp]
//             [key=VK] [keyframe=N] [uploads=60] [churn=1] [table=4] [heap=N] [pipelines=8]
//             [video] [planes=N] [streaming=N [streaming-count=K]] [buffers=N [buffer-count=K] [buffer-bytes=B]]
//             [gpu-upload] [upload-queue=copy]
//             [dxil] [dxbc-5.1] [strip-dxbc-reflection] [no-srv | unset-srv-table | shared-srv] [rootconst | full-root]
//             [debug] [threads=1] [rereach=K] [contend] [generated=N]
//             [generated_thread=1] [interleave=1] [queue2=1] [markers=1] [decay]
//             [profile | profile=present] [test [move | evict [evictstop=N] | lowmip]]
//             [direct-heap] [bundle | bundle-draws | bundle-initial]
//             [scene=file [slot=vb0] [appear=N]]
//             [warmup=300] [lockstep=<ring>:<index>:<count> [block=N] [times=file]]
//             [preload=file.dll | postload=file.dll] [early-device | concurrent-init]
// Prints the median frame time of the frames after the first `warmup`.
//   lockstep=...   the frames after the warmup take turns with other
//                  harness processes, block (4) frames at a time
//                  (../common/lockstep.h); times=file writes the recording
//                  and presenting times of each of them for lockstep.py
//   dump=file.bmp  the last frame as a picture and its checksum
//   draw-from=K    only the meshes from index K on are drawn, for a scene of
//                  a few draws a frame
//   draw-from-after-warmup=K  change the first mesh to K after warmup
//   capture=N,...  report pictures at these zero-based frames without BMP files
//   pause=N,MS  pause before recording frame N and report when drawing resumes
//   sync=N      signal the test runner before frame N and wait for input
//   min-ms=MS   keep drawing for at least MS milliseconds
//   key=VK         a key press the shim sees at frame keyframe
//   webui          exercise the test DLL's WebUI endpoint around generated presents
//   preload=file.dll  loads that DLL from the harness's folder before
//                  d3d11.dll, as a program injected before the DLL is
//                  (check.sh reshade)
//   postload=file.dll  loads a second graphics layer after d3d11.dll
//   early-device  create and release a device before d3d11.dll, then probe
//                 four more devices before creating the rendering device
//   concurrent-init  create the rendering device while DXGI reads d3dx.ini
//   uploads, churn the buffers handed out from the upload ring each frame
//   geometry       pass triangles through an unchanged geometry shader
//   recreate-pipelines   release and recreate the pipelines before recording any draws
//   pipelines=N    cycle through N pipelines in draw order instead of the default material pattern
//   table=N        SRVs in the pixel shaders' table; heap=N its shader visible heap
//   video          a 1080p texture written whole every frame
//   planes=N       new textures for the Y, U and V planes of a video (A8, 800x600
//                  and twice 400x300) every N frames, uploaded whole once each
//   streaming=N    a new 2048x2048 BC7 texture every N frames, uploaded whole once;
//                  streaming-count=K makes it K of them
//   buffers=N      K (buffer-count, 16) new ranges of B bytes (buffer-bytes, 262144)
//                  of a pool buffer uploaded every N frames, each with other contents
//   gpu-upload     the upload buffers of planes, streaming and buffers in CPU-visible video
//                  memory (D3D12_HEAP_TYPE_GPU_UPLOAD, needs Resizable BAR)
//   upload-queue=copy  the copies of planes, streaming and buffers on a copy queue
//   dxil           the game's shaders compiled to DXIL (dxcompiler.dll next to it)
//   rootconst      root constants in the root signature
//   full-root      leave no room for another descriptor table
//   direct-heap    the root signature 1.1 with CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED,
//                  which the shaders do not use
//   bundle         the state of each mesh's draw set by a bundle the list
//                  executes before the draw; bundle-draws: the draw in it too;
//                  bundle-initial: the pipeline state given to the bundle's
//                  Reset in place of a SetPipelineState in it
//   threads=1      passes after the first recorded on a thread of their own
//   generated=N    N more presents after each frame's, without draws, as frame
//                  generation adds, from frame GENERATED_FROM on: the present
//                  after the one that loads the mods runs [Present] as a frame
//   generated_thread=1  the generated presents made by a thread of their own,
//                  started after the frame's present; the next frame waits for them
//   interleave=1   the generated presents of a frame made while the next frame
//                  executes its first list, which then holds the first half of
//                  the passes (at least half of the draws): half of them (rounded down) before
//                  it, the others after it, then its second list and its own
//                  present. The frame is drawn to an offscreen target that the
//                  second list copies to the swap chain's buffer.
//   queue2=1       the scene's two lists executed on a second direct queue,
//                  drawn to an offscreen target that a list on the swap chain's
//                  queue copies to its buffer after a fence wait
//   markers=1      loads fake_nvapi/nvapi64.dll (build.bat) before the device is
//                  made and calls its NvAPI_D3D_SetLatencyMarker PRESENT_START
//                  with the frame index right before each frame's own present
//   test           the meshes and textures that Mods/test.ini looks for (check.sh)
//   move, evict    with test: see move_test and evict_test below
//   lowmip         with test: see lowmip_test below
//   decay          the meshes' buffers left to D3D12's state decay, see decay below
//   ib-views       cycle the visible index buffer length without changing the drawn indices
//   vb-views       bind copies of the same positions at different offsets up to the same buffer end
//   padded-vb      test with four extra bytes after mesh A's indexed vertices
//   scene=file     the parts of real mods (cpu/dx12.sh); appear=N: a mod at a time
//                  for N frames, CYCLES=N in the environment repeats them,
//                  STEADY profiles the steady frames in place of the first ones
// Exits with 1 when D3D12 fails, an argument is unknown or a part of a scene
// cannot be given its hash.

#include "../common/dhash_fixture.h"
#include <windows.h>
#include <winioctl.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <dxcapi.h>
#include <dbghelp.h>
#include <deque>
#include <map>
#include <string>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <atomic>
#include <bit>
#include <thread>
#include <algorithm>
#include <limits.h>
#include "../common/crc.h"
#include "../common/window.h"
#include "../common/wheel.h"
#include "../common/isolate.h"
#include "../common/lockstep.h"
#include "../common/watchdog.h"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "ole32.lib")

static unsigned report_debug_errors();
#define CHECK(x) do { HRESULT hr__ = (x); if (FAILED(hr__)) { printf("FAILED %s = 0x%08x at line %d\n", #x, (unsigned)hr__, __LINE__); report_debug_errors(); fflush(stdout); ExitProcess(1); } } while (0)

static const UINT WIDTH = 640, HEIGHT = 360;
static const UINT BACK_BUFFERS = 3;
static const UINT TEXTURES = 64;
static const UINT TEXTURE_SIZE = 64;
static const UINT VERTICES = 24, INDICES = 36;
static const UINT MAX_DYNAMIC_UPLOADS = 256;
static UINT DYNAMIC_UPLOADS = 60;
static UINT churn = 1;
// rereach=K: every 8 frames the index buffers of K plain meshes are written
// again with the order of a triangle flipped, which makes the shim work out
// how far they reach once more (small buffers a game writes over and over)
static UINT rereach;
// contend: a thread makes and releases big committed resources the whole
// time, as a game streaming in its world does
static bool contend;
static std::atomic<bool> contend_stop;
static UINT generated_presents;
const UINT GENERATED_FROM = 100;
// generated_thread: the generated presents made by a thread of their own, as
// frame generation presents from a thread other than the game's
static bool generated_thread;
static HANDLE generated_go, generated_done;
static UINT generated_count;
static bool generated_pending;
// interleave: a frame's generated presents are made while the next frame
// executes its first list, which holds at least half of the draws
static bool interleave;
// queue2: the scene's lists executed on a second direct queue, drawn to
// side_target and copied to the swap chain's buffer on the first queue
static bool scene_queue_mode;
static ID3D12CommandQueue *scene_queue;
static ID3D12Fence *scene_fence;
static ID3D12CommandAllocator *scene_copy_allocators[BACK_BUFFERS];
static ID3D12GraphicsCommandList *scene_copy_list;
// markers: NvAPI_D3D_SetLatencyMarker PRESENT_START of fake_nvapi/nvapi64.dll
// before every frame's own present, with the frame index as its frame ID
static bool markers;
typedef int (__cdecl *SetLatencyMarkerProc)(IUnknown *device, void *params);
static SetLatencyMarkerProc set_latency_marker;
typedef LONG (__cdecl *FakeMarkerCallsProc)(LONG64 *last_frame);
static FakeMarkerCallsProc fake_marker_calls;
struct LatencyMarkerParams {
	UINT version;
	UINT64 frame_id;
	UINT marker_type;
	BYTE reserved[64];
};
static_assert(sizeof(LatencyMarkerParams) == 88, "NV_LATENCY_MARKER_PARAMS_V1");
static std::atomic<UINT> contend_rounds;
static bool test, padded_vb;
// move (with test): the positions of mesh A are moved by copies between
// buffers of the GPU, as an engine compacting its pools does: at frame 500 to
// pool 1 +65792, at 600 to pool 2 +256, at 700 pool 2 whole to pool 3 by
// CopyResource, at 800 to pool 1 +131072 in two halves. A stays hidden while
// the hash goes with it, up to 800, where no copy is of it whole. At 900 pool
// 2 +256 is copied to pool 1 +196608 by the second list, recorded before the
// first list writes other positions to pool 2 +256: executed in that order, A
// is drawn. At 1000 pool 2 +256 gets A's positions again and a list of its
// own copies them to pool 3 +4096 (A hidden); at 1100 pool 2 +256 gets other
// positions and that list is executed again unchanged (A drawn). At 1200 the
// second list copies half of the control mesh's positions to pool 3 +8192,
// recorded before the first list copies all of A's there (A drawn). At 1300
// the second list uploads other positions to pool 3 +12288, recorded before
// the first list copies A's there (A drawn). At 1400 pool 3 +16384 gets other
// positions; at 1450 a list of its own records an upload of A's there but is
// only executed at 1460, after the first list has copied pool 3 +16384 to
// pool 1 +262144 (A drawn). At 1600 a list of its own uploads A's positions
// from an upload buffer of its own to pool 3 +20480 (A hidden); at 1650 that
// upload buffer gets other positions, the first list uploads A's there and
// the list is executed again after it (A drawn). At 1690 pool 3 +24576 gets
// other positions; at 1700 the queue waits for a second queue before the
// first list, which uploads A's there, and the second queue copies them to
// pool 1 +327680 before it signals (A drawn: the copy runs first). At 1800
// the first list uploads A's to pool 3 +28672 and the queue signals, which
// the second queue waits for before it copies them to pool 1 +393216 (A
// hidden). At 1900 a list of its own records an upload of A's positions to
// pool 3 +32768, the first list then records an upload of other positions
// there, and the list of its own is executed before the first list draws A
// from there (A drawn). At 1950 the first list records an upload of A's
// positions to pool 3 +36864, a list of its own then records an upload of
// other positions there, and the first list draws A from there (A hidden);
// that list is executed last. The passes after the first draw over where A is
// looked at, so 1950 is told with passes=1: the second list cannot know which
// of the two uploads it reads. At 1980 a list of its own uploads A's
// positions to pool 3 +40960 and is executed at once, another list of its own
// records an upload of other positions there but is executed last, and the
// first list draws A from there in between (A hidden with passes=1).
static bool move_test;
// side: after the warmup the first list goes to a second direct queue,
// handed after a wait for a fence only the CPU signals (once the list was
// handed) and a signal the swap chain's queue waits for, as WWMI's second
// direct queue was seen to do. The mods' work for the list is on the swap
// chain's queue after that wait, and the picture has to be the one without
// side. Only the swap chain's queue may write its buffers, so the frame is
// drawn to side_target and copied to the swap chain's buffer by the second
// list.
static bool side_test;
static ID3D12Resource *side_target;
static ID3D12CommandQueue *side_queue;
static ID3D12Fence *side_fence;
static ID3D12Fence *side_cpu_fence;
static ID3D12Resource *race_uploads[4];
static ID3D12CommandAllocator *race_allocators[4];
static ID3D12GraphicsCommandList *race_lists[4];
static ID3D12Resource *again_upload;
static ID3D12CommandAllocator *again_allocator;
static ID3D12GraphicsCommandList *again_list;
static ID3D12CommandQueue *queue2;
static ID3D12Fence *queue2_fence;
static ID3D12CommandAllocator *queue2_allocators[2];
static ID3D12GraphicsCommandList *queue2_list;
static ID3D12Resource *late_upload;
static ID3D12CommandAllocator *late_allocator;
static ID3D12GraphicsCommandList *late_list;
static ID3D12Resource *move_pools[3];
static ID3D12CommandAllocator *move_allocator;
static ID3D12GraphicsCommandList *move_list;
// evict: the mesh buffers are evicted after every frame and made resident only
// right before the lists that draw them are executed, after an empty list, as
// an engine that manages residency does when it is over budget
static bool evict_test;
// evictstop=N: from frame N on the buffers are left as they are
static int evict_stop = -1;
static std::vector<ID3D12Pageable*> evicted_buffers;
static ID3D12GraphicsCommandList *empty_list;
// The meshes and textures of the test: see Mods/test.ini
static const UINT TEST_A = 30, TEST_B = 31, TEST_C = 32, TEST_CONTROL = 33, TEST_TEXTURE = 40, TEST_TEXTURE_B = 41;
// lowmip (with test): texture TEST_LOWMIP_FULL is twice the size of the others
// with a second mip level, and TEST_LOWMIP_COPY the size of the others with
// one level, filled by a copy of that second level, as texture streaming makes
// a texture without its top level. Mods/test.ini skips the draws with the
// first, and with match_lower_mip_textures those with the second.
static bool lowmip_test, bc5_fixture, bc_color_fixture, bc6h_fixture, refresh_fixture, overwrite_fixture, partial_fixture, copy_fixture, tiled_fixture, region_copy;
static bool split_fixture, placed_fixture, reserved_fixture, alias_fixture, unrelated_alias, late_top;
enum class TileTest { None, Stream, Copy, Alias, SharedHeap };
static TileTest tile_test;
static bool array_copy;
static ID3D12Resource *alias_pair[2];
static bool clamp_fixture, streamed_fixture, other_mip_fixture, rt_fixture, uav_fixture, uav_mip_fixture, between_draws_fixture;
static bool animated_rt;
static ID3D12Heap *fixture_heap;
static const UINT TEST_LOWMIP_FULL = 43, TEST_LOWMIP_COPY = 44;
// decay: the vertex and index buffers of the meshes are left in COPY_DEST
// after their upload, as a game that counts on D3D12 taking a buffer back to
// COMMON once its list is executed: the draws promote them from there, and
// the buffers written again later go from COMMON
static bool decay;
static constexpr UINT VIEW_COUNT = 8, VIEW_SPACING = 1024;
static bool ib_views, vb_views;
static BYTE test_vb[VERTICES * 12], test_other_vb[VERTICES * 12];
static UINT test_texels[TEXTURE_SIZE * TEXTURE_SIZE];
static const UINT RING_VBS = 30;
// table=N: SRVs in the table of the pixel shaders, all of them filled with
// textures for each draw
static UINT TABLE = 4;

static ID3D12Device *device;
static unsigned report_debug_errors()
{
	ID3D12InfoQueue *info = NULL;
	unsigned errors = 0;
	if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&info))))
		return 0;
	for (UINT64 n = 0; n < info->GetNumStoredMessages(); n++) {
		SIZE_T bytes = 0;
		if (FAILED(info->GetMessage(n, NULL, &bytes)))
			continue;
		std::vector<BYTE> storage(bytes);
		D3D12_MESSAGE *message = (D3D12_MESSAGE*)storage.data();
		if (SUCCEEDED(info->GetMessage(n, message, &bytes)) && message->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
			printf("D3D12 debug error: %s\n", message->pDescription);
			errors++;
		}
	}
	info->Release();
	return errors;
}
static ID3D12CommandQueue *queue;
static IDXGISwapChain3 *swap_chain;
static ID3D12Resource *back_buffers[BACK_BUFFERS];
static ID3D12Resource *game_uav_buffer;
static ID3D12DescriptorHeap *rtv_heap, *cpu_heap, *gpu_heap;
static UINT rtv_size, view_size;
static ID3D12RootSignature *root_signature;
static std::vector<ID3D12PipelineState *> pipelines(8);
static ID3D12Fence *fence;
static HANDLE fence_event;
static UINT64 fence_value;

struct Mesh {
	UINT first = 0, count = 36;
	ID3D12Resource *vb[3], *ib;
	D3D12_VERTEX_BUFFER_VIEW views[3];
	D3D12_INDEX_BUFFER_VIEW index_view;
	UINT texture;
};
static std::vector<Mesh> meshes;
// scene=file: a line a mesh, "hash first count": the part of a real mod. The
// mesh gets an index buffer (slot=vb0: positions) with that hash, as the
// shim computes it, and is drawn with that range of it.
struct ScenePart {
	uint32_t hash;
	UINT first, count;
	// appear=N: the mod the part is of; the parts of mod g are drawn from
	// frame warmup + g * N (warmup= is 300 by default) for N frames only
	int group;
};
static UINT appear_frames;
static int appear_cycles = 1, appear_groups = 1;
static int visible_group = -1;
static std::vector<ScenePart> scene_parts;
static bool scene_on_vb0;
static UINT scene_failures;
static ID3D12Resource *textures[TEXTURES];
static ID3D12Resource *dynamic_buffers[MAX_DYNAMIC_UPLOADS];
// video: a 1080p texture written whole every frame, as a game playing a video into it
static bool video;
static const UINT VIDEO_WIDTH = 1920, VIDEO_HEIGHT = 1080;
static ID3D12Resource *video_texture, *video_uploads[3];
static BYTE *video_data[3];
static UINT planes_every, streaming_every, streaming_count = 1;
static bool gpu_upload;
// upload-queue=copy: their copies on a copy queue the direct queue waits for
static bool copy_queue_uploads;
static ID3D12CommandQueue *copy_queue;
static ID3D12Fence *copy_fence;
static UINT64 copy_fence_value;
static ID3D12GraphicsCommandList *copy_list;
// Room for the new textures of a frame, set from planes and streaming
static UINT64 NEW_TEXTURE_UPLOAD_BYTES;
static UINT64 new_texture_count, new_texture_bytes, new_texture_ticks;
// buffers=N: a pool the new ranges are written to one after another, wrapping
// around, as a game streaming in meshes does. Big enough that a range is not
// written again within DX12_HOT_FRAMES at the default sizes, which the shim
// would take for dynamic.
static UINT buffers_every, buffer_count = 16, buffer_bytes = 256 << 10;
static const UINT64 BUFFER_POOL_BYTES = 256ull << 20;
static ID3D12Resource *buffer_pool;
static UINT64 buffer_pool_at, new_buffer_count, new_buffer_bytes, new_buffer_ticks;

struct Frame {
	ID3D12CommandAllocator *allocators[2];
	ID3D12Resource *ring;
	BYTE *ring_data;
	UINT64 fence;
	ID3D12Resource *new_texture_upload;
	BYTE *new_texture_data;
	ID3D12Resource *new_buffer_upload;
	BYTE *new_buffer_data;
	ID3D12CommandAllocator *copy_allocator;
	// One a list, as the passes may be recorded on two threads
	ID3D12CommandAllocator *bundle_allocators[2];
	// By pass and mesh
	std::vector<ID3D12GraphicsCommandList*> bundles;
};
static Frame frames[BACK_BUFFERS];
// The textures of planes and streaming by the frame they were made in, kept
// for NEW_TEXTURE_FRAMES so that a hash worked out some frames later still
// finds them
static std::deque<std::pair<UINT, ID3D12Resource*>> new_textures;
static const UINT NEW_TEXTURE_FRAMES = 30;
static UINT current_frame;
static ID3D12GraphicsCommandList *lists[2];
static const UINT64 RING_BYTES = 8 << 20;
static UINT GPU_HEAP_DESCRIPTORS = 65536;

static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
	if (message == WM_DESTROY) {
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(hwnd, message, wparam, lparam);
}

static ID3D12Resource* create_buffer(UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state)
{
	D3D12_HEAP_PROPERTIES heap = {};
	D3D12_RESOURCE_DESC desc = {};
	ID3D12Resource *resource;

	heap.Type = type;
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = bytes;
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, NULL, IID_PPV_ARGS(&resource)));
	return resource;
}

static void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource, D3D12_RESOURCE_STATES before,
	D3D12_RESOURCE_STATES after, UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
{
	D3D12_RESOURCE_BARRIER barrier = {};

	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = resource;
	barrier.Transition.Subresource = subresource;
	barrier.Transition.StateBefore = before;
	barrier.Transition.StateAfter = after;
	list->ResourceBarrier(1, &barrier);
}

// For planes and streaming: a texture made and filled whole from the frame's
// upload buffer at *at, never drawn with, its first bytes set to marker
static void upload_new_texture(ID3D12GraphicsCommandList *list, Frame *frame, UINT64 *at, UINT width, UINT height, DXGI_FORMAT format, UINT marker)
{
	D3D12_HEAP_PROPERTIES heap = {};
	D3D12_RESOURCE_DESC desc = {};
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
	D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
	UINT rows = 0;
	UINT64 row_bytes = 0, total = 0;
	ID3D12Resource *texture;
	LARGE_INTEGER t0, t1;

	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = width;
	desc.Height = height;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	// A copy queue takes a texture in COMMON, which it promotes to COPY_DEST
	CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			copy_queue_uploads ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&texture)));

	device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &row_bytes, &total);
	*at = (*at + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~(UINT64)(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
	if (*at + total > NEW_TEXTURE_UPLOAD_BYTES) {
		printf("FAILED: the new textures of a frame need more than %llu bytes of upload buffer\n", NEW_TEXTURE_UPLOAD_BYTES);
		ExitProcess(1);
	}
	footprint.Offset = *at;
	*(UINT*)(frame->new_texture_data + *at) = marker;

	dst.pResource = texture;
	dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	src.pResource = frame->new_texture_upload;
	src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	src.PlacedFootprint = footprint;
	QueryPerformanceCounter(&t0);
	list->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
	QueryPerformanceCounter(&t1);

	new_texture_ticks += t1.QuadPart - t0.QuadPart;
	new_texture_bytes += row_bytes * rows;
	new_texture_count++;
	*at += total;
	new_textures.push_back({ current_frame, texture });
}

// For buffers: the k-th new range of the frame, its first bytes set to the
// frame and k so that no two have the same contents
static void upload_new_buffer(ID3D12GraphicsCommandList *list, Frame *frame, UINT f, UINT k)
{
	UINT64 src = (UINT64)k * buffer_bytes;
	LARGE_INTEGER t0, t1;
	UINT marker[2] = { f, k };

	if (buffer_pool_at + buffer_bytes > BUFFER_POOL_BYTES)
		buffer_pool_at = 0;
	memcpy(frame->new_buffer_data + src, marker, sizeof(marker));
	QueryPerformanceCounter(&t0);
	list->CopyBufferRegion(buffer_pool, buffer_pool_at, frame->new_buffer_upload, src, buffer_bytes);
	QueryPerformanceCounter(&t1);

	new_buffer_ticks += t1.QuadPart - t0.QuadPart;
	new_buffer_bytes += buffer_bytes;
	new_buffer_count++;
	buffer_pool_at += (buffer_bytes + 255) & ~255ull;
}

// Starts count generated presents; finish_generated waits for them. Without
// generated_thread they are made here at once.
static void start_generated(UINT count)
{
	if (!count)
		return;
	if (!generated_thread) {
		for (UINT g = 0; g < count; g++)
			CHECK(swap_chain->Present(0, DXGI_PRESENT_ALLOW_TEARING));
		return;
	}
	if (!generated_go) {
		generated_go = CreateEventW(NULL, FALSE, FALSE, NULL);
		generated_done = CreateEventW(NULL, FALSE, FALSE, NULL);
		std::thread([] {
			for (;;) {
				WaitForSingleObject(generated_go, INFINITE);
				for (UINT g = 0; g < generated_count; g++)
					CHECK(swap_chain->Present(0, DXGI_PRESENT_ALLOW_TEARING));
				SetEvent(generated_done);
			}
		}).detach();
	}
	generated_count = count;
	generated_pending = true;
	SetEvent(generated_go);
}

static void finish_generated()
{
	if (generated_pending)
		WaitForSingleObject(generated_done, INFINITE);
	generated_pending = false;
}

static void wait_for(UINT64 value)
{
	if (fence->GetCompletedValue() >= value)
		return;
	CHECK(fence->SetEventOnCompletion(value, fence_event));
	WaitForSingleObject(fence_event, INFINITE);
}

static UINT64 signal()
{
	CHECK(queue->Signal(fence, ++fence_value));
	return fence_value;
}

static bool use_dxil;
static bool late_pipelines;
static bool recreate_pipelines;
static bool geometry;
static bool use_dxbc_51;
static bool strip_dxbc_reflection;
// Pixel shaders without SRVs, for testing added shader resources.
static bool no_srv;
static bool unset_srv_table;
static bool shared_srv;
static bool early_depth;
static bool material_uv, material_dynamic, material_repeat, material_scaled, material_guard, material_predicate, material_combined, material_prior, material_matrix, material_unnormalized, material_unit, material_limits, material_dither, material_offset;
static unsigned material_translation;
static unsigned material_product;
static unsigned material_transfer;
static int material_dot;
static int material_view;
static int material_outputs;
static bool material_mrt, material_integer, material_bias, material_direct, material_modulated, material_decode, material_decode_blue, material_normal, material_ambiguous;
static const char *material_pair;
// rootconst: the pixel shaders scale their colour by root constants (b1) set
// once a list, which the engine has to set again after switching the root
// signature for a draw of a mod
static UINT root_constants;
static bool root_signature_11;
static bool root_signature_12;
static bool root_signature_gap;
static bool direct_heap;
static bool bundle_state, bundle_draws, bundle_initial;
static bool root_uav;
static bool game_shader_uav;
static bool game_shader_uav_space1;
static bool game_converted_ps;
static const char *converted_ps_file;
static const char *convert_dxbc_path;
static const char *probe_shader;
static ID3D12RootSignature *probe_root;
static ID3D12PipelineState *probe_pipeline;
static ID3D12DescriptorHeap *probe_srvs, *probe_rtvs;
static ID3D12Resource *probe_cb;
static ID3D12Resource *probe_targets[4];

// SM 6.0 through dxcompiler.dll next to the exe, for the shim's DXIL paths
static ID3DBlob* compile_dxil(const char *source, const char *entry, const char *target, UINT variant)
{
	static IDxcCompiler3 *compiler;
	wchar_t wentry[32], wtarget[16], define[32];
	IDxcResult *result;
	IDxcBlob *object;
	ID3DBlob *code;
	HRESULT status;

	if (!compiler) {
		LoadLibraryA("dxil.dll");
		DxcCreateInstanceProc create = (DxcCreateInstanceProc)GetProcAddress(LoadLibraryA("dxcompiler.dll"), "DxcCreateInstance");
		if (!create || FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) {
			printf("dxcompiler.dll missing\n");
			ExitProcess(1);
		}
	}
	swprintf_s(wentry, L"%S", entry);
	swprintf_s(wtarget, L"%.3S6_0", target);
	swprintf_s(define, L"VARIANT=%u", variant);
	const wchar_t *args[] = { L"-E", wentry, L"-T", wtarget, L"-D", define, L"-D", root_constants ? L"ROOTCONST=1" : L"ROOTCONST=0", L"-D", no_srv ? L"NOSRV=1" : L"NOSRV=0", L"-D", early_depth ? L"EARLY_DEPTH=1" : L"EARLY_DEPTH=0", L"-D", game_shader_uav ? L"GAME_UAV=1" : L"GAME_UAV=0", L"-D", game_shader_uav_space1 ? L"GAME_UAV_SPACE1=1" : L"GAME_UAV_SPACE1=0" };
	DxcBuffer buffer = { source, strlen(source), DXC_CP_UTF8 };
	CHECK(compiler->Compile(&buffer, args, ARRAYSIZE(args), NULL, IID_PPV_ARGS(&result)));
	result->GetStatus(&status);
	if (FAILED(status)) {
		IDxcBlobUtf8 *errors = NULL;
		result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), NULL);
		printf("shader: %s\n", errors ? errors->GetStringPointer() : "?");
		ExitProcess(1);
	}
	CHECK(result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&object), NULL));
	CHECK(D3DCreateBlob(object->GetBufferSize(), &code));
	memcpy(code->GetBufferPointer(), object->GetBufferPointer(), object->GetBufferSize());
	object->Release();
	result->Release();
	return code;
}

static ID3DBlob* compile(const char *source, const char *entry, const char *target, UINT variant)
{
	if (use_dxil)
		return compile_dxil(source, entry, target, variant);
	char value[16];
	D3D_SHADER_MACRO macros[5] = { { "VARIANT", value }, { "ROOTCONST", root_constants ? "1" : "0" }, { "NOSRV", no_srv ? "1" : "0" }, { "EARLY_DEPTH", early_depth ? "1" : "0" }, { NULL, NULL } };
	ID3DBlob *code = NULL, *errors = NULL;

	sprintf_s(value, "%u", variant);
	if (FAILED(D3DCompile(source, strlen(source), NULL, macros, NULL, entry, target, 0, 0, &code, &errors))) {
		printf("shader: %s\n", errors ? (const char*)errors->GetBufferPointer() : "?");
		ExitProcess(1);
	}
	return code;
}

static void dump_sampler_dxil()
{
	const char *source = "Texture2D<float4> tex : register(t0); SamplerState s : register(s15); float4 ps(float4 p : SV_Position) : SV_Target { return tex.Sample(s, p.xy); }";
	ID3DBlob *code = compile_dxil(source, "ps", "ps_5_0", 0);
	DxcCreateInstanceProc create = (DxcCreateInstanceProc)GetProcAddress(GetModuleHandleW(L"dxcompiler.dll"), "DxcCreateInstance");
	IDxcCompiler3 *compiler = NULL;
	IDxcResult *result = NULL;
	IDxcBlobUtf8 *output = NULL;
	DxcBuffer buffer = { code->GetBufferPointer(), code->GetBufferSize(), 0 };
	CHECK(create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)));
	CHECK(compiler->Disassemble(&buffer, IID_PPV_ARGS(&result)));
	CHECK(result->GetOutput(DXC_OUT_DISASSEMBLY, IID_PPV_ARGS(&output), NULL));
	printf("%.*s", (int)output->GetStringLength(), output->GetStringPointer());
	output->Release();
	result->Release();
	compiler->Release();
	code->Release();
}

static const char shader_source[] =
	"cbuffer Draw : register(b0) { float4 placement; float4 tint;\n"
	"#if defined(MATERIAL_DOT) || defined(MATERIAL_PRODUCT) || defined(PAIR_DISTINCT)\n"
	"    float4 rows[8];\n"
	"#elif defined(MATERIAL_MATRIX) || defined(MATERIAL_TRANSLATION)\n"
	"    float4 rows[3];\n"
	"#endif\n"
	"};\n"
	"#if MATERIAL_DOT == 3\n"
	"Texture1D<float4> parameters : register(t3);\n"
	"#endif\n"
	"Texture2D tex0 : register(t0);\n"
	"Texture2D tex1 : register(t1);\n"
	"#ifdef SHARED_SRV\n"
	"Texture2D vertex_texture : register(t2);\n"
	"#endif\n"
	"#if GAME_UAV\n"
	"#if GAME_UAV_SPACE1\n"
	"RWBuffer<uint> game_values : register(u4, space1);\n"
	"#else\n"
	"RWBuffer<uint> game_values : register(u4);\n"
	"#endif\n"
	"#endif\n"
	"SamplerState smp : register(s0);\n"
	"#if defined(MATERIAL_REORDERED) || defined(MATERIAL_VIEW)\n"
	"struct VSOut { float4 extra[2] : TEXCOORD1; float2 uv : TEXCOORD0; float4 pos : SV_Position; float4 color : COLOR0; };\n"
	"#elif defined(MATERIAL_MRT) || defined(MATERIAL_INTEGER)\n"
	"struct VSOut { float2 uv : TEXCOORD0; float4 pos : SV_Position; float4 color : COLOR0; };\n"
	"#else\n"
	"struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 color : COLOR0; };\n"
	"#endif\n"
	"VSOut vs(float3 pos : POSITION, float2 uv : TEXCOORD0, float4 color : COLOR0) {\n"
	"	VSOut o;\n"
	"#if defined(MATERIAL_REORDERED) || defined(MATERIAL_VIEW)\n"
	"	o.extra[0] = color; o.extra[1] = pos.xyzz;\n"
	"#endif\n"
	"	o.pos = float4(pos.xy * placement.zw + placement.xy, pos.z, 1 + VARIANT * 0.0);\n"
	"#ifdef SHARED_SRV\n"
	"	o.pos.x += 4 * (1 - vertex_texture.Load(int3(0, 0, 0)).a);\n"
	"#endif\n"
	"#ifdef MATERIAL_DOT\n"
	"#if MATERIAL_DOT == 3\n"
	"	o.pos.y += parameters.Load(int2(169, 0)).y;\n"
	"#endif\n"
	"	float4 second = rows[1];\n"
	"	[branch] if (o.pos.x > second.y + 2) o.pos.y += rows[4].x;\n"
	"	precise float4 world = float4(dot(rows[0], o.pos), dot(second, o.pos), dot(rows[2], o.pos), dot(rows[3], o.pos));\n"
	"	float3 weights = float3(rows[5].w, rows[6].w, rows[7].w);\n"
	"	o.pos = float4(world.x, dot(weights, MATERIAL_DOT == 2 ? world.zyx : world.xyz), world.z, world.w + 1);\n"
	"#elif defined(MATERIAL_PRODUCT)\n"
	"	precise float4 world = float4(dot(rows[0], o.pos), dot(rows[1], o.pos), dot(rows[2], o.pos), dot(rows[3], o.pos));\n"
	"	precise float4 product = rows[1] * world.y;\n"
	"	product = mad(rows[0], world.xxxx, product);\n"
	"	product = mad(rows[2], world.zzzz, product);\n"
	"	product = mad(rows[3], world.wwww, product);\n"
	"	product.y += product.z - o.pos.z;\n"
	"	o.pos = float4(product.xyz, product.w + 1);\n"
	"#elif defined(MATERIAL_TRANSLATION)\n"
	"	precise float4 local = o.pos * tint;\n"
	"	precise float4 world = local + rows[0];\n"
	"	precise float4 result = world.y * rows[1] + float4(world.x, local.y * 0.5, world.zw);\n"
	"#if MATERIAL_TRANSLATION > 1\n"
	"	precise float4 local2 = MATERIAL_TRANSLATION == 2 ? result * tint : o.pos * tint.wzyx;\n"
	"	precise float4 world2 = local2 + rows[0];\n"
	"	precise float4 result2 = world2.y * rows[1] + float4(world2.x, local2.y * 0.5, world2.zw);\n"
	"	o.pos = (result + result2) * 0.5;\n"
	"#else\n"
	"	o.pos = result;\n"
	"#endif\n"
	"#endif\n"
	"	o.uv = uv; o.color = color; return o;\n"
	"}\n"
	"#if ROOTCONST\n"
	"cbuffer Extra : register(b1) { float4 scale; };\n"
	"#else\n"
	"static const float4 scale = 1;\n"
	"#endif\n"
	"#if EARLY_DEPTH\n"
	"[earlydepthstencil]\n"
	"#endif\n"
	"#ifdef MATERIAL_REORDERED\n"
	"void ps(VSOut i, out float4 third : SV_Target3, out float4 first : SV_Target0) {\n"
	"    third = i.extra[0] + i.extra[1]; first = tex0.Sample(smp, i.uv);\n"
	"#else\n"
	"#ifdef MATERIAL_INTEGER\n"
	"float4 ps(VSOut i, out uint4 second : SV_Target1) : SV_Target0 {\n"
	"    second = uint4(11, 22, 33, 44);\n"
	"#elif defined(MATERIAL_AMBIGUOUS)\n"
	"float4 ps(VSOut i, out float4 second : SV_Target1, out float4 third : SV_Target2) : SV_Target0 {\n"
	"    second = float4(normalize(float3(i.uv, 4.0)) * 0.5 + 0.5, 1);\n"
	"    third = float4(normalize(float3(i.color.xy, 2.0)) * 0.5 + 0.5, 1);\n"
	"#elif defined(MATERIAL_VIEW)\n"
	"float4 ps(VSOut i, out float4 second : SV_Target1) : SV_Target0 {\n"
	"    float3 n = normalize(float3(i.uv * 0.01, tex0.Sample(smp, i.uv).z + 3));\n"
	"    second = float4(n * 0.5 + 0.5, 1);\n"
	"#elif defined(MATERIAL_NORMAL)\n"
	"float4 ps(VSOut i, out float4 second : SV_Target1) : SV_Target0 {\n"
	"    second = float4(normalize(float3(i.uv, 4.0)) * 0.5 + 0.5, 1);\n"
	"#elif defined(MATERIAL_MRT)\n"
	"float4 ps(VSOut i, out float4 second : SV_Target1) : SV_Target0 {\n"
	"    second = float4(1, 0, 0, 1);\n"
	"#else\n"
	"float4 ps(VSOut i) : SV_Target0 {\n"
	"#endif\n"
	"#ifdef MATERIAL_UV\n"
	"    float2 delta = i.uv.yx + float2(0.125, 0.25);\n"
	"    float scaleUV = saturate(i.uv.x + 0.125);\n"
	"    return tex0.Sample(smp, i.uv - delta * scaleUV);\n"
	"#elif defined(MATERIAL_DECODE)\n"
	"    float4 n = tex0.Sample(smp, i.uv);\n"
	"    float2 xy = float2(n.r * n[MATERIAL_DECODE], n.g) * 2 - 1;\n"
	"    return float4(xy, sqrt(1 - min(dot(xy, xy), 1)), 1);\n"
	"#elif defined(MATERIAL_VIEW)\n"
	"    float3 delta = tint.xyz - float3(i.extra[0].w, i.extra[1].w, i.color.w);\n"
	"    float3 v = MATERIAL_VIEW == 2 ? 0 : normalize(delta);\n"
	"    float dist = length(MATERIAL_VIEW == 1 ? delta : tint.xyz - i.color.xyz);\n"
	"    return float4(v.x - 8, dist + 8, 0, 1);\n"
	"#elif defined(MATERIAL_OFFSET)\n"
	"    float4 c = tex0.Sample(smp, i.uv);\n"
	"    if ((c.b > 0.5) & (c.g < 0.5)) discard;\n"
	"    if (mad(c.r, c.a, -1.5) < 0) discard;\n"
	"    return float4(asuint(c.b) & 1, 1, 0, 1);\n"
	"#elif defined(MATERIAL_DITHER)\n"
	"    static const float thresholds[] = { 0.125, 0.625, 0.875, 0.375 };\n"
	"    float opacity = rows[0].x * rows[0].y;\n"
	"    if (opacity < 0.875) {\n"
	"        uint2 p = uint2(i.pos.xy);\n"
	"        if (opacity - thresholds[((p.x << 1) & 2) | (p.y & 1)] < 0) discard;\n"
	"    }\n"
	"    [branch] if (rows[1].x < 0.5) {\n"
	"        float4 a = tex0.SampleBias(smp, i.uv.xy, 1);\n"
	"        float4 b = tex0.SampleBias(smp, i.uv.yx, 1);\n"
	"        if (a.r < b.g) discard;\n"
	"    }\n"
	"    return float4(0, 1, 0, 1);\n"
	"#elif defined(MATERIAL_LIMITS)\n"
	"    float a = min(rows[1].x, rows[0].x);\n"
	"    float b = min(rows[2].x, rows[0].y);\n"
	"    if (a != b) discard;\n"
	"    return float4(a * b, 1 - a * b, 0, 1);\n"
	"#elif defined(MATERIAL_OUTPUTS)\n"
	"    float3 n = normalize(float3(i.uv * 0.01, tex0.Sample(smp, i.uv).z + 3));\n"
	"#if MATERIAL_OUTPUTS > 1\n"
	"    float3 v = normalize(float3(i.color.xy + 2, i.uv.x * 0.01));\n"
	"    [branch] if (i.uv.y < 0.5) second.xyz = n * 0.5 + 0.5;\n"
	"    else second.xyz = MATERIAL_OUTPUTS == 3 ? v * 0.5 + 0.5 : float3(n.xy / (abs(n.x) + abs(n.y) + abs(n.z)) * 0.5 + 0.5, 1);\n"
	"    return float4(dot(n, v) + rows[1].x - 8, 1, 0, 1);\n"
	"#else\n"
	"    return float4(dot(n, float3(rows[0].x, rows[1].x, rows[2].x)) - 8, 1, 0, 1);\n"
	"#endif\n"
	"#elif defined(MATERIAL_UNIT)\n"
	"    float3 v = float3(i.uv * 0.01, tex0.Sample(smp, i.uv).z + 3);\n"
	"    float d = dot(v, v);\n"
	"    float scale = rsqrt(max(d, 0.125));\n"
	"    float3 n = v * scale;\n"
	"    float3 w = float3(i.uv * 0.01 + 2, i.uv.y * 0.01);\n"
	"    float q = dot(w, w);\n"
	"    float s = rsqrt(max(q, 0.5));\n"
	"    float other = dot(w * s, float3(rows[0].y, rows[1].y, rows[2].y)) - q * s;\n"
	"    return float4(dot(n, float3(rows[0].x, rows[1].x, rows[2].x)) - 8, d * scale + 8, other - 16, 1);\n"
	"#elif defined(MATERIAL_MATRIX)\n"
	"    float3 n = float3(i.uv * 0.01, tex0.Sample(smp, i.uv).z + 3);\n"
	"#if MATERIAL_MATRIX == 1\n"
	"    n = normalize(n);\n"
	"#endif\n"
	"    [branch] if (n.z < 0) return float4(n, 1);\n"
	"    float2 view = n.y * rows[1].xy;\n"
	"    view = mad(n.x, rows[0].xy, view);\n"
	"    view = mad(n.z, rows[2].xy, view);\n"
	"    float2 other = n.y * rows[0].xy;\n"
	"    other = mad(n.x, tint.xy, other);\n"
	"    other = mad(n.z, rows[1].xy, other);\n"
	"    return float4(view.x - 8, view.y + 8, other.x + other.y - 16, 1);\n"
	"#elif defined(MATERIAL_PRIOR)\n"
	"    float4 c = tex0.Sample(smp, i.uv);\n"
	"    precise float shifted = min(min(c.g, 1.0), c.r) - 0.333;\n"
	"    float q = shifted >= 0.000667 ? 1.0 : 0.0;\n"
	"    return float4(q, 1 - q, 0, 1);\n"
	"#elif defined(MATERIAL_COMBINED)\n"
	"    float4 c = tex0.Sample(smp, i.uv);\n"
	"    float a = min(c.r, c.g);\n"
	"    precise float shifted = a - 0.333;\n"
	"    float q = ((shifted >= 0.001) & (c.a > 0.5)) ? 1 : 0;\n"
	"    precise float clipValue = min(min(c.b, 1.0), tint.y) - 0.333;\n"
	"    if (clipValue < 0.0) discard;\n"
	"    return float4(q, 1 - q, 0, 1);\n"
	"#elif defined(MATERIAL_PREDICATE)\n"
	"    float4 c = tex0.Sample(smp, i.uv);\n"
	"    if (tint.y >= 0.5) discard;\n"
	"    if (c.b > 0.5) discard;\n"
	"    return c;\n"
	"#elif defined(MATERIAL_GUARD)\n"
	"    float4 c = tex0.Sample(smp, i.uv);\n"
	"    if (c.b > 0.5) discard;\n"
	"    float a = min(c.r, c.g);\n"
	"    precise float shifted = a - 0.333;\n"
	"    float q = ((shifted >= 0.001) & (c.a > 0.5)) ? 1 : 0;\n"
	"    return float4(q, 1 - q, 0, 1);\n"
	"#elif defined(MATERIAL_REPEAT)\n"
	"    float bias = placement.x + tint.x;\n"
	"    return tex0.SampleBias(smp, i.color.zy, bias) * 0.25 + tex0.SampleBias(smp, i.color.xy, bias) * 0.75;\n"
	"#elif defined(MATERIAL_DYNAMIC) || defined(MATERIAL_SCALED)\n"
	"    float bias = placement.x + tint.x;\n"
	"    float2 a = placement.y > 0 ? i.color.zw : i.color.xy;\n"
	"#ifdef MATERIAL_SCALED\n"
	"    float2 b = i.color.xy * tint.z;\n"
	"#else\n"
	"    float2 b = tint.y > 0 ? i.color.zw : i.color.xy;\n"
	"#endif\n"
	"    return tex0.SampleBias(smp, a, bias) * 0.25 + tex1.SampleBias(smp, b, bias) * 0.75;\n"
	"#elif defined(PAIR_HIDDEN)\n"
	"    return tex0.Sample(smp, i.uv) * 0.125 + tex0.SampleLevel(smp, float2(0.25, 0.25), 0) * 0.125 + tex1.Sample(smp, i.uv) * 0.75;\n"
	"#elif defined(PAIR_SAME) || defined(PAIR_DISTINCT)\n"
	"    float first = placement.x + tint.x;\n"
	"#ifdef PAIR_DISTINCT\n"
	"    float second = placement.x + rows[0].x;\n"
	"#else\n"
	"    float second = tint.x + placement.x;\n"
	"#endif\n"
	"    return tex0.SampleBias(smp, i.uv, first) * 0.25 + tex1.SampleBias(smp, i.uv, second) * 0.75;\n"
	"#elif defined(MATERIAL_PAIR)\n"
	"    return tex0.Sample(smp, i.uv) * 0.25 + tex1.Sample(smp, i.uv) * 0.75;\n"
	"#elif defined(MATERIAL_MODULATED)\n"
	"    return tex0.Sample(smp, i.uv) * 0.25;\n"
	"#elif defined(MATERIAL_DIRECT)\n"
	"    return tex0.Sample(smp, i.uv);\n"
	"#endif\n"
	"#ifdef MATERIAL_BIAS\n"
	"    float4 a=tex0.SampleBias(smp,i.uv,-1), b=tex0.SampleBias(smp,i.uv,1);\n"
	"    if(a.r+b.b>1.25) discard;\n"
	"    return (a+b+tex0.SampleLevel(smp,i.uv+a.xy,0))/3;\n"
	"#endif\n"
	"#if GAME_UAV\n"
	"    if (game_values[0] == 0) discard;\n"
	"#endif\n"
	"#if NOSRV\n"
	"	return i.color * tint * scale * (1 + VARIANT * 0.01);\n"
	"#else\n"
	"	return (tex0.Sample(smp, i.uv) * 0.5 + tex1.Sample(smp, i.uv) * 0.5) * i.color * tint * scale * (1 + VARIANT * 0.01);\n"
	"#endif\n"
	"#endif\n"
	"}\n";

struct __declspec(uuid("5F956ED5-78D1-4B15-8247-F7187614A041")) ProbeDxbcConverter : IUnknown {
	virtual HRESULT STDMETHODCALLTYPE Convert(const void *, UINT32, LPCWSTR, void **, UINT32 *, LPWSTR *) = 0;
};

static ID3DBlob *convert_dxbc(ID3DBlob *dxbc)
{
	const CLSID clsid = { 0x4900391e, 0xb752, 0x4edd, { 0xa8, 0x85, 0x6f, 0xb7, 0x6e, 0x25, 0xad, 0xdb } };
	HMODULE module = LoadLibraryExW(L"dxilconv.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	DxcCreateInstanceProc create = module ? (DxcCreateInstanceProc)GetProcAddress(module, "DxcCreateInstance") : NULL;
	if (!create) { printf("DXBC converter unavailable\n"); ExitProcess(1); }
	ProbeDxbcConverter *converter = NULL;
	CHECK(create(clsid, __uuidof(ProbeDxbcConverter), (void**)&converter));
	void *dxil = NULL;
	UINT32 size = 0;
	LPWSTR diagnostics = NULL;
	HRESULT hr = converter->Convert(dxbc->GetBufferPointer(), (UINT32)dxbc->GetBufferSize(), NULL, &dxil, &size, &diagnostics);
	if (diagnostics) { wprintf(L"%ls\n", diagnostics); CoTaskMemFree(diagnostics); }
	CHECK(hr);
	if (!dxil || size < 32 || memcmp(dxil, "DXBC", 4)) { printf("invalid converted shader\n"); ExitProcess(1); }
	ID3DBlob *converted = NULL;
	CHECK(D3DCreateBlob(size, &converted));
	memcpy(converted->GetBufferPointer(), dxil, size);
	CoTaskMemFree(dxil);
	converter->Release();
	FreeLibrary(module);
	return converted;
}

static void probe_dxbc_conversion()
{
	ID3DBlob *dxbc = compile(shader_source, "ps", "ps_5_0", 0);
	FILE *original = fopen("probe-dxbc.bin", "wb");
	if (!original || fwrite(dxbc->GetBufferPointer(), 1, dxbc->GetBufferSize(), original) != dxbc->GetBufferSize()) ExitProcess(1);
	fclose(original);
	ID3DBlob *assembly = NULL;
	CHECK(D3DDisassemble(dxbc->GetBufferPointer(), dxbc->GetBufferSize(), 0, NULL, &assembly));
	FILE *text = fopen("probe-dxbc.txt", "wb");
	if (!text || fwrite(assembly->GetBufferPointer(), 1, assembly->GetBufferSize(), text) != assembly->GetBufferSize()) ExitProcess(1);
	fclose(text);
	assembly->Release();
	ID3DBlob *dxil = convert_dxbc(dxbc);
	const BYTE *bytes = (const BYTE*)dxil->GetBufferPointer();
	UINT32 size = (UINT32)dxil->GetBufferSize();
	UINT32 parts = *(const UINT32*)(bytes + 28);
	bool found = false;
	if (parts <= (size - 32) / 4) {
		for (UINT32 i = 0; i < parts; i++) {
			UINT32 offset = *(const UINT32*)(bytes + 32 + i * 4);
			if (offset <= size - 4 && !memcmp(bytes + offset, "DXIL", 4))
				found = true;
		}
	}
	if (!found) { printf("converted container has no DXIL part\n"); ExitProcess(1); }
	printf("DXBC converted to DXIL container (%u bytes)\n", size);
	dxil->Release();
	dxbc->Release();
}

static void convert_dxbc_file_to_dxil(const char *path)
{
	FILE *input = fopen(path, "rb");
	if (!input) { printf("could not open %s\n", path); ExitProcess(1); }
	fseek(input, 0, SEEK_END);
	long size = ftell(input);
	rewind(input);
	if (size <= 0) ExitProcess(1);
	ID3DBlob *dxbc = NULL;
	CHECK(D3DCreateBlob(size, &dxbc));
	if (fread(dxbc->GetBufferPointer(), 1, size, input) != (size_t)size) ExitProcess(1);
	fclose(input);
	ID3DBlob *dxil = convert_dxbc(dxbc);
	FILE *output = fopen("converted.dxil", "wb");
	if (!output || fwrite(dxil->GetBufferPointer(), 1, dxil->GetBufferSize(), output) != dxil->GetBufferSize()) ExitProcess(1);
	fclose(output);
	printf("converted %s to converted.dxil (%Iu bytes)\n", path, dxil->GetBufferSize());
	dxil->Release();
	dxbc->Release();
}

// Register a captured pixel shader with a compatible test pipeline. It is
// never drawn; presents let the shim process it through its normal registry.
static void register_probe_shader()
{
	static const char vs_source[] =
		"struct O { float4 a:TEXCOORD0; float4 b:TEXCOORD1;"
		"float3 c:TEXCOORD2; float f:TEXCOORD5; float3 d:TEXCOORD3; float3 e:TEXCOORD4;"
		"float4 g:TEXCOORD6; float4 h:TEXCOORD7; float3 i:TEXCOORD8; float4 p:SV_Position; };"
		"O vs(uint id:SV_VertexID) { O o; float v=(float)id;"
		"o.p=float4(id==1?3:-1,id==2?3:-1,0.5,1); o.a=v; o.b=v;"
		"o.c=v; o.d=v; o.e=v; o.f=v; o.g=v; o.h=v; o.i=v; return o; }";
	FILE *input = fopen(probe_shader, "rb");
	if (!input) { printf("could not open probe shader %s\n", probe_shader); ExitProcess(1); }
	fseek(input, 0, SEEK_END);
	long size = ftell(input);
	if (size <= 0) { fclose(input); ExitProcess(1); }
	rewind(input);
	std::vector<char> bytes(size);
	if (fread(bytes.data(), 1, bytes.size(), input) != bytes.size()) { fclose(input); ExitProcess(1); }
	fclose(input);
	D3D12_DESCRIPTOR_RANGE range = {};
	range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	range.NumDescriptors = 16;
	D3D12_ROOT_PARAMETER params[4] = {};
	for (UINT i = 0; i < 3; i++) {
		params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		params[i].Descriptor.ShaderRegister = i;
		params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	}
	params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[3].DescriptorTable = { 1, &range };
	params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	D3D12_STATIC_SAMPLER_DESC samplers[4] = {};
	for (UINT i = 0; i < 4; i++) {
		samplers[i].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		samplers[i].AddressU = samplers[i].AddressV = samplers[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		samplers[i].ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
		samplers[i].ShaderRegister = i;
		samplers[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	}
	D3D12_ROOT_SIGNATURE_DESC root = { 4, params, 4, samplers, D3D12_ROOT_SIGNATURE_FLAG_NONE };
	ID3DBlob *serialized = NULL, *errors = NULL;
	CHECK(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors));
	CHECK(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&probe_root)));
	serialized->Release();
	ID3DBlob *vs = compile_dxil(vs_source, "vs", "vs_5_0", 0);
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
	desc.pRootSignature = probe_root;
	desc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
	desc.PS = { bytes.data(), bytes.size() };
	for (auto &target : desc.BlendState.RenderTarget) target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	desc.SampleMask = ~0u;
	desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	desc.RasterizerState.DepthClipEnable = TRUE;
	desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	desc.NumRenderTargets = 4;
	desc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
	desc.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	desc.RTVFormats[2] = desc.RTVFormats[3] = DXGI_FORMAT_R10G10B10A2_UNORM;
	desc.SampleDesc.Count = 1;
	CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&probe_pipeline)));
	vs->Release();
	D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {};
	heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heap_desc.NumDescriptors = 16;
	heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&probe_srvs)));
	heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	heap_desc.NumDescriptors = 4;
	heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
	CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&probe_rtvs)));
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC resource = {};
	resource.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	resource.Width = resource.Height = 32;
	resource.DepthOrArraySize = resource.MipLevels = 1;
	resource.SampleDesc.Count = 1;
	resource.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	D3D12_CPU_DESCRIPTOR_HANDLE rtv = probe_rtvs->GetCPUDescriptorHandleForHeapStart();
	UINT rtv_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	for (UINT i = 0; i < 4; i++) {
		resource.Format = desc.RTVFormats[i];
		CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &resource, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, IID_PPV_ARGS(&probe_targets[i])));
		device->CreateRenderTargetView(probe_targets[i], NULL, rtv);
		rtv.ptr += rtv_stride;
	}
	D3D12_CPU_DESCRIPTOR_HANDLE srv = probe_srvs->GetCPUDescriptorHandleForHeapStart();
	UINT srv_stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	for (UINT i = 0; i < 16; i++) {
		if (i == 1) {
			D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			view.Buffer.NumElements = 256;
			view.Buffer.StructureByteStride = 128;
			device->CreateShaderResourceView(NULL, &view, srv);
		} else {
			D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			view.Texture2D.MipLevels = 1;
			device->CreateShaderResourceView(NULL, &view, srv);
		}
		srv.ptr += srv_stride;
	}
	probe_cb = create_buffer(3 * 4096, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
	void *mapped = NULL;
	CHECK(probe_cb->Map(0, NULL, &mapped));
	memset(mapped, 0, 3 * 4096);
	probe_cb->Unmap(0, NULL);
	printf("registered captured shader %s\n", probe_shader);
}

static void draw_probe_shader(ID3D12GraphicsCommandList *list)
{
	D3D12_VIEWPORT viewport = { 0, 0, 32, 32, 0, 1 };
	D3D12_RECT scissor = { 0, 0, 32, 32 };
	D3D12_CPU_DESCRIPTOR_HANDLE rtv = probe_rtvs->GetCPUDescriptorHandleForHeapStart();
	D3D12_CPU_DESCRIPTOR_HANDLE clear_rtv = rtv;
	const float clear[4] = {};
	UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	for (UINT i = 0; i < 4; i++) {
		list->ClearRenderTargetView(clear_rtv, clear, 0, NULL);
		clear_rtv.ptr += stride;
	}
	list->SetDescriptorHeaps(1, &probe_srvs);
	list->SetGraphicsRootSignature(probe_root);
	list->SetPipelineState(probe_pipeline);
	for (UINT i = 0; i < 3; i++)
		list->SetGraphicsRootConstantBufferView(i, probe_cb->GetGPUVirtualAddress() + i * 4096);
	list->SetGraphicsRootDescriptorTable(3, probe_srvs->GetGPUDescriptorHandleForHeapStart());
	list->OMSetRenderTargets(4, &rtv, TRUE, NULL);
	list->RSSetViewports(1, &viewport);
	list->RSSetScissorRects(1, &scissor);
	list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	list->DrawInstanced(3, 1, 0, 0);
}

// stream: the game's pipelines are made from a pipeline state stream laid out
// the way Unreal Engine 4 lays out its own, with subobjects whose values are
// not pointer aligned (blend, depth/stencil, sample mask) followed by others
static bool stream_pipelines;
static bool red_only;
static bool layers;
static bool layer_stencil;
static bool layer_render_pass;
static bool layer_delay;
static bool layer_late_wait;
static DXGI_FORMAT layer_depth = DXGI_FORMAT_D32_FLOAT;

// Two overlapping surfaces, a half-screen occluder and a strip drawn after the capture.
static const char layer_shader[] = R"(
float4 vs(uint id : SV_VertexID) : SV_Position {
    float x = id & 1 ? 1 : -1;
    float y = id & 2 ? 1 : -1;
    uint quad = id / 4;
    if (quad == 2) x = x * 0.5 - 0.5;
    if (quad == 3) x = x * 0.125 + 0.875;
    return float4(x, y, quad == 0 ? 0.75 : quad == 1 ? 0.25 : quad == 2 ? 0.5 : 1, 1);
}
float4 ps(float4 p : SV_Position, out float4 second : SV_Target1) : SV_Target0 {
    second = float4(0, 1 - p.z, 0, 1);
    return float4(p.z, 0, p.z == 0.5, 1);
}
)";

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, class T>
struct alignas(void*) StreamPart {
	D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
	T value = {};
};

static void create_game_pipeline(const D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc, ID3D12PipelineState **pipeline)
{
	struct {
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root_signature;
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT, D3D12_INPUT_LAYOUT_DESC> input_layout;
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topology;
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE> vs;
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS, D3D12_SHADER_BYTECODE> gs;
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, D3D12_DEPTH_STENCIL_DESC1> depth_stencil;
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> depth_stencil_format;
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> rasterizer;
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> render_targets;
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> sample_desc;
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> sample_mask;
		StreamPart<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK, UINT> node_mask;
	} stream;
	ID3D12Device2 *device2;

	if (!stream_pipelines) {
		CHECK(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pipeline)));
		return;
	}
	stream.root_signature.value = desc.pRootSignature;
	stream.input_layout.value = desc.InputLayout;
	stream.topology.value = desc.PrimitiveTopologyType;
	stream.vs.value = desc.VS;
	stream.ps.value = desc.PS;
	stream.gs.value = desc.GS;
	stream.blend.value = desc.BlendState;
	memcpy(&stream.depth_stencil.value, &desc.DepthStencilState, sizeof(desc.DepthStencilState));
	stream.depth_stencil.value.DepthBoundsTestEnable = layer_render_pass;
	stream.depth_stencil_format.value = desc.DSVFormat;
	stream.rasterizer.value = desc.RasterizerState;
	stream.render_targets.value.NumRenderTargets = desc.NumRenderTargets;
	memcpy(stream.render_targets.value.RTFormats, desc.RTVFormats, sizeof(desc.RTVFormats));
	stream.sample_desc.value = desc.SampleDesc;
	stream.sample_mask.value = desc.SampleMask;
	stream.node_mask.value = desc.NodeMask;
	D3D12_PIPELINE_STATE_STREAM_DESC stream_desc = { sizeof(stream), &stream };
	CHECK(device->QueryInterface(IID_PPV_ARGS(&device2)));
	CHECK(device2->CreatePipelineState(&stream_desc, IID_PPV_ARGS(pipeline)));
	device2->Release();
}

static void create_pipelines()
{
	D3D12_DESCRIPTOR_RANGE ranges[2] = {};
	D3D12_DESCRIPTOR_RANGE &range = ranges[0];
	D3D12_ROOT_PARAMETER parameters[3] = {};
	D3D12_STATIC_SAMPLER_DESC sampler = {};
	D3D12_ROOT_SIGNATURE_DESC signature = {};
	ID3DBlob *blob = NULL, *errors = NULL;
	UINT i;

	parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	range.NumDescriptors = TABLE;
	parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	parameters[1].DescriptorTable.NumDescriptorRanges = root_uav ? 2 : 1;
	parameters[1].DescriptorTable.pDescriptorRanges = ranges;
	parameters[1].ShaderVisibility = material_dot == 3 || shared_srv ? D3D12_SHADER_VISIBILITY_ALL : D3D12_SHADER_VISIBILITY_PIXEL;
	if (root_uav) {
		ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[1].NumDescriptors = 1;
		ranges[1].BaseShaderRegister = 4;
		ranges[1].RegisterSpace = game_shader_uav_space1 ? 1 : 0;
		ranges[1].OffsetInDescriptorsFromTableStart = TABLE;
	}
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	sampler.MaxLOD = D3D12_FLOAT32_MAX;
	sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	parameters[2].Constants.ShaderRegister = 1;
	parameters[2].Constants.Num32BitValues = material_transfer ? 16 : root_constants;
	parameters[2].ShaderVisibility = material_transfer ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_PIXEL;
	signature.NumParameters = root_constants || material_transfer ? 3 : 2;
	signature.pParameters = parameters;
	signature.NumStaticSamplers = 1;
	signature.pStaticSamplers = &sampler;
	signature.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	if (direct_heap)
		signature.Flags |= D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
	if (root_signature_11) {
		D3D12_DESCRIPTOR_RANGE1 ranges1[3] = {};
		UINT range_count = root_signature_gap ? 2 : 1;
		D3D12_ROOT_PARAMETER1 parameters1[3] = {};
		D3D12_STATIC_SAMPLER_DESC1 sampler1 = {};
		D3D12_VERSIONED_ROOT_SIGNATURE_DESC versioned = {};
		ranges1[0].RangeType = range.RangeType;
		ranges1[0].NumDescriptors = root_signature_gap ? 1 : range.NumDescriptors;
		ranges1[0].BaseShaderRegister = range.BaseShaderRegister;
		ranges1[0].RegisterSpace = range.RegisterSpace;
		ranges1[0].OffsetInDescriptorsFromTableStart = range.OffsetInDescriptorsFromTableStart;
		if (root_signature_gap) {
			ranges1[1] = ranges1[0];
			ranges1[1].BaseShaderRegister = 1;
			ranges1[1].OffsetInDescriptorsFromTableStart = 3;
		}
		if (root_uav) {
			D3D12_DESCRIPTOR_RANGE1 &uav = ranges1[range_count++];
			uav.RangeType = ranges[1].RangeType;
			uav.NumDescriptors = ranges[1].NumDescriptors;
			uav.BaseShaderRegister = ranges[1].BaseShaderRegister;
			uav.RegisterSpace = ranges[1].RegisterSpace;
			uav.OffsetInDescriptorsFromTableStart = ranges[1].OffsetInDescriptorsFromTableStart;
		}
		parameters1[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		parameters1[0].ShaderVisibility = parameters[0].ShaderVisibility;
		parameters1[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		parameters1[1].DescriptorTable.NumDescriptorRanges = range_count;
		parameters1[1].DescriptorTable.pDescriptorRanges = ranges1;
		parameters1[1].ShaderVisibility = parameters[1].ShaderVisibility;
		parameters1[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		parameters1[2].Constants = parameters[2].Constants;
		parameters1[2].ShaderVisibility = parameters[2].ShaderVisibility;
		if (root_signature_12) {
			static_assert(offsetof(D3D12_STATIC_SAMPLER_DESC1, Flags) == sizeof(D3D12_STATIC_SAMPLER_DESC), "sampler layouts");
			memcpy(&sampler1, &sampler, sizeof(sampler));
			versioned.Version = D3D_ROOT_SIGNATURE_VERSION_1_2;
			versioned.Desc_1_2.NumParameters = signature.NumParameters;
			versioned.Desc_1_2.pParameters = parameters1;
			versioned.Desc_1_2.NumStaticSamplers = signature.NumStaticSamplers;
			versioned.Desc_1_2.pStaticSamplers = &sampler1;
			versioned.Desc_1_2.Flags = signature.Flags;
		} else {
			versioned.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
			versioned.Desc_1_1.NumParameters = signature.NumParameters;
			versioned.Desc_1_1.pParameters = parameters1;
			versioned.Desc_1_1.NumStaticSamplers = signature.NumStaticSamplers;
			versioned.Desc_1_1.pStaticSamplers = signature.pStaticSamplers;
			versioned.Desc_1_1.Flags = signature.Flags;
		}
		CHECK(D3D12SerializeVersionedRootSignature(&versioned, &blob, &errors));
	} else {
		CHECK(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors));
	}
	CHECK(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_signature)));

	static const D3D12_INPUT_ELEMENT_DESC layout[] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 2, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
	};

	std::string transfer_shader;
	if (material_transfer) {
		ID3DBlob *blob;
		CHECK(D3DReadFileToBlob(L"transfer.hlsl", &blob));
		transfer_shader.assign(static_cast<const char *>(blob->GetBufferPointer()), blob->GetBufferSize());
		blob->Release();
	}
	const std::string source = layers ? layer_shader :
		material_transfer ? "#define TRANSFER " + std::to_string(material_transfer) + "\n" + transfer_shader :
		material_mrt && material_direct ? std::string("#define MATERIAL_REORDERED\n") + shader_source :
		material_ambiguous ? std::string("#define MATERIAL_AMBIGUOUS\n") + shader_source :
		material_normal ? std::string("#define MATERIAL_NORMAL\n") + shader_source :
		material_outputs ? "#define MATERIAL_MATRIX 1\n#define MATERIAL_MRT\n#define MATERIAL_OUTPUTS " + std::to_string(material_outputs) + "\n" + shader_source :
		material_mrt ? std::string("#define MATERIAL_MRT\n") + shader_source :
		material_integer ? std::string("#define MATERIAL_INTEGER\n") + shader_source :
		material_uv ? std::string("#define MATERIAL_UV\n") + shader_source :
		material_decode ? std::string(material_decode_blue ? "#define MATERIAL_DECODE 2\n" : "#define MATERIAL_DECODE 3\n") + shader_source :
		material_repeat ? std::string("#define MATERIAL_REPEAT\n") + shader_source :
		material_scaled ? std::string("#define MATERIAL_SCALED\n") + shader_source :
		material_guard ? std::string("#define MATERIAL_GUARD\n") + shader_source :
		material_predicate ? std::string("#define MATERIAL_PREDICATE\n") + shader_source :
		material_combined ? std::string("#define MATERIAL_COMBINED\n") + shader_source :
		material_dot ? "#define MATERIAL_MODULATED 1\n#define MATERIAL_DOT " + std::to_string(material_dot) + "\n" + shader_source :
		material_product ? std::string("#define MATERIAL_MODULATED 1\n#define MATERIAL_PRODUCT\n") + shader_source :
		material_translation ? "#define MATERIAL_MODULATED 1\n#define MATERIAL_TRANSLATION " + std::to_string(material_translation) + "\n" + shader_source :
		material_view ? "#define MATERIAL_MATRIX 1\n#define MATERIAL_VIEW " + std::to_string(material_view) + "\n" + shader_source :
		material_offset ? std::string("#define MATERIAL_OFFSET\n") + shader_source :
		material_dither ? std::string("#define MATERIAL_MATRIX 1\n#define MATERIAL_DITHER\n") + shader_source :
		material_limits ? std::string("#define MATERIAL_MATRIX 1\n#define MATERIAL_LIMITS\n") + shader_source :
		material_unit ? std::string("#define MATERIAL_MATRIX 1\n#define MATERIAL_UNIT\n") + shader_source :
		material_matrix ? std::string(material_unnormalized ? "#define MATERIAL_MATRIX 2\n" : "#define MATERIAL_MATRIX 1\n") + shader_source :
		material_prior ? std::string("#define MATERIAL_PRIOR\n") + shader_source :
		material_dynamic ? std::string("#define MATERIAL_DYNAMIC\n") + shader_source :
		material_pair ? std::string("#define ") + material_pair + "\n" + shader_source :
		material_modulated ? std::string("#define MATERIAL_MODULATED\n") + shader_source :
		material_direct ? std::string("#define MATERIAL_DIRECT\n") + shader_source :
		material_bias ? std::string("#define MATERIAL_BIAS\n") + shader_source :
		shared_srv ? std::string("#define SHARED_SRV\n") + shader_source : shader_source;
	for (i = 0; i < pipelines.size(); i++) {
		D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
		ID3DBlob *vs;
		if (material_product > 1) {
			ID3DBlob *dxbc = nullptr;
			CHECK(D3DReadFileToBlob(L"product.shdr", &dxbc));
			vs = convert_dxbc(dxbc);
			dxbc->Release();
		} else
			vs = compile(source.c_str(), "vs", use_dxbc_51 ? "vs_5_1" : "vs_5_0", i);
		ID3DBlob *ps;
		if (game_converted_ps) {
			ID3DBlob *dxbc = NULL;
			if (converted_ps_file) {
				FILE *file = fopen(converted_ps_file, "rb");
				if (!file) { printf("could not open %s\n", converted_ps_file); ExitProcess(1); }
				fseek(file, 0, SEEK_END);
				long size = ftell(file);
				rewind(file);
				if (size <= 0) ExitProcess(1);
				CHECK(D3DCreateBlob(size, &dxbc));
				if (fread(dxbc->GetBufferPointer(), 1, size, file) != (size_t)size) ExitProcess(1);
				fclose(file);
			} else {
				use_dxil = false;
				dxbc = compile(shader_source, "ps", "ps_5_0", i);
				use_dxil = true;
			}
			ps = convert_dxbc(dxbc);
			dxbc->Release();
		} else {
			ps = compile(source.c_str(), "ps", use_dxbc_51 ? "ps_5_1" : "ps_5_0", i);
			if (strip_dxbc_reflection) {
				ID3DBlob *stripped = NULL;
				CHECK(D3DStripShader(ps->GetBufferPointer(), ps->GetBufferSize(), D3DCOMPILER_STRIP_REFLECTION_DATA, &stripped));
				ps->Release();
				ps = stripped;
			}
		}

		desc.pRootSignature = root_signature;
		desc.VS = { vs->GetBufferPointer(), vs->GetBufferSize() };
		desc.PS = { ps->GetBufferPointer(), ps->GetBufferSize() };
		desc.BlendState.RenderTarget[0].RenderTargetWriteMask = red_only ? D3D12_COLOR_WRITE_ENABLE_RED : D3D12_COLOR_WRITE_ENABLE_ALL;
		desc.SampleMask = ~0u;
		desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		desc.RasterizerState.DepthClipEnable = TRUE;
		desc.InputLayout = { layout, ARRAYSIZE(layout) };
		desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		desc.NumRenderTargets = 1;
		desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc.Count = 1;
		if (layers) {
			desc.DSVFormat = layer_depth;
			desc.DepthStencilState.DepthEnable = TRUE;
			desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
			desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
			if (layer_stencil) {
				auto &depth = desc.DepthStencilState;
				depth.StencilEnable = TRUE;
				depth.StencilReadMask = 0xc0;
				depth.StencilWriteMask = 0x0f;
				depth.FrontFace = depth.BackFace = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
					D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_EQUAL };
			}
		}
		ID3DBlob *gs = nullptr;
		if (geometry) {
			gs = compile((source + "\n[maxvertexcount(3)] void gs(triangle VSOut vertices[3], inout TriangleStream<VSOut> output) {"
				"output.Append(vertices[0]); output.Append(vertices[1]); output.Append(vertices[2]); }").c_str(), "gs", "gs_5_0", i);
			desc.GS = { gs->GetBufferPointer(), gs->GetBufferSize() };
		}
		create_game_pipeline(desc, &pipelines[i]);
		if (gs)
			gs->Release();
		vs->Release();
		ps->Release();
	}
}

static UINT rng_state = 12345;
static UINT rng()
{
	rng_state = rng_state * 1664525u + 1013904223u;
	return rng_state >> 8;
}

static void create_lowmip_texture(ID3D12GraphicsCommandList *list, ID3D12Resource *upload, BYTE *data, UINT64 *at, UINT i)
{
	D3D12_HEAP_PROPERTIES heap = {};
	D3D12_RESOURCE_DESC desc = {};
	D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
	bool full = i == TEST_LOWMIP_FULL;
	UINT level, size, v;

	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = full ? TEXTURE_SIZE * 2 : TEXTURE_SIZE;
	desc.Height = full ? TEXTURE_SIZE * 2 : TEXTURE_SIZE;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = full ? 2 : 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&textures[i])));

	dst.pResource = textures[i];
	dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	if (!full) {
		src.pResource = textures[TEST_LOWMIP_FULL];
		src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		src.SubresourceIndex = 1;
		list->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
		transition(list, textures[TEST_LOWMIP_FULL], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		transition(list, textures[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		return;
	}

	for (level = 0; level < 2; level++) {
		UINT *texels = (UINT*)(data + *at);

		size = TEXTURE_SIZE * 2 >> level;
		for (v = 0; v < size * size; v++)
			texels[v] = 0xff000000 | ((v * 2654435761u) >> 8 & 0xffffff) ^ (level * 0x5a5a5a);
		dst.SubresourceIndex = level;
		src.pResource = upload;
		src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		src.PlacedFootprint.Offset = *at;
		src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, size, size, 1, size * 4 };
		list->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
		*at += size * size * 4;
	}
	// Until TEST_LOWMIP_COPY is copied from it
	transition(list, textures[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
}

// Everything the scene is made of, uploaded the way an engine does: written
// to an upload buffer and copied from there
static void create_scene(UINT mesh_count)
{
	const UINT64 vb_bytes[3] = { VERTICES * 12, VERTICES * 8, VERTICES * 16 };
	const UINT strides[3] = { 12, 8, 16 };
	const UINT64 ib_bytes = (INDICES + (ib_views ? VIEW_COUNT - 1 : 0)) * sizeof(UINT16);
	const UINT64 per_mesh = 1024;
	// lowmip: TEST_LOWMIP_FULL is the size of five of the others
	UINT64 upload_bytes = mesh_count * per_mesh + (UINT64)(TEXTURES + 4) * TEXTURE_SIZE * TEXTURE_SIZE * 4 + 65536 + (root_uav ? WIDTH * HEIGHT * 4 : 0);
	ID3D12Resource *copy_source = nullptr;
	ID3D12Resource *upload = create_buffer(upload_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
	ID3D12CommandAllocator *allocator = frames[0].allocators[0];
	ID3D12GraphicsCommandList *list = lists[0];
	D3D12_CPU_DESCRIPTOR_HANDLE cpu;
	BYTE *data;
	UINT64 at = 0;
	UINT i, j, v;

	CHECK(upload->Map(0, NULL, (void**)&data));
	CHECK(allocator->Reset());
	CHECK(list->Reset(allocator, NULL));

	meshes.resize(mesh_count);
	for (i = 0; i < mesh_count; i++) {
		Mesh *mesh = &meshes[i];
		float *positions = (float*)(data + at);
		float *uvs = (float*)(data + at + vb_bytes[0]);
		float *colors = (float*)(data + at + vb_bytes[0] + vb_bytes[1]);
		UINT16 *indices = (UINT16*)(data + at + vb_bytes[0] + vb_bytes[1] + vb_bytes[2]);
		UINT64 offset = at;

		// Six quads, each mesh a little different
		for (v = 0; v < VERTICES; v++) {
			UINT quad = v / 4, corner = v % 4;

			positions[v * 3 + 0] = (corner & 1 ? 1.0f : -1.0f) * (0.4f + quad * 0.1f) + (rng() % 1000) * 0.00001f;
			positions[v * 3 + 1] = (corner & 2 ? 1.0f : -1.0f) * (0.4f + quad * 0.1f);
			positions[v * 3 + 2] = 0.5f;
			uvs[v * 2 + 0] = corner & 1 ? 1.0f : 0.0f;
			uvs[v * 2 + 1] = corner & 2 ? 1.0f : 0.0f;
			colors[v * 4 + 0] = (rng() % 256) / 255.0f;
			colors[v * 4 + 1] = (rng() % 256) / 255.0f;
			colors[v * 4 + 2] = (rng() % 256) / 255.0f;
			colors[v * 4 + 3] = 1.0f;
		}
		// TEST_C starts out with what TEST_A has
		if (i == TEST_A)
			memcpy(test_vb, positions, sizeof(test_vb));
		if (test && i == TEST_C) {
			memcpy(test_other_vb, positions, sizeof(test_other_vb));
			memcpy(positions, test_vb, sizeof(test_vb));
		}
		for (j = 0; j < INDICES / 6; j++) {
			const UINT16 quad[6] = { 0, 1, 2, 2, 1, 3 };
			for (v = 0; v < 6; v++)
				indices[j * 6 + v] = (UINT16)(j * 4 + quad[v]);
		}
		if (layer_stencil)
			std::swap(indices[12], indices[13]); // Exercise both stencil faces on the half-screen quad.
		if (ib_views)
			std::fill_n(indices + INDICES, VIEW_COUNT - 1, UINT16(0));

		for (j = 0; j < 3; j++) {
			const bool repeated = vb_views && j == 0;
			// Include one float from the adjacent UV data in the upload, outside the index reach.
			const UINT64 bytes = vb_bytes[j] + (padded_vb && i == TEST_A && j == 0 ? sizeof(float) : 0);
			mesh->vb[j] = create_buffer(repeated ? VIEW_COUNT * VIEW_SPACING : bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
			if (repeated) {
				for (UINT n = 0; n < VIEW_COUNT; n++)
					list->CopyBufferRegion(mesh->vb[j], VIEW_SPACING / 2 + n * VIEW_SPACING, upload, offset, vb_bytes[j]);
			} else
				list->CopyBufferRegion(mesh->vb[j], 0, upload, offset, bytes);
			if (!decay)
				transition(list, mesh->vb[j], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			mesh->views[j] = { mesh->vb[j]->GetGPUVirtualAddress(), (UINT)bytes, strides[j] };
			offset += vb_bytes[j];
		}
		mesh->ib = create_buffer(ib_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
		list->CopyBufferRegion(mesh->ib, 0, upload, offset, ib_bytes);
		if (!decay)
			transition(list, mesh->ib, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);
		mesh->index_view = { mesh->ib->GetGPUVirtualAddress(), (UINT)ib_bytes, DXGI_FORMAT_R16_UINT };
		mesh->texture = i % TEXTURES;
		at += per_mesh;
	}

	for (i = 0; i < scene_parts.size() && i < mesh_count; i++) {
		const ScenePart &part = scene_parts[i];
		Mesh *mesh = &meshes[i];
		// Two indices more than are drawn, for the bytes that are solved for
		UINT index_bytes = (part.first + part.count + 2) * 2;
		UINT position_bytes = VERTICES * 12 + 4;
		std::vector<BYTE> indices(index_bytes), positions(position_bytes);
		UINT desc[6] = {};
		void *mapped;

		for (v = 0; v < index_bytes / 2; v++)
			((UINT16*)indices.data())[v] = (UINT16)((v / 6 % 6) * 4 + "\0\1\2\2\1\3"[v % 6]);
		for (v = 0; v < VERTICES; v++) {
			float *position = (float*)positions.data() + v * 3;
			position[0] = ((v & 1) ? 1.0f : -1.0f) * (0.4f + v / 4 * 0.1f);
			position[1] = ((v & 2) ? 1.0f : -1.0f) * (0.4f + v / 4 * 0.1f);
			position[2] = 0.5f;
		}
		// A D3D11_BUFFER_DESC: ByteWidth, D3D11_USAGE_DEFAULT, BindFlags
		std::vector<BYTE> &forged = scene_on_vb0 ? positions : indices;
		desc[0] = (UINT)forged.size();
		desc[2] = scene_on_vb0 ? 1 : 2;
		crc_forge(forged.data(), forged.size(), desc, sizeof(desc), part.hash);
		if (crc32c(crc32c(0, forged.data(), forged.size()), desc, sizeof(desc)) != part.hash)
			scene_failures++;

		// The buffers the mesh had stay, the list copies to them
		ID3D12Resource *staging = create_buffer(index_bytes + position_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
		CHECK(staging->Map(0, NULL, &mapped));
		memcpy(mapped, indices.data(), index_bytes);
		memcpy((BYTE*)mapped + index_bytes, positions.data(), position_bytes);
		mesh->ib = create_buffer(index_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
		list->CopyBufferRegion(mesh->ib, 0, staging, 0, index_bytes);
		transition(list, mesh->ib, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);
		mesh->index_view = { mesh->ib->GetGPUVirtualAddress(), index_bytes, DXGI_FORMAT_R16_UINT };
		if (scene_on_vb0) {
			mesh->vb[0] = create_buffer(position_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
			list->CopyBufferRegion(mesh->vb[0], 0, staging, index_bytes, position_bytes);
			transition(list, mesh->vb[0], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			mesh->views[0] = { mesh->vb[0]->GetGPUVirtualAddress(), position_bytes, 12 };
		}
		mesh->first = part.first;
		mesh->count = part.count;
	}

	cpu = cpu_heap->GetCPUDescriptorHandleForHeapStart();
	for (i = 0; i < TEXTURES; i++) {
		D3D12_HEAP_PROPERTIES heap = {};
		D3D12_RESOURCE_DESC desc = {};
		D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
		UINT *texels = (UINT*)(data + at);

		if (tile_test != TileTest::None && i == TEST_TEXTURE_B) {
			desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 256, 128, 1, 2, DXGI_FORMAT_R8G8B8A8_UNORM,
				{1, 0}, D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE};
			auto &texture = textures[i];
			CHECK(device->CreateReservedResource(&desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)));
			UINT tiles;
			device->GetResourceTiling(texture, &tiles, nullptr, nullptr, nullptr, 0, nullptr);
			D3D12_HEAP_DESC allocation{UINT64(tiles) * D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
				{D3D12_HEAP_TYPE_DEFAULT}, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};
			CHECK(device->CreateHeap(&allocation, IID_PPV_ARGS(&fixture_heap)));
			const UINT mip = tile_test == TileTest::Copy ? 1 : 0;
			const bool shared = tile_test == TileTest::Alias || tile_test == TileTest::SharedHeap;
			dst.pResource = texture;
			dst.SubresourceIndex = mip;
			src.pResource = upload;
			src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			src.PlacedFootprint = {at, {desc.Format, 128, 128u >> mip, 1, 512}};
			std::fill_n(texels, 128 * 128, 0xff0000ffu);
			at += 65536;
			D3D12_TILED_RESOURCE_COORDINATE origin{};
			D3D12_TILE_REGION_SIZE one{1};
			if (tile_test == TileTest::Stream)
				queue->UpdateTileMappings(texture, 1, &origin, nullptr, fixture_heap, 1, nullptr, nullptr, nullptr, D3D12_TILE_MAPPING_FLAG_NONE);
			else
				queue->UpdateTileMappings(texture, 1, nullptr, nullptr, fixture_heap, 1, nullptr, nullptr, nullptr, D3D12_TILE_MAPPING_FLAG_NONE);
			list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
			if (tile_test == TileTest::Copy) {
				list->CopyTiles(texture, &origin, &one, upload, 0, D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);
			} else {
				if (shared) {
					list->CopyTextureRegion(&dst, 128, 0, 0, &src, nullptr);
					transition(list, texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
				}
				CHECK(list->Close());
				queue->ExecuteCommandLists(1, (ID3D12CommandList**)&list);
				wait_for(signal());
				CHECK(allocator->Reset());
				CHECK(list->Reset(allocator, nullptr));
				if (tile_test == TileTest::Stream) {
					D3D12_TILED_RESOURCE_COORDINATE right{1};
					UINT offset = 1;
					queue->UpdateTileMappings(texture, 1, &right, nullptr, fixture_heap, 1, nullptr, &offset, nullptr, D3D12_TILE_MAPPING_FLAG_NONE);
					list->CopyTextureRegion(&dst, 128, 0, 0, &src, nullptr);
				} else {
					CHECK(device->CreateReservedResource(&desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&copy_source)));
					D3D12_RESOURCE_BARRIER alias{D3D12_RESOURCE_BARRIER_TYPE_ALIASING};
					if (tile_test == TileTest::Alias) {
						queue->CopyTileMappings(copy_source, &origin, texture, &origin, &one, D3D12_TILE_MAPPING_FLAG_NONE);
						alias.Aliasing = {};
					} else {
						queue->UpdateTileMappings(copy_source, 1, &origin, &one, fixture_heap, 1, nullptr, nullptr, nullptr, D3D12_TILE_MAPPING_FLAG_NONE);
						alias.Aliasing = {texture, copy_source};
					}
					list->ResourceBarrier(1, &alias);
					transition(list, copy_source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
					list->CopyTiles(copy_source, &origin, &one, upload, 0, D3D12_TILE_COPY_FLAG_LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE);
					transition(list, copy_source, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
					std::swap(alias.Aliasing.pResourceBefore, alias.Aliasing.pResourceAfter);
					list->ResourceBarrier(1, &alias);
				}
			}
			transition(list, texture, shared ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_DEST,
				D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
			D3D12_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = desc.Format;
			view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			view.Texture2D = {mip, 1};
			device->CreateShaderResourceView(texture, &view, cpu);
			cpu.ptr += view_size;
			continue;
		}

		if ((bc5_fixture || bc_color_fixture) && i == TEST_TEXTURE_B) {
			heap.Type = D3D12_HEAP_TYPE_DEFAULT;
			desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			desc.Width = desc.Height = 8;
			desc.DepthOrArraySize = array_copy ? 2 : 1;
			desc.SampleDesc.Count = 1;
			desc.MipLevels = 2;
			desc.Format = bc6h_fixture ? DXGI_FORMAT_BC6H_UF16 : bc_color_fixture ? DXGI_FORMAT_BC7_UNORM_SRGB : DXGI_FORMAT_BC5_UNORM;
			if (reserved_fixture || placed_fixture) {
				D3D12_HEAP_DESC allocation{};
				if (reserved_fixture) {
					desc.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
					CHECK(device->CreateReservedResource(&desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&textures[i])));
					UINT tiles = 0;
					device->GetResourceTiling(textures[i], &tiles, nullptr, nullptr, nullptr, 0, nullptr);
					allocation.SizeInBytes = 2ull * tiles * D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
				} else {
					allocation.SizeInBytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
				}
				allocation.Properties = heap;
				allocation.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
				CHECK(device->CreateHeap(&allocation, IID_PPV_ARGS(&fixture_heap)));
				if (reserved_fixture)
					queue->UpdateTileMappings(textures[i], 1, nullptr, nullptr, fixture_heap, 1, nullptr, nullptr, nullptr, D3D12_TILE_MAPPING_FLAG_NONE);
				else
					CHECK(device->CreatePlacedResource(fixture_heap, 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&textures[i])));
				if (unrelated_alias) {
					ID3D12Heap *other;
					CHECK(device->CreateHeap(&allocation, IID_PPV_ARGS(&other)));
					for (auto &resource : alias_pair)
						CHECK(device->CreatePlacedResource(other, 0, &desc, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(&resource)));
					other->Release();
				}
			} else {
				CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
					D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&textures[i])));
			}
			for (UINT level = streamed_fixture ? 1 : 0; level < 2; ++level) {
				src.pResource = upload;
				src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				device->GetCopyableFootprints(&desc, level, 1, at, &src.PlacedFootprint, NULL, NULL, NULL);
				UINT blocks = 2 >> level;
				for (UINT row = 0; row < blocks; ++row)
					for (UINT col = 0; col < blocks; ++col) {
						auto *block = data + src.PlacedFootprint.Offset + row * src.PlacedFootprint.Footprint.RowPitch + col * 16;
						if (bc6h_fixture)
							memset(block, 0, 16);
						else
							fill_dhash_block(block, bc_color_fixture, level);
					}
				at = src.PlacedFootprint.Offset + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
				dst.pResource = textures[i];
				dst.SubresourceIndex = level + (array_copy ? desc.MipLevels : 0);
				D3D12_BOX half{0, 0, 0, 8, 4, 1};
				list->CopyTextureRegion(&dst, 0, 0, 0, &src, partial_fixture && !level ? &half : NULL);
				if ((tiled_fixture || (array_copy && partial_fixture)) && !level) {
					if (array_copy)
						dst.SubresourceIndex = 0;
					D3D12_BOX bottom{0, 4, 0, 8, 8, 1};
					list->CopyTextureRegion(&dst, 0, 4, 0, &src, &bottom);
				}
			}
			if (copy_fixture) {
				copy_source = textures[i];
				desc.DepthOrArraySize = 1;
				transition(list, copy_source, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
				CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
					D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&textures[i])));
				if (region_copy) {
					D3D12_TEXTURE_COPY_LOCATION from{}, to{};
					from.pResource = copy_source;
					to.pResource = textures[i];
					if (array_copy) {
						to.SubresourceIndex = partial_fixture ? 0 : 1;
						from.SubresourceIndex = desc.MipLevels + to.SubresourceIndex;
					}
					list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
				} else {
					list->CopyResource(textures[i], copy_source);
				}
			}
			transition(list, textures[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
			D3D12_SHADER_RESOURCE_VIEW_DESC view{};
			view.Format = desc.Format;
			view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			const bool full_view = streamed_fixture || clamp_fixture || other_mip_fixture || late_top;
			view.Texture2D.MostDetailedMip = partial_fixture || full_view ? 0 : 1;
			view.Texture2D.MipLevels = bc6h_fixture ? UINT_MAX : full_view ? 2 : 1;
			view.Texture2D.ResourceMinLODClamp = clamp_fixture ? 1.0f : 0.0f;
			device->CreateShaderResourceView(textures[i], &view, cpu);
			cpu.ptr += view_size;
			continue;
		}
		if (lowmip_test && (i == TEST_LOWMIP_FULL || i == TEST_LOWMIP_COPY)) {
			create_lowmip_texture(list, upload, data, &at, i);
			device->CreateShaderResourceView(textures[i], NULL, cpu);
			cpu.ptr += view_size;
			continue;
		}

		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		const UINT mip = i == TEST_TEXTURE_B && uav_mip_fixture ? 1 : 0;
		desc.Width = desc.Height = TEXTURE_SIZE << mip;
		if (i == TEST_TEXTURE_B && (rt_fixture || uav_fixture))
			desc.Flags = rt_fixture ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		desc.DepthOrArraySize = 1;
		// A multi-mip resource exercises the presentation-time capture path.
		const bool animated = animated_rt && i == TEST_TEXTURE_B;
		desc.MipLevels = animated ? 2 : mip + 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc.Count = 1;
		CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&textures[i])));

		for (v = 0; v < TEXTURE_SIZE * TEXTURE_SIZE; v++)
			texels[v] = 0xff000000 | ((i * 37 + 64) & 0xff) | (((v / TEXTURE_SIZE) * 3 + i) & 0xff) << 8 | ((v % TEXTURE_SIZE) * 3 & 0xff) << 16;

		if (i == TEST_TEXTURE)
			memcpy(test_texels, texels, sizeof(test_texels));
		if (i == TEST_TEXTURE_B && uav_fixture)
			std::fill_n(texels, TEXTURE_SIZE * TEXTURE_SIZE, 0xff0000ffu);

		dst.pResource = textures[i];
		dst.SubresourceIndex = mip;
		dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		src.pResource = upload;
		src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		src.PlacedFootprint.Offset = at;
		src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, TEXTURE_SIZE, TEXTURE_SIZE, 1, TEXTURE_SIZE * 4 };
		list->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
		transition(list, textures[i], D3D12_RESOURCE_STATE_COPY_DEST,
			shared_srv ? D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
			mip ? mip : D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
		at += TEXTURE_SIZE * TEXTURE_SIZE * 4;

		D3D12_SHADER_RESOURCE_VIEW_DESC view{};
		view.Format = desc.Format;
		view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		view.Texture2D.MostDetailedMip = mip;
		view.Texture2D.MipLevels = 1;
		device->CreateShaderResourceView(textures[i], mip || animated ? &view : nullptr, cpu);
		cpu.ptr += view_size;
	}

	for (i = 0; i < DYNAMIC_UPLOADS; i++)
		dynamic_buffers[i] = create_buffer(VERTICES * 12, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
	if (root_uav) {
		D3D12_HEAP_PROPERTIES heap = {};
		D3D12_RESOURCE_DESC desc = {};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = WIDTH * HEIGHT * 4;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&game_uav_buffer)));
		for (UINT pixel = 0; pixel < WIDTH * HEIGHT; pixel++)
			((UINT*)(data + at))[pixel] = 0x12345678;
		list->CopyBufferRegion(game_uav_buffer, 0, upload, at, WIDTH * HEIGHT * 4);
		transition(list, game_uav_buffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
	}

	CHECK(list->Close());
	queue->ExecuteCommandLists(1, (ID3D12CommandList**)&list);
	wait_for(signal());
	if (copy_source)
		copy_source->Release();
	upload->Release();
}

static std::atomic<UINT64> ring_at;
static UINT64 ring_alloc(Frame *frame, UINT64 bytes, void **data)
{
	UINT64 was = ring_at.load(), at;

	// Several threads record at once with threads=1
	do {
		at = (was + 255) & ~255ull;
	} while (!ring_at.compare_exchange_weak(was, at + bytes));

	if (at + bytes > RING_BYTES) {
		printf("out of ring\n");
		ExitProcess(1);
	}
	*data = frame->ring_data + at;
	return at;
}

static void save_bmp(const char *path, const BYTE *pixels, UINT pitch)
{
	BITMAPFILEHEADER file = {};
	BITMAPINFOHEADER info = {};
	FILE *f;
	UINT x, y;

	if (fopen_s(&f, path, "wb"))
		return;
	file.bfType = 0x4d42;
	file.bfOffBits = sizeof(file) + sizeof(info);
	file.bfSize = file.bfOffBits + WIDTH * HEIGHT * 4;
	info.biSize = sizeof(info);
	info.biWidth = WIDTH;
	info.biHeight = -(LONG)HEIGHT;
	info.biPlanes = 1;
	info.biBitCount = 32;
	fwrite(&file, sizeof(file), 1, f);
	fwrite(&info, sizeof(info), 1, f);
	for (y = 0; y < HEIGHT; y++) {
		for (x = 0; x < WIDTH; x++) {
			const BYTE *p = pixels + (UINT64)y * pitch + x * 4;
			BYTE bgra[4] = { p[2], p[1], p[0], 255 };
			fwrite(bgra, 4, 1, f);
		}
	}
	fclose(f);
}

// Copies the back buffer about to be presented, for comparing pictures
static void dump_back_buffer(const char *path, ID3D12Resource *back_buffer)
{
	D3D12_RESOURCE_DESC desc = back_buffer->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
	D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
	ID3D12CommandAllocator *allocator;
	ID3D12GraphicsCommandList *list;
	ID3D12Resource *readback;
	UINT64 bytes;
	BYTE *data;
	unsigned long long sum = 0;
	UINT x, y;

	device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, NULL, NULL, &bytes);
	readback = create_buffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
	CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
	CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL, IID_PPV_ARGS(&list)));
	transition(list, back_buffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
	dst.pResource = readback;
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dst.PlacedFootprint = footprint;
	src.pResource = back_buffer;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	list->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
	transition(list, back_buffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
	CHECK(list->Close());
	queue->ExecuteCommandLists(1, (ID3D12CommandList**)&list);
	wait_for(signal());

	CHECK(readback->Map(0, NULL, (void**)&data));
	for (y = 0; y < HEIGHT; y++) {
		for (x = 0; x < WIDTH * 4; x++)
			sum = sum * 31 + data[(UINT64)y * footprint.Footprint.RowPitch + x];
	}
	printf("picture checksum %016llx\n", sum);
	if (test) {
		const UINT watched[] = { TEST_A, TEST_B, TEST_C, TEST_CONTROL, TEST_TEXTURE, TEST_TEXTURE_B, TEST_TEXTURE + 2 };
		const char *names[] = { "A (vb matches)", "B (vb written to match)", "C (vb written not to match)", "control",
			"texture matches", "texture written to match", "texture control" };

		for (UINT w = 0; w < ARRAYSIZE(watched); w++) {
			float ndc_x = -0.95f + (watched[w] % 25) * 0.078f, ndc_y = -0.9f + (watched[w] / 25) * 0.12f;
			UINT px = (UINT)((ndc_x * 0.5f + 0.5f) * WIDTH), py = (UINT)((1.0f - (ndc_y * 0.5f + 0.5f)) * HEIGHT);
			const BYTE *p = data + (UINT64)py * footprint.Footprint.RowPitch + px * 4;
			// The colour the frame is cleared to
			bool hidden = abs(p[0] - 26) <= 1 && abs(p[1] - 26) <= 1 && abs(p[2] - 38) <= 1;

			printf("  mesh %3u %-28s %s\n", watched[w], names[w], hidden ? "hidden" : "drawn");
		}
		for (UINT w = TEST_LOWMIP_FULL; lowmip_test && w <= TEST_LOWMIP_COPY; w++) {
			float ndc_x = -0.95f + (w % 25) * 0.078f, ndc_y = -0.9f + (w / 25) * 0.12f;
			UINT px = (UINT)((ndc_x * 0.5f + 0.5f) * WIDTH), py = (UINT)((1.0f - (ndc_y * 0.5f + 0.5f)) * HEIGHT);
			const BYTE *p = data + (UINT64)py * footprint.Footprint.RowPitch + px * 4;
			bool hidden = abs(p[0] - 26) <= 1 && abs(p[1] - 26) <= 1 && abs(p[2] - 38) <= 1;

			printf("  mesh %3u %-28s %s\n", w, w == TEST_LOWMIP_FULL ? "lowmip full" : "lowmip copy", hidden ? "hidden" : "drawn");
		}
	}
	if (path)
		save_bmp(path, data, footprint.Footprint.RowPitch);
	readback->Unmap(0, NULL);
	readback->Release();
	list->Release();
	allocator->Release();
}

#include "../common/profile.inc"

// appear=N: the time of the frames of each mod, the first three apart
struct Appearance { int group; double ms[4], record[4]; UINT64 vram; };
static IDXGIAdapter3 *adapter3;
static UINT64 vram_budget;
static std::vector<Appearance> appearances;

static void report_appearances()
{
	std::vector<double> steady, first, record_first;
	double sum[3] = {}, sum_record = 0;
	std::vector<std::pair<double, int>> worst;
	UINT rest = appear_frames - 3;

	for (const Appearance &a : appearances)
		steady.push_back(a.ms[3] / rest);
	std::vector<double> sorted = steady;
	std::sort(sorted.begin(), sorted.end());
	double base = sorted[sorted.size() / 2];
	for (const Appearance &a : appearances) {
		for (int k = 0; k < 3; k++)
			sum[k] += a.ms[k] - base;
		first.push_back(a.ms[0] - base);
		record_first.push_back(a.record[0] - a.record[3] / rest);
		sum_record += a.record[0] - a.record[3] / rest;
		worst.push_back({ a.ms[0] + a.ms[1] + a.ms[2] - 3 * base, a.group });
	}
	auto pct = [](std::vector<double> v, double p) { std::sort(v.begin(), v.end()); return v[(size_t)((v.size() - 1) * p)]; };
	printf("appear: %zu mods, steady frame %.3f ms (median, whole frame with waits)\n", appearances.size(), base);
	printf("  first frame over steady: total %.1f ms, mean %.2f, p50 %.2f, p90 %.2f, max %.2f\n",
		sum[0], sum[0] / appearances.size(), pct(first, 0.5), pct(first, 0.9), pct(first, 1));
	printf("  of that recording+executing: total %.1f ms, max %.2f\n", sum_record, pct(record_first, 1));
	printf("  second frame over steady: total %.1f ms; third %.1f ms\n", sum[1], sum[2]);
	std::sort(worst.begin(), worst.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
	for (size_t n = 0; n < worst.size() && n < 10; n++)
		printf("  %8.2f ms  mod %d\n", worst[n].first, worst[n].second);
	for (size_t k = 0; k < appearances.size(); k += max((size_t)1, appearances.size() / 8))
		printf("  mod %d: %.1f ms first frame, VRAM in use %llu MB of a %llu MB budget\n", appearances[k].group,
			appearances[k].ms[0] - base, appearances[k].vram >> 20, vram_budget >> 20);
	printf("APPEAR total %.1f ms over %zu mods (first three frames over steady)\n", sum[0] + sum[1] + sum[2], appearances.size());
}

static void create_during_config_load(IDXGIFactory4 **factory)
{
	HANDLE file = CreateFileW(L"d3dx.ini", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
		NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
	OVERLAPPED oplock = {};
	oplock.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	HANDLE created = CreateEventW(NULL, TRUE, FALSE, NULL);
	DWORD bytes;
	if (file == INVALID_HANDLE_VALUE || !oplock.hEvent || !created ||
		DeviceIoControl(file, FSCTL_REQUEST_OPLOCK_LEVEL_1, NULL, 0, NULL, 0, &bytes, &oplock) ||
		GetLastError() != ERROR_IO_PENDING) {
		printf("could not hold d3dx.ini open: %lu\n", GetLastError());
		ExitProcess(1);
	}

	std::thread dxgi([&] { CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(factory))); });
	if (WaitForSingleObject(oplock.hEvent, 10000) != WAIT_OBJECT_0) {
		printf("DXGI did not open d3dx.ini\n");
		ExitProcess(1);
	}
	// An unguarded create can return immediately. A synchronized create
	// needs the config read to resume before it can finish.
	std::thread unlock([&] {
		WaitForSingleObject(created, 1000);
		CloseHandle(file);
	});
	CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
	SetEvent(created);
	unlock.join();
	dxgi.join();
	CloseHandle(created);
	CloseHandle(oplock.hEvent);
}

int main(int argc, char **argv)
{
	UINT warmup = 300, frame_count = 3000, mesh_count = 350, passes = 3, key = 0, key_frame = 0, draw_from = 0;
	UINT draw_from_after_warmup = UINT_MAX;
	UINT pause_frame = 0, pause_ms = 0, min_ms = 0;
	UINT sync_frame = UINT_MAX;
	bool cycle_pipelines = false;
	bool wheel = false;
	bool webui = false;
	const char *(*webui_probe)(const char *) = nullptr;
	bool load_dll = true, profile = false, profile_present = false, threaded = false, debug = false, gpu_debug = false, dump_sampler = false, probe_converter = false;
	const char *dump = NULL, *preload = NULL, *postload = NULL;
	bool early_device = false, concurrent_init = false;
	std::vector<UINT> capture_frames;
	WNDCLASSW window_class = {};
	DXGI_SWAP_CHAIN_DESC1 swap_desc = {};
	D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {};
	D3D12_CPU_DESCRIPTOR_HANDLE rtv;
	IDXGIFactory4 *factory;
	IDXGISwapChain1 *swap_chain1;
	LARGE_INTEGER freq, start;
	LARGE_INTEGER t0, t1, t2;
	std::vector<double> frame_ms, record_ms, present_ms;
	std::atomic<UINT> gpu_cursor{ 0 };
	HWND hwnd;
	MSG message;
	UINT i, f;
	Lockstep lockstep;
	const char *times_path = NULL;

	for (int a = 1; a < argc; a++) {
		if (!strcmp(argv[a], "webui")) {
			webui = true;
			continue;
		}
		if (!strncmp(argv[a], "transfer", 8)) {
			const char *mode = argv[a] + 8;
			if (!*mode) material_transfer = 1;
			else if (!strcmp(mode, "-matrix")) material_transfer = 2;
			else if (!strcmp(mode, "-uv")) material_transfer = 3;
			else if (!strcmp(mode, "-output")) material_transfer = 4;
			else return 1;
			continue;
		}
		if (!strncmp(argv[a], "preload=", 8)) { preload = argv[a] + 8; continue; }
		if (!strncmp(argv[a], "postload=", 9)) { postload = argv[a] + 9; continue; }
		if (!strcmp(argv[a], "early-device")) { early_device = true; continue; }
		if (!strcmp(argv[a], "concurrent-init")) { concurrent_init = true; continue; }
		if (!strcmp(argv[a], "layers-delay") || !strcmp(argv[a], "layers-late-wait")) {
			layers = layer_delay = true;
			layer_late_wait = !strcmp(argv[a], "layers-late-wait");
			continue;
		}
		if (!strcmp(argv[a], "layers-pass")) {
			layers = stream_pipelines = layer_render_pass = true;
			continue;
		}
		if (!strcmp(argv[a], "layers") || !strcmp(argv[a], "layers-d24") || !strcmp(argv[a], "layers-stencil")) {
			layers = true;
			layer_stencil = !strcmp(argv[a], "layers-stencil");
			if (layer_stencil || !strcmp(argv[a], "layers-d24"))
				layer_depth = DXGI_FORMAT_D24_UNORM_S8_UINT;
			continue;
		}
		if (!strcmp(argv[a], "bc6h-mip")) { bc_color_fixture = bc6h_fixture = true; continue; }
		if (!strcmp(argv[a], "bc5-reserved")) { bc5_fixture = reserved_fixture = true; continue; }
		if (!strcmp(argv[a], "tile-stream")) { tile_test = TileTest::Stream; continue; }
		if (!strcmp(argv[a], "tile-copy")) { tile_test = TileTest::Copy; continue; }
		if (!strcmp(argv[a], "tile-alias")) { tile_test = TileTest::Alias; continue; }
		if (!strcmp(argv[a], "tile-shared-heap")) { tile_test = TileTest::SharedHeap; continue; }
		if (!strcmp(argv[a], "bc5-clamp")) { bc5_fixture = clamp_fixture = true; continue; }
		if (!strcmp(argv[a], "bc5-unrelated-alias")) { bc5_fixture = placed_fixture = unrelated_alias = true; continue; }
		if (!strcmp(argv[a], "bc5-late-top")) { bc5_fixture = late_top = true; continue; }
		if (!strcmp(argv[a], "bc5-array") || !strcmp(argv[a], "bc5-array-partial")) {
			bc5_fixture = copy_fixture = region_copy = array_copy = true;
			partial_fixture = !strcmp(argv[a], "bc5-array-partial");
			continue;
		}
		if (!strcmp(argv[a], "bc5-streamed")) { bc5_fixture = streamed_fixture = true; continue; }
		if (!strcmp(argv[a], "bc5-other-mip")) { bc5_fixture = other_mip_fixture = true; continue; }
		if (!strcmp(argv[a], "dhash-rt")) { rt_fixture = true; continue; }
		if (!strcmp(argv[a], "animated-rt")) { rt_fixture = animated_rt = true; continue; }
		if (!strcmp(argv[a], "dhash-uav")) { uav_fixture = true; continue; }
		if (!strcmp(argv[a], "dhash-uav-mip")) { uav_fixture = uav_mip_fixture = true; continue; }
		if (!strcmp(argv[a], "bc5-between-draws")) { bc5_fixture = between_draws_fixture = true; continue; }
		if (!strcmp(argv[a], "recreate-pipelines")) { recreate_pipelines = true; continue; }
		if (!strcmp(argv[a], "geometry")) { geometry = true; continue; }
		if (!strcmp(argv[a], "unset-srv-table")) {
			no_srv = unset_srv_table = true;
			continue;
		}
		if (!strcmp(argv[a], "shared-srv")) {
			shared_srv = true;
			continue;
		}
		if (!strncmp(argv[a], "pipelines=", 10)) {
			pipelines.resize(max(1, atoi(argv[a] + 10)));
			cycle_pipelines = true;
			continue;
		}
		if (!strncmp(argv[a], "draw-from-after-warmup=", 23)) {
			draw_from_after_warmup = atoi(argv[a] + 23);
			continue;
		}
		if (!strcmp(argv[a], "wheel=1")) {
			wheel = true;
			continue;
		}
		if (!strcmp(argv[a], "ib-views")) {
			ib_views = true;
			continue;
		}
		if (!strcmp(argv[a], "vb-views")) {
			vb_views = true;
			continue;
		}
		if (!strcmp(argv[a], "padded-vb")) {
			test = padded_vb = true;
			continue;
		}
		if (!strncmp(argv[a], "frames=", 7)) frame_count = atoi(argv[a] + 7);
		else if (!strncmp(argv[a], "warmup=", 7)) warmup = max(1, atoi(argv[a] + 7));
		else if (!strncmp(argv[a], "min-ms=", 7)) min_ms = strtoul(argv[a] + 7, NULL, 10);
		else if (!strncmp(argv[a], "meshes=", 7)) mesh_count = atoi(argv[a] + 7);
		else if (!strncmp(argv[a], "draw-from=", 10)) draw_from = atoi(argv[a] + 10);
		else if (!strcmp(argv[a], "slot=vb0")) scene_on_vb0 = true;
		else if (!strncmp(argv[a], "scene=", 6)) {
			FILE *file = fopen(argv[a] + 6, "r");
			ScenePart part;
			crc_init();
			char line[256];
			if (!file) {
				printf("cannot read the scene %s\n", argv[a] + 6);
				return 1;
			}
			while (file && fgets(line, sizeof(line), file)) {
				part.group = 0;
				if (sscanf(line, "%x %u %u %d", &part.hash, &part.first, &part.count, &part.group) >= 3)
					scene_parts.push_back(part);
			}
			if (file)
				fclose(file);
			printf("scene: %u parts of mods\n", (UINT)scene_parts.size());
		}
		else if (!strncmp(argv[a], "passes=", 7)) passes = atoi(argv[a] + 7);
		else if (!strncmp(argv[a], "dump=", 5)) dump = argv[a] + 5;
		else if (!strncmp(argv[a], "sync=", 5)) sync_frame = atoi(argv[a] + 5);
		else if (!strncmp(argv[a], "pause=", 6)) {
			char extra;
			if (sscanf(argv[a] + 6, "%u,%u%c", &pause_frame, &pause_ms, &extra) != 2 || !pause_ms) {
				printf("invalid pause: %s\n", argv[a] + 6);
				return 1;
			}
		}
		else if (!strncmp(argv[a], "capture=", 8)) {
			const char *at = argv[a] + 8;
			for (;;) {
				char *end;
				unsigned long long frame = strtoull(at, &end, 10);
				if (*at < '0' || *at > '9' || frame > UINT_MAX || (*end && *end != ',')) {
					printf("invalid capture frames: %s\n", argv[a] + 8);
					return 1;
				}
				capture_frames.push_back((UINT)frame);
				if (!*end)
					break;
				at = end + 1;
			}
		}
		else if (!strncmp(argv[a], "key=", 4)) key = strtoul(argv[a] + 4, NULL, 0);
		else if (!strncmp(argv[a], "keyframe=", 9)) key_frame = atoi(argv[a] + 9);
		else if (!strncmp(argv[a], "uploads=", 8)) DYNAMIC_UPLOADS = min(MAX_DYNAMIC_UPLOADS, (UINT)atoi(argv[a] + 8));
		else if (!strncmp(argv[a], "churn=", 6)) churn = atoi(argv[a] + 6);
		else if (!strcmp(argv[a], "nodll")) load_dll = false;
		else if (!strcmp(argv[a], "video")) video = true;
		else if (!strncmp(argv[a], "planes=", 7)) planes_every = atoi(argv[a] + 7);
		else if (!strncmp(argv[a], "streaming=", 10)) streaming_every = atoi(argv[a] + 10);
		else if (!strncmp(argv[a], "streaming-count=", 16)) streaming_count = max(1, atoi(argv[a] + 16));
		else if (!strncmp(argv[a], "buffers=", 8)) buffers_every = atoi(argv[a] + 8);
		else if (!strncmp(argv[a], "buffer-count=", 13)) buffer_count = max(1, atoi(argv[a] + 13));
		else if (!strncmp(argv[a], "buffer-bytes=", 13)) buffer_bytes = max(16, atoi(argv[a] + 13));
		else if (!strcmp(argv[a], "gpu-upload")) gpu_upload = true;
		else if (!strcmp(argv[a], "upload-queue=copy")) copy_queue_uploads = true;
		else if (!strcmp(argv[a], "dxil")) use_dxil = true;
		else if (!strcmp(argv[a], "late-pipelines")) late_pipelines = true;
		else if (!strcmp(argv[a], "dxbc-5.1")) use_dxbc_51 = true;
		else if (!strcmp(argv[a], "strip-dxbc-reflection")) strip_dxbc_reflection = true;
		else if (!strcmp(argv[a], "debug")) debug = true;
		else if (!strcmp(argv[a], "gpu-debug")) debug = gpu_debug = true;
		else if (!strcmp(argv[a], "dump-sampler-dxil")) dump_sampler = true;
		else if (!strcmp(argv[a], "no-srv")) no_srv = true;
		else if (!strcmp(argv[a], "early-depth")) early_depth = true;
		else if (!strcmp(argv[a], "material-mrt")) material_mrt = true;
		else if (!strcmp(argv[a], "material-normal")) material_normal = true;
		else if (!strcmp(argv[a], "material-ambiguous")) material_ambiguous = true;
		else if (!strcmp(argv[a], "material-mrt-uint")) material_integer = true;
		else if (!strcmp(argv[a], "material-direct")) material_direct = true;
		else if (!strcmp(argv[a], "material-uv")) material_uv = true;
		else if (!strcmp(argv[a], "material-decode")) material_decode = true;
		else if (!strcmp(argv[a], "material-decode-blue")) material_decode = material_decode_blue = true;
		else if (!strncmp(argv[a], "material-pair", 13)) {
			const char *variant = argv[a] + 13;
			if (!*variant) material_pair = "MATERIAL_PAIR";
			else if (!strcmp(variant, "-hidden")) material_pair = "PAIR_HIDDEN";
			else if (!strcmp(variant, "-same")) material_pair = "PAIR_SAME";
			else if (!strcmp(variant, "-distinct")) material_pair = "PAIR_DISTINCT";
			else return 1;
		}
		else if (!strcmp(argv[a], "material-dynamic")) material_dynamic = true;
		else if (!strcmp(argv[a], "material-repeat")) material_repeat = true;
		else if (!strcmp(argv[a], "material-scaled")) material_scaled = true;
		else if (!strcmp(argv[a], "material-guard")) material_guard = true;
		else if (!strcmp(argv[a], "material-predicate")) material_predicate = true;
		else if (!strcmp(argv[a], "material-combined")) material_combined = true;
		else if (!strncmp(argv[a], "material-outputs", 16)) {
			const char *mode = argv[a] + 16;
			if (!*mode) material_outputs = 1;
			else if (!strcmp(mode, "-packed")) material_outputs = 2;
			else if (!strcmp(mode, "-conflict")) material_outputs = 3;
			else return 1;
		}
		else if (!strcmp(argv[a], "material-dot")) material_dot = 1;
		else if (!strcmp(argv[a], "material-dot-swapped")) material_dot = 2;
		else if (!strcmp(argv[a], "material-dot-shared")) material_dot = 3;
		else if (!strncmp(argv[a], "material-product", 16)) {
			const char *mode = argv[a] + 16;
			if (!*mode) material_product = 1;
			else if (!strcmp(mode, "-selected")) material_product = 2;
			else if (!strcmp(mode, "-indexed")) material_product = 3;
			else return 1;
		}
		else if (!strncmp(argv[a], "material-translation", 20)) {
			const char *mode = argv[a] + 20;
			if (!*mode) material_translation = 1;
			else if (!strcmp(mode, "-chain")) material_translation = 2;
			else if (!strcmp(mode, "-parallel")) material_translation = 3;
			else return 1;
		}
		else if (!strcmp(argv[a], "material-view")) material_view = 1;
		else if (!strcmp(argv[a], "material-view-packed")) material_view = 2;
		else if (!strcmp(argv[a], "material-view-ambiguous")) material_view = 3;
		else if (!strcmp(argv[a], "material-offset")) material_offset = true;
		else if (!strcmp(argv[a], "material-dither")) material_matrix = material_dither = true;
		else if (!strcmp(argv[a], "material-limits")) material_matrix = material_limits = true;
		else if (!strcmp(argv[a], "material-unit")) material_matrix = material_unit = true;
		else if (!strcmp(argv[a], "material-matrix")) material_matrix = true;
		else if (!strcmp(argv[a], "material-unnormalized")) material_matrix = material_unnormalized = true;
		else if (!strcmp(argv[a], "material-prior")) material_prior = true;
		else if (!strcmp(argv[a], "material-modulated")) material_modulated = true;
		else if (!strcmp(argv[a], "material-bias")) material_bias = true;
		else if (!strcmp(argv[a], "stream")) stream_pipelines = true;
		else if (!strcmp(argv[a], "red-only")) red_only = true;
		else if (!strcmp(argv[a], "rootconst")) root_constants = 4;
		else if (!strcmp(argv[a], "full-root")) root_constants = D3D12_MAX_ROOT_COST - 3;
		else if (!strcmp(argv[a], "rootsig11")) root_signature_11 = true;
		else if (!strcmp(argv[a], "rootsig12")) root_signature_11 = root_signature_12 = true;
		else if (!strcmp(argv[a], "rootsig11-gap")) root_signature_11 = root_signature_gap = true;
		else if (!strcmp(argv[a], "direct-heap")) root_signature_11 = direct_heap = true;
		else if (!strcmp(argv[a], "bundle")) bundle_state = true;
		else if (!strcmp(argv[a], "bundle-draws")) bundle_state = bundle_draws = true;
		else if (!strcmp(argv[a], "bundle-initial")) bundle_state = bundle_initial = true;
		else if (!strcmp(argv[a], "game-uav-root")) root_uav = true;
		else if (!strcmp(argv[a], "game-shader-uav")) { root_uav = true; game_shader_uav = true; }
		else if (!strcmp(argv[a], "game-shader-uav-space1")) { root_uav = true; game_shader_uav = game_shader_uav_space1 = true; }
		else if (!strcmp(argv[a], "converted-ps")) { use_dxil = true; game_converted_ps = true; }
		else if (!strncmp(argv[a], "converted-ps-file=", 18)) { use_dxil = true; game_converted_ps = true; converted_ps_file = argv[a] + 18; }
		else if (!strcmp(argv[a], "probe-dxbc-conversion")) probe_converter = true;
		else if (!strncmp(argv[a], "convert-dxbc-file=", 18)) convert_dxbc_path = argv[a] + 18;
		else if (!strncmp(argv[a], "probe-shader=", 13)) probe_shader = argv[a] + 13;
		else if (!strncmp(argv[a], "table=", 6)) TABLE = atoi(argv[a] + 6);
		else if (!strncmp(argv[a], "heap=", 5)) GPU_HEAP_DESCRIPTORS = atoi(argv[a] + 5);
		else if (!strcmp(argv[a], "profile")) profile = true;
		else if (!strcmp(argv[a], "threads=1")) threaded = true;
		else if (!strcmp(argv[a], "profile=present")) profile = profile_present = true;
		else if (!strcmp(argv[a], "test")) test = true;
		else if (!strcmp(argv[a], "evict")) evict_test = true;
		else if (!strcmp(argv[a], "move")) move_test = true;
		else if (!strcmp(argv[a], "side")) side_test = true;
		else if (!strcmp(argv[a], "bc5-split")) bc5_fixture = split_fixture = true;
		else if (!strcmp(argv[a], "bc5-placed")) bc5_fixture = placed_fixture = true;
		else if (!strcmp(argv[a], "bc5-alias")) bc5_fixture = placed_fixture = alias_fixture = true;
		else if (!strcmp(argv[a], "bc5-tiles")) bc5_fixture = partial_fixture = tiled_fixture = true;
		else if (!strcmp(argv[a], "bc5-region-partial")) bc5_fixture = partial_fixture = copy_fixture = region_copy = true;
		else if (!strcmp(argv[a], "bc5-copy-partial")) bc5_fixture = partial_fixture = copy_fixture = true;
		else if (!strcmp(argv[a], "bc5-partial")) bc5_fixture = partial_fixture = true;
		else if (!strcmp(argv[a], "bc5-overwrite")) bc5_fixture = overwrite_fixture = true;
		else if (!strcmp(argv[a], "bc5-refresh")) bc5_fixture = refresh_fixture = true;
		else if (!strcmp(argv[a], "bc5-mip")) bc5_fixture = true;
		else if (!strcmp(argv[a], "bc7-mip")) bc_color_fixture = true;
		else if (!strcmp(argv[a], "lowmip")) lowmip_test = true;
		else if (!strcmp(argv[a], "decay")) decay = true;
		else if (!strncmp(argv[a], "evictstop=", 10)) evict_stop = atoi(argv[a] + 10);
		else if (!strncmp(argv[a], "appear=", 7)) appear_frames = atoi(argv[a] + 7);
		else if (!strncmp(argv[a], "rereach=", 8)) rereach = atoi(argv[a] + 8);
		else if (!strcmp(argv[a], "contend")) contend = true;
		else if (!strncmp(argv[a], "generated=", 10)) generated_presents = atoi(argv[a] + 10);
		else if (!strcmp(argv[a], "generated_thread=1")) generated_thread = true;
		else if (!strcmp(argv[a], "interleave=1")) interleave = true;
		else if (!strcmp(argv[a], "queue2=1")) scene_queue_mode = true;
		else if (!strcmp(argv[a], "markers=1")) markers = true;
		else if (!strncmp(argv[a], "lockstep=", 9)) { if (!lockstep.parse(argv[a] + 9)) return 1; }
		else if (!strncmp(argv[a], "block=", 6)) lockstep.block = max(1, atoi(argv[a] + 6));
		else if (!strncmp(argv[a], "times=", 6)) times_path = argv[a] + 6;
		else {
			printf("unknown argument %s\n", argv[a]);
			return 1;
		}
	}

	// The members of a ring take as many turns, so they need as many timed frames
	if (lockstep.on() && (min_ms || appear_frames || frame_count <= warmup)) {
		printf("lockstep needs more frames= than warmup= and cannot be combined with min-ms= or appear=\n");
		return 1;
	}
	if (layer_delay && (threaded || scene_queue_mode || interleave || draw_from || bc5_fixture || bundle_state ||
	    (layer_late_wait && (!side_test || passes != 2 || !warmup || warmup >= frame_count)) ||
	    !((passes == 1 && mesh_count == 2) || (passes == 2 && mesh_count == 1)))) {
		printf("layers-delay requires two consecutive draws on one or two lists\n");
		return 1;
	}
	if (scene_queue_mode && side_test) {
		printf("queue2=1 and side cannot be combined\n");
		return 1;
	}
	if ((ib_views || vb_views) && (test || move_test || !scene_parts.empty())) {
		printf("ib-views and vb-views require the default mesh buffers\n");
		return 1;
	}

	if (probe_converter) {
		probe_dxbc_conversion();
		return 0;
	}
	if (convert_dxbc_path) {
		convert_dxbc_file_to_dxil(convert_dxbc_path);
		return 0;
	}
	if (dump_sampler) {
		dump_sampler_dxil();
		return 0;
	}
	std::sort(capture_frames.begin(), capture_frames.end());
	if (!capture_frames.empty() && capture_frames.back() >= frame_count) {
		printf("capture frames must be less than frames=%u\n", frame_count);
		return 1;
	}

	auto load_layer = [](const char *file) {
		char path[MAX_PATH];

		GetModuleFileNameA(NULL, path, MAX_PATH);
		char *name = strrchr(path, '\\') + 1;
		strcpy_s(name, path + MAX_PATH - name, file);
		if (!LoadLibraryA(path)) {
			printf("could not load %s: %lu\n", path, GetLastError());
			ExitProcess(1);
		}
	};
	auto probe_device = [] {
		ID3D12Device *probe;
		CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&probe)));
		probe->Release();
	};
	if (preload)
		load_layer(preload);
	if (early_device)
		probe_device();

	if (load_dll) {
		wchar_t path[MAX_PATH];

		GetModuleFileNameW(NULL, path, MAX_PATH);
		wcscpy_s(wcsrchr(path, L'\\') + 1, 16, L"d3d11.dll");
		HMODULE importer = LoadLibraryW(path);
		if (!importer) {
			printf("could not load %ls: %lu\n", path, GetLastError());
			return 1;
		}
		if (webui) {
			webui_probe = reinterpret_cast<decltype(webui_probe)>(GetProcAddress(importer, "WebUIProbe"));
			if (!webui_probe)
				return 1;
		}
	}

	if (postload)
		load_layer(postload);
	if (early_device)
		for (int i = 0; i < 4; ++i)
			probe_device();

	if (markers) {
		// In a folder of its own: in the harness's folder it would be what any
		// LoadLibrary("nvapi64.dll") of a run without markers=1 finds first
		wchar_t path[MAX_PATH];
		HMODULE nvapi;

		GetModuleFileNameW(NULL, path, MAX_PATH);
		wcscpy_s(wcsrchr(path, L'\\') + 1, 32, L"fake_nvapi\\nvapi64.dll");
		nvapi = LoadLibraryW(path);
		if (!nvapi) {
			printf("could not load %ls: %lu\n", path, GetLastError());
			return 1;
		}
		if (GetModuleHandleW(L"nvapi64.dll") != nvapi)
			printf("markers: GetModuleHandleW(nvapi64.dll) finds another nvapi64.dll than %ls\n", path);
		typedef void *(__cdecl *QueryInterfaceProc)(unsigned id);
		QueryInterfaceProc query = (QueryInterfaceProc)GetProcAddress(nvapi, "nvapi_QueryInterface");
		set_latency_marker = query ? (SetLatencyMarkerProc)query(0xD9984C05) : NULL;
		fake_marker_calls = (FakeMarkerCallsProc)GetProcAddress(nvapi, "fake_nvapi_marker_calls");
		if (!set_latency_marker || !fake_marker_calls) {
			printf("%ls has no NvAPI_D3D_SetLatencyMarker\n", path);
			return 1;
		}
	}

	window_class.lpfnWndProc = window_proc;
	window_class.hInstance = GetModuleHandleW(NULL);
	window_class.lpszClassName = L"Dx12Harness";
	RegisterClassW(&window_class);
	RECT rect = { 0, 0, (LONG)WIDTH, (LONG)HEIGHT };
	AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
	hwnd = CreateWindowW(L"Dx12Harness", L"Dx12Harness", WS_OVERLAPPEDWINDOW, 50, 50, rect.right - rect.left, rect.bottom - rect.top,
			NULL, NULL, window_class.hInstance, NULL);
	show_harness_window(hwnd);

	if (debug) {
		ID3D12Debug *layer = NULL;
		CHECK(D3D12GetDebugInterface(IID_PPV_ARGS(&layer)));
		layer->EnableDebugLayer();
		if (gpu_debug) {
			ID3D12Debug1 *gpu_layer = NULL;
			CHECK(layer->QueryInterface(IID_PPV_ARGS(&gpu_layer)));
			gpu_layer->SetEnableGPUBasedValidation(TRUE);
			gpu_layer->Release();
		}
		layer->Release();
	}
	if (concurrent_init)
		create_during_config_load(&factory);
	else {
		CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
		CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
	}
	{
		LUID luid = device->GetAdapterLuid();
		IDXGIAdapter1 *a1 = NULL;
		for (UINT k = 0; factory->EnumAdapters1(k, &a1) != DXGI_ERROR_NOT_FOUND; k++) {
			DXGI_ADAPTER_DESC1 d;
			a1->GetDesc1(&d);
			if (d.AdapterLuid.LowPart == luid.LowPart && d.AdapterLuid.HighPart == luid.HighPart)
				a1->QueryInterface(IID_PPV_ARGS(&adapter3));
			a1->Release();
		}
	}
	D3D12_COMMAND_QUEUE_DESC queue_desc = {};
	queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
	if (copy_queue_uploads) {
		D3D12_COMMAND_QUEUE_DESC copy_desc = {};
		copy_desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
		CHECK(device->CreateCommandQueue(&copy_desc, IID_PPV_ARGS(&copy_queue)));
		CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&copy_fence)));
	}
	if (gpu_upload) {
		D3D12_FEATURE_DATA_D3D12_OPTIONS16 options16 = {};
		if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &options16, sizeof(options16))) || !options16.GPUUploadHeapSupported) {
			printf("gpu-upload: the device has no GPU upload heaps (Resizable BAR off or not supported)\n");
			return 1;
		}
	}

	swap_desc.Width = WIDTH;
	swap_desc.Height = HEIGHT;
	swap_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	swap_desc.SampleDesc.Count = 1;
	swap_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	swap_desc.BufferCount = BACK_BUFFERS;
	swap_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	swap_desc.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
	CHECK(factory->CreateSwapChainForHwnd(queue, hwnd, &swap_desc, NULL, NULL, &swap_chain1));
	CHECK(swap_chain1->QueryInterface(IID_PPV_ARGS(&swap_chain)));
	factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

	rtv_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	view_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	heap_desc.NumDescriptors = BACK_BUFFERS + 1 + rt_fixture;
	CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&rtv_heap)));
	heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heap_desc.NumDescriptors = TEXTURES;
	CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&cpu_heap)));
	heap_desc.NumDescriptors = GPU_HEAP_DESCRIPTORS;
	heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&gpu_heap)));

	rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
	for (i = 0; i < BACK_BUFFERS; i++) {
		CHECK(swap_chain->GetBuffer(i, IID_PPV_ARGS(&back_buffers[i])));
		device->CreateRenderTargetView(back_buffers[i], NULL, { rtv.ptr + i * rtv_size });
	}
	D3D12_CPU_DESCRIPTOR_HANDLE depth_handle = {};
	if (layers) {
		ID3D12DescriptorHeap *depth_heap;
		D3D12_DESCRIPTOR_HEAP_DESC depth_views = { D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1 };
		CHECK(device->CreateDescriptorHeap(&depth_views, IID_PPV_ARGS(&depth_heap)));
		depth_handle = depth_heap->GetCPUDescriptorHandleForHeapStart();
		D3D12_RESOURCE_DESC desc = back_buffers[0]->GetDesc();
		desc.Format = layer_depth == DXGI_FORMAT_D32_FLOAT ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R24G8_TYPELESS;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
		ID3D12Resource *depth;
		CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
			nullptr, IID_PPV_ARGS(&depth)));
		D3D12_DEPTH_STENCIL_VIEW_DESC view = { layer_depth, D3D12_DSV_DIMENSION_TEXTURE2D };
		device->CreateDepthStencilView(depth, &view, depth_handle);
	}
	if (side_test || scene_queue_mode || interleave) {
		D3D12_RESOURCE_DESC desc = back_buffers[0]->GetDesc();
		D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
		CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_SOURCE,
				NULL, IID_PPV_ARGS(&side_target)));
		device->CreateRenderTargetView(side_target, NULL, { rtv.ptr + BACK_BUFFERS * rtv_size });
	}
	if (scene_queue_mode) {
		D3D12_COMMAND_QUEUE_DESC desc = {};
		desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&scene_queue)));
		CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&scene_fence)));
		for (i = 0; i < BACK_BUFFERS; i++)
			CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&scene_copy_allocators[i])));
		CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, scene_copy_allocators[0], NULL, IID_PPV_ARGS(&scene_copy_list)));
		CHECK(scene_copy_list->Close());
	}

	CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
	fence_event = CreateEventW(NULL, FALSE, FALSE, NULL);
	for (i = 0; i < BACK_BUFFERS; i++) {
		CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frames[i].allocators[0])));
		CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&frames[i].allocators[1])));
		if (bundle_state) {
			CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&frames[i].bundle_allocators[0])));
			CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&frames[i].bundle_allocators[1])));
		}
		frames[i].ring = create_buffer(RING_BYTES, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
		CHECK(frames[i].ring->Map(0, NULL, (void**)&frames[i].ring_data));
		if (video) {
			video_uploads[i] = create_buffer((UINT64)VIDEO_WIDTH * VIDEO_HEIGHT * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
			CHECK(video_uploads[i]->Map(0, NULL, (void**)&video_data[i]));
			memset(video_data[i], 0x40 + i, (size_t)VIDEO_WIDTH * VIDEO_HEIGHT * 4);
		}
		if (planes_every || streaming_every) {
			// The planes take 2 MiB with their row pitch, a 2048x2048 BC7 texture 4 MiB
			NEW_TEXTURE_UPLOAD_BYTES = (planes_every ? 2 << 20 : 0) + (streaming_every ? (UINT64)streaming_count << 22 : 0);
			frames[i].new_texture_upload = create_buffer(NEW_TEXTURE_UPLOAD_BYTES,
					gpu_upload ? D3D12_HEAP_TYPE_GPU_UPLOAD : D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
			CHECK(frames[i].new_texture_upload->Map(0, NULL, (void**)&frames[i].new_texture_data));
			memset(frames[i].new_texture_data, 0x20 + i, (size_t)NEW_TEXTURE_UPLOAD_BYTES);
		}
		if (buffers_every) {
			UINT64 bytes = (UINT64)buffer_count * buffer_bytes;

			frames[i].new_buffer_upload = create_buffer(bytes,
					gpu_upload ? D3D12_HEAP_TYPE_GPU_UPLOAD : D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
			CHECK(frames[i].new_buffer_upload->Map(0, NULL, (void**)&frames[i].new_buffer_data));
			memset(frames[i].new_buffer_data, 0x30 + i, (size_t)bytes);
		}
		if ((planes_every || streaming_every || buffers_every) && copy_queue_uploads)
			CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&frames[i].copy_allocator)));
	}
	if (buffers_every) {
		if ((UINT64)buffer_count * ((buffer_bytes + 255) & ~255ull) > BUFFER_POOL_BYTES) {
			printf("FAILED: buffer-count times buffer-bytes is more than the pool of %llu bytes\n", BUFFER_POOL_BYTES);
			return 1;
		}
		// Buffers are promoted from COMMON to COPY_DEST on any queue
		buffer_pool = create_buffer(BUFFER_POOL_BYTES, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
	}
	if (video) {
		D3D12_HEAP_PROPERTIES heap = {};
		D3D12_RESOURCE_DESC desc = {};

		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = VIDEO_WIDTH;
		desc.Height = VIDEO_HEIGHT;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc.Count = 1;
		CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL, IID_PPV_ARGS(&video_texture)));
	}
	for (i = 0; i < 2; i++) {
		CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames[0].allocators[i], NULL, IID_PPV_ARGS(&lists[i])));
		CHECK(lists[i]->Close());
	}

	if (late_pipelines)
		CHECK(swap_chain->Present(0, DXGI_PRESENT_ALLOW_TEARING));
	create_pipelines();
	if (recreate_pipelines) {
		CHECK(swap_chain->Present(0, DXGI_PRESENT_ALLOW_TEARING));
		for (auto *pipeline : pipelines)
			pipeline->Release();
		root_signature->Release();
		CHECK(swap_chain->Present(0, DXGI_PRESENT_ALLOW_TEARING));
		create_pipelines();
	}
	if (probe_shader)
		register_probe_shader();
	create_scene(mesh_count);
	if (rt_fixture)
		device->CreateRenderTargetView(textures[TEST_TEXTURE_B], nullptr, {rtv.ptr + (BACK_BUFFERS + 1) * rtv_size});
	if (appear_frames) {
		int groups = 0;
		for (UINT k = 0; k < scene_parts.size() && k < mesh_count; k++)
			groups = max(groups, scene_parts[k].group + 1);
		if (appear_frames < 4)
			appear_frames = 12;
		// CYCLES=N shows the groups N times over, so that each comes back after the others
		appear_cycles = getenv("CYCLES") ? max(1, atoi(getenv("CYCLES"))) : 1;
		appear_groups = max(1, groups);
		frame_count = warmup + groups * appear_frames * appear_cycles;
	}

	if (contend) {
		std::thread([] {
			while (!contend_stop) {
				ID3D12Resource *big = create_buffer(64 << 20, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
				ID3D12Resource *staging = create_buffer(16 << 20, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
				staging->Release();
				big->Release();
				contend_rounds++;
			}
		}).detach();
	}

	if (profile) {
		samples.reserve(1 << 20);
		start_profile();
	}

	QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&start);
	if (lockstep.on()) {
		lockstep.keep_off_core();
		// A member that hangs has to end, so that the others see it end
		start_frame_watchdog(&lockstep.waiting);
	} else {
		isolate_frame_thread();
	}
	MachineLoad timed_load = machine_load_now();

	LARGE_INTEGER previous_end;
	// The generated presents of the frame before, with interleave
	UINT deferred_generated = 0;
	bool index_mismatch_reported = false, marker_failure_reported = false;
	const UINT first_list_passes = interleave ? (passes + 1) / 2 : 1;
	QueryPerformanceCounter(&previous_end);
	for (f = 0; f < frame_count; f++) {
		if (f == warmup && draw_from_after_warmup != UINT_MAX)
			draw_from = draw_from_after_warmup;
		if (f + 1 == frame_count && previous_end.QuadPart - start.QuadPart < freq.QuadPart * min_ms / 1000)
			frame_count++;
		if (f >= warmup && lockstep.on()) {
			bool sampling = profiling;
			profiling = false;
			if (!lockstep.before(f - warmup))
				return 1;
			profiling = sampling;
			// The wait for the turn is not part of the frame
			if ((f - warmup) % lockstep.block == 0)
				QueryPerformanceCounter(&previous_end);
		}
		if (f == sync_frame) {
			puts("sync");
			fflush(stdout);
			if (getchar() == EOF)
				return 1;
		}
		if (pause_ms && f == pause_frame) {
			Sleep(pause_ms);
			SYSTEMTIME time;
			GetLocalTime(&time);
			printf("resumed [%02u:%02u:%02u.%03u]\n", time.wHour, time.wMinute, time.wSecond, time.wMilliseconds);
		}
		int in_window = appear_frames && f >= warmup ? (int)((f - warmup) % appear_frames) : -1;
		visible_group = appear_frames && f >= warmup ? (int)((f - warmup) / appear_frames) % appear_groups : -1;
		if (appear_frames && profile)
			profiling = getenv("STEADY") ? in_window == 5 || in_window == 6 : in_window == 0 || in_window == 1;
		finish_generated();
		if (webui_probe && f == GENERATED_FROM + 1)
			printf("webui repeat %s\n", webui_probe("state"));
		UINT index = (swap_chain->GetCurrentBackBufferIndex() + deferred_generated) % BACK_BUFFERS;
		Frame *frame = &frames[index];
		D3D12_VIEWPORT viewport = { 0, 0, (float)WIDTH, (float)HEIGHT, 0, 1 };
		D3D12_RECT scissor = { 0, 0, (LONG)WIDTH, (LONG)HEIGHT };
		const float clear[4] = { 0.1f, 0.1f, 0.15f, 1.0f };
		D3D12_CPU_DESCRIPTOR_HANDLE cpu_start = cpu_heap->GetCPUDescriptorHandleForHeapStart();
		D3D12_CPU_DESCRIPTOR_HANDLE gpu_cpu_start = gpu_heap->GetCPUDescriptorHandleForHeapStart();
		D3D12_GPU_DESCRIPTOR_HANDLE gpu_start = gpu_heap->GetGPUDescriptorHandleForHeapStart();
		const bool side = side_test && f >= warmup;
		// A list may write the swap chain's buffer only while it is the one the
		// next present shows, which with interleave the first list's is not
		const bool offscreen = side || scene_queue_mode || interleave;
		D3D12_CPU_DESCRIPTOR_HANDLE target = { rtv.ptr + (offscreen ? BACK_BUFFERS : index) * rtv_size };
		UINT pass;

		while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
		if (key && f == key_frame) {
			keybd_event((BYTE)key, 0, 0, 0);
			keybd_event((BYTE)key, 0, KEYEVENTF_KEYUP, 0);
		}

		wait_for(frame->fence);
		current_frame = f;
		while (!new_textures.empty() && new_textures.front().first + NEW_TEXTURE_FRAMES <= f) {
			new_textures.front().second->Release();
			new_textures.pop_front();
		}
		if (evict_test && (int)f == evict_stop)
			evict_test = false;
		if (evict_test) {
			if (evicted_buffers.empty()) {
				for (Mesh &mesh : meshes) {
					for (ID3D12Resource *vb : mesh.vb) {
						if (vb && std::find(evicted_buffers.begin(), evicted_buffers.end(), vb) == evicted_buffers.end())
							evicted_buffers.push_back(vb);
					}
					if (mesh.ib && std::find(evicted_buffers.begin(), evicted_buffers.end(), mesh.ib) == evicted_buffers.end())
						evicted_buffers.push_back(mesh.ib);
				}
				ID3D12CommandAllocator *empty_allocator;
				CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&empty_allocator)));
				CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, empty_allocator, NULL, IID_PPV_ARGS(&empty_list)));
				CHECK(empty_list->Close());
			}
			wait_for(signal());
			CHECK(device->Evict((UINT)evicted_buffers.size(), evicted_buffers.data()));
		}
		QueryPerformanceCounter(&t0);
		// Not from the same place every time: what an engine hands out
		// of such a buffer depends on what came before in the frame
		ring_at = test ? 0 : (UINT64)(rng() % 4096) * 256;
		CHECK(frame->allocators[0]->Reset());
		CHECK(frame->allocators[1]->Reset());
		if (bundle_state) {
			CHECK(frame->bundle_allocators[0]->Reset());
			CHECK(frame->bundle_allocators[1]->Reset());
			frame->bundles.resize((size_t)passes * mesh_count);
		}

		D3D12_RESOURCE_BARRIER split{};
		split.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		split.Transition = {textures[TEST_TEXTURE_B], 1, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
		auto reset_list = [&](UINT index) {
			ID3D12GraphicsCommandList *list = lists[index];
			CHECK(list->Reset(frame->allocators[index], NULL));
			if (split_fixture && (f || index)) {
				split.Flags = D3D12_RESOURCE_BARRIER_FLAG_END_ONLY;
				list->ResourceBarrier(1, &split);
				auto restore = split;
				restore.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
				std::swap(restore.Transition.StateBefore, restore.Transition.StateAfter);
				list->ResourceBarrier(1, &restore);
			}
			list->SetDescriptorHeaps(1, &gpu_heap);
			list->SetGraphicsRootSignature(root_signature);
			if (material_transfer) {
				const float identity[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 };
				list->SetGraphicsRoot32BitConstants(2, 16, identity, 0);
			} else if (root_constants) {
				const float initial[4] = { 1, 0, 0, 0 };
				const float tail[2] = { 1, 1 };
				list->SetGraphicsRoot32BitConstants(2, 4, initial, 0);
				list->SetGraphicsRoot32BitConstants(2, 2, tail, 2);
				if (!bundle_state)
					list->SetGraphicsRoot32BitConstant(2, std::bit_cast<UINT>(1.f), 1);
			}
			list->RSSetViewports(1, &viewport);
			list->RSSetScissorRects(1, &scissor);
			list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		};
		reset_list(0);
		reset_list(1);

		// Buffers uploaded anew every frame, as for what an engine
		// animates on the CPU
		for (i = 0; i < DYNAMIC_UPLOADS; i++) {
			void *data;
			UINT64 at = ring_alloc(frame, VERTICES * 12, &data);
			float *positions = (float*)data;
			UINT v;

			for (v = 0; v < VERTICES; v++) {
				positions[v * 3 + 0] = ((v & 1) ? 0.3f : -0.3f) + ((f + i) % 16) * 0.01f;
				positions[v * 3 + 1] = ((v & 2) ? 0.3f : -0.3f);
				positions[v * 3 + 2] = 0.5f;
			}
			transition(lists[0], dynamic_buffers[i], D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST);
			lists[0]->CopyBufferRegion(dynamic_buffers[i], 0, frame->ring, at, VERTICES * 12);
			transition(lists[0], dynamic_buffers[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
		}

		if (video) {
			D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};

			*(UINT*)video_data[index] = f;
			dst.pResource = video_texture;
			dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			src.pResource = video_uploads[index];
			src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, VIDEO_WIDTH, VIDEO_HEIGHT, 1, VIDEO_WIDTH * 4 };
			transition(lists[0], video_texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
			lists[0]->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
			transition(lists[0], video_texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		}

		if ((planes_every && f % planes_every == 0) || (streaming_every && f % streaming_every == 0)
		    || (buffers_every && f % buffers_every == 0)) {
			ID3D12GraphicsCommandList *upload_list = lists[0];
			UINT64 at = 0;

			if (copy_queue_uploads) {
				CHECK(frame->copy_allocator->Reset());
				if (copy_list)
					CHECK(copy_list->Reset(frame->copy_allocator, NULL));
				else
					CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, frame->copy_allocator, NULL, IID_PPV_ARGS(&copy_list)));
				upload_list = copy_list;
			}
			if (planes_every && f % planes_every == 0) {
				upload_new_texture(upload_list, frame, &at, 800, 600, DXGI_FORMAT_A8_UNORM, f);
				upload_new_texture(upload_list, frame, &at, 400, 300, DXGI_FORMAT_A8_UNORM, f);
				upload_new_texture(upload_list, frame, &at, 400, 300, DXGI_FORMAT_A8_UNORM, f);
			}
			if (streaming_every && f % streaming_every == 0) {
				for (UINT k = 0; k < streaming_count; k++)
					upload_new_texture(upload_list, frame, &at, 2048, 2048, DXGI_FORMAT_BC7_UNORM, f * 64 + k);
			}
			if (buffers_every && f % buffers_every == 0) {
				for (UINT k = 0; k < buffer_count; k++)
					upload_new_buffer(upload_list, frame, f, k);
			}
			if (copy_queue_uploads) {
				CHECK(copy_list->Close());
				copy_queue->ExecuteCommandLists(1, (ID3D12CommandList**)&copy_list);
				CHECK(copy_queue->Signal(copy_fence, ++copy_fence_value));
				CHECK(queue->Wait(copy_fence, copy_fence_value));
			}
		}

		// What the mods matched or did not is written again with other
		// contents, which they then have to go by
		auto write_bc5_mip = [&](ID3D12GraphicsCommandList *list, unsigned value, UINT mip = 1) {
			void *block;
			ring_at = (ring_at.load() + 511) & ~511ull;
			UINT64 offset = ring_alloc(frame, 256, &block);
			fill_dhash_block(block, false, value);
			D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
			src.pResource = frame->ring;
			src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			src.PlacedFootprint = {offset, {DXGI_FORMAT_BC5_UNORM, 4, 4, 1, 256}};
			dst.pResource = textures[TEST_TEXTURE_B];
			dst.SubresourceIndex = mip;
			transition(list, dst.pResource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
			list->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
			transition(list, dst.pResource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		};
		if (reserved_fixture && f == 100) {
			UINT offset = UINT(fixture_heap->GetDesc().SizeInBytes / (2 * D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT));
			queue->UpdateTileMappings(textures[TEST_TEXTURE_B], 1, nullptr, nullptr, fixture_heap, 1, nullptr, &offset, nullptr, D3D12_TILE_MAPPING_FLAG_NONE);
			write_bc5_mip(lists[0], 0);
		}
		if (refresh_fixture && f == 100)
			write_bc5_mip(lists[0], 0);
		if (other_mip_fixture)
			for (auto *list : lists)
				write_bc5_mip(list, f % 2);
		if (rt_fixture && (animated_rt || f == 100)) {
			auto *texture = textures[TEST_TEXTURE_B];
			const float red[] = {animated_rt ? float(f % 2) : 1.f, 0, 0, 1};
			transition(lists[0], texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
			lists[0]->ClearRenderTargetView({rtv.ptr + (BACK_BUFFERS + 1) * rtv_size}, red, 0, nullptr);
			transition(lists[0], texture, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		}
		if (overwrite_fixture || between_draws_fixture)
			write_bc5_mip(lists[0], 1);
		if (test && !bc5_fixture && !bc_color_fixture && f == 400) {
			D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
			void *data;
			UINT64 at;

			at = ring_alloc(frame, sizeof(test_vb), &data);
			memcpy(data, test_vb, sizeof(test_vb));
			transition(lists[0], meshes[TEST_B].vb[0], decay ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
				D3D12_RESOURCE_STATE_COPY_DEST);
			lists[0]->CopyBufferRegion(meshes[TEST_B].vb[0], 0, frame->ring, at, sizeof(test_vb));
			transition(lists[0], meshes[TEST_B].vb[0], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);

			at = ring_alloc(frame, sizeof(test_other_vb), &data);
			memcpy(data, test_other_vb, sizeof(test_other_vb));
			transition(lists[0], meshes[TEST_C].vb[0], decay ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
				D3D12_RESOURCE_STATE_COPY_DEST);
			lists[0]->CopyBufferRegion(meshes[TEST_C].vb[0], 0, frame->ring, at, sizeof(test_other_vb));
			transition(lists[0], meshes[TEST_C].vb[0], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);

			// Texture data has to start at a multiple of 512 bytes
			ring_at = (ring_at.load() + 511) & ~511ull;
			at = ring_alloc(frame, sizeof(test_texels), &data);
			memcpy(data, test_texels, sizeof(test_texels));
			dst.pResource = textures[TEST_TEXTURE_B];
			dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			src.pResource = frame->ring;
			src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			src.PlacedFootprint.Offset = at;
			src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, TEXTURE_SIZE, TEXTURE_SIZE, 1, TEXTURE_SIZE * 4 };
			transition(lists[0], textures[TEST_TEXTURE_B], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
			lists[0]->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
			transition(lists[0], textures[TEST_TEXTURE_B], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		}

		if (test && move_test && (f == 900 || f == 1000 || f == 1100)) {
			const D3D12_RESOURCE_STATES vb_state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			const UINT64 bytes = sizeof(test_vb);
			void *data;
			UINT64 at;

			if (f == 900) {
				transition(lists[1], move_pools[1], vb_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
				transition(lists[1], move_pools[0], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
				lists[1]->CopyBufferRegion(move_pools[0], 196608, move_pools[1], 256, bytes);
				transition(lists[1], move_pools[1], D3D12_RESOURCE_STATE_COPY_SOURCE, vb_state);
				transition(lists[1], move_pools[0], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
			}

			at = ring_alloc(frame, bytes, &data);
			memcpy(data, f == 1000 ? test_vb : test_other_vb, bytes);
			transition(lists[0], move_pools[1], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
			lists[0]->CopyBufferRegion(move_pools[1], 256, frame->ring, at, bytes);
			transition(lists[0], move_pools[1], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);

			if (f == 1000) {
				CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&move_allocator)));
				CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, move_allocator, NULL, IID_PPV_ARGS(&move_list)));
				transition(move_list, move_pools[1], vb_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
				transition(move_list, move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
				move_list->CopyBufferRegion(move_pools[2], 4096, move_pools[1], 256, bytes);
				transition(move_list, move_pools[1], D3D12_RESOURCE_STATE_COPY_SOURCE, vb_state);
				transition(move_list, move_pools[2], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
				CHECK(move_list->Close());
			}
		}
		if (test && move_test && (f == 1200 || f == 1300)) {
			const D3D12_RESOURCE_STATES vb_state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			const UINT64 bytes = sizeof(test_vb), to = f == 1200 ? 8192 : 12288;
			ID3D12Resource *a = meshes[TEST_A].vb[0];

			transition(lists[1], move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
			if (f == 1200) {
				ID3D12Resource *control = meshes[TEST_CONTROL].vb[0];
				transition(lists[1], control, vb_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
				lists[1]->CopyBufferRegion(move_pools[2], to, control, 0, bytes / 2);
				transition(lists[1], control, D3D12_RESOURCE_STATE_COPY_SOURCE, vb_state);
			} else {
				void *data;
				UINT64 at = ring_alloc(frame, bytes, &data);
				memcpy(data, test_other_vb, bytes);
				lists[1]->CopyBufferRegion(move_pools[2], to, frame->ring, at, bytes);
			}
			transition(lists[1], move_pools[2], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);

			transition(lists[0], a, vb_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
			transition(lists[0], move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
			lists[0]->CopyBufferRegion(move_pools[2], to, a, 0, bytes);
			transition(lists[0], a, D3D12_RESOURCE_STATE_COPY_SOURCE, vb_state);
			transition(lists[0], move_pools[2], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
		}
		if (test && move_test && (f == 1400 || f == 1450)) {
			const D3D12_RESOURCE_STATES vb_state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			const UINT64 bytes = sizeof(test_vb);

			if (f == 1400) {
				void *data;
				UINT64 at = ring_alloc(frame, bytes, &data);
				memcpy(data, test_other_vb, bytes);
				transition(lists[0], move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
				lists[0]->CopyBufferRegion(move_pools[2], 16384, frame->ring, at, bytes);
				transition(lists[0], move_pools[2], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
			} else {
				void *data;
				late_upload = create_buffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
				CHECK(late_upload->Map(0, NULL, &data));
				memcpy(data, test_vb, bytes);
				late_upload->Unmap(0, NULL);
				CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&late_allocator)));
				CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, late_allocator, NULL, IID_PPV_ARGS(&late_list)));
				transition(late_list, move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
				late_list->CopyBufferRegion(move_pools[2], 16384, late_upload, 0, bytes);
				transition(late_list, move_pools[2], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
				CHECK(late_list->Close());

				transition(lists[0], move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
				transition(lists[0], move_pools[0], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
				lists[0]->CopyBufferRegion(move_pools[0], 262144, move_pools[2], 16384, bytes);
				transition(lists[0], move_pools[2], D3D12_RESOURCE_STATE_COPY_SOURCE, vb_state);
				transition(lists[0], move_pools[0], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
			}
		}
		if (test && move_test && (f == 1600 || f == 1650)) {
			const D3D12_RESOURCE_STATES vb_state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			const UINT64 bytes = sizeof(test_vb);
			void *data;

			if (f == 1600) {
				again_upload = create_buffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
				CHECK(again_upload->Map(0, NULL, &data));
				memcpy(data, test_vb, bytes);
				again_upload->Unmap(0, NULL);
				CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&again_allocator)));
				CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, again_allocator, NULL, IID_PPV_ARGS(&again_list)));
				transition(again_list, move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
				again_list->CopyBufferRegion(move_pools[2], 20480, again_upload, 0, bytes);
				transition(again_list, move_pools[2], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
				CHECK(again_list->Close());
			} else {
				CHECK(again_upload->Map(0, NULL, &data));
				memcpy(data, test_other_vb, bytes);
				again_upload->Unmap(0, NULL);
				UINT64 at = ring_alloc(frame, bytes, &data);
				memcpy(data, test_vb, bytes);
				transition(lists[0], move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
				lists[0]->CopyBufferRegion(move_pools[2], 20480, frame->ring, at, bytes);
				transition(lists[0], move_pools[2], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
			}
		}
		if (test && move_test && (f == 1690 || f == 1700 || f == 1800)) {
			const D3D12_RESOURCE_STATES vb_state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			const UINT64 bytes = sizeof(test_vb), from = f == 1800 ? 28672 : 24576;
			void *data;
			UINT64 at = ring_alloc(frame, bytes, &data);

			memcpy(data, f == 1690 ? test_other_vb : test_vb, bytes);
			transition(lists[0], move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
			lists[0]->CopyBufferRegion(move_pools[2], from, frame->ring, at, bytes);
			transition(lists[0], move_pools[2], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);

			if (f != 1690) {
				ID3D12CommandAllocator *&allocator = queue2_allocators[f == 1800];
				if (!queue2) {
					D3D12_COMMAND_QUEUE_DESC desc = {};
					desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
					CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue2)));
					CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&queue2_fence)));
				}
				CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
				if (queue2_list)
					CHECK(queue2_list->Reset(allocator, NULL));
				else
					CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL, IID_PPV_ARGS(&queue2_list)));
				transition(queue2_list, move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
				transition(queue2_list, move_pools[0], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
				queue2_list->CopyBufferRegion(move_pools[0], f == 1800 ? 393216 : 327680, move_pools[2], from, bytes);
				transition(queue2_list, move_pools[2], D3D12_RESOURCE_STATE_COPY_SOURCE, vb_state);
				transition(queue2_list, move_pools[0], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
				CHECK(queue2_list->Close());
			}
		}
		if (test && move_test && (f == 1900 || f == 1950)) {
			const D3D12_RESOURCE_STATES vb_state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			const UINT64 bytes = sizeof(test_vb), to = f == 1900 ? 32768 : 36864;
			const UINT r = f == 1950;
			void *data;
			UINT64 at = ring_alloc(frame, bytes, &data);

			memcpy(data, r ? test_vb : test_other_vb, bytes);
			race_uploads[r] = create_buffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
			CHECK(race_uploads[r]->Map(0, NULL, &data));
			memcpy(data, r ? test_other_vb : test_vb, bytes);
			race_uploads[r]->Unmap(0, NULL);
			CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&race_allocators[r])));
			CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, race_allocators[r], NULL, IID_PPV_ARGS(&race_lists[r])));

			// In the order of the comment above
			auto first = [&] {
				transition(lists[0], move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
				lists[0]->CopyBufferRegion(move_pools[2], to, frame->ring, at, bytes);
				transition(lists[0], move_pools[2], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
			};
			if (r)
				first();
			transition(race_lists[r], move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
			race_lists[r]->CopyBufferRegion(move_pools[2], to, race_uploads[r], 0, bytes);
			transition(race_lists[r], move_pools[2], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
			CHECK(race_lists[r]->Close());
			if (!r) {
				first();
				queue->ExecuteCommandLists(1, (ID3D12CommandList**)&race_lists[r]);
			}
			meshes[TEST_A].views[0].BufferLocation = move_pools[2]->GetGPUVirtualAddress() + to;
		}
		if (test && move_test && f == 1980) {
			const D3D12_RESOURCE_STATES vb_state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			const UINT64 bytes = sizeof(test_vb), to = 40960;
			void *data;

			for (UINT r = 2; r < 4; r++) {
				race_uploads[r] = create_buffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
				CHECK(race_uploads[r]->Map(0, NULL, &data));
				memcpy(data, r == 2 ? test_vb : test_other_vb, bytes);
				race_uploads[r]->Unmap(0, NULL);
				CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&race_allocators[r])));
				CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, race_allocators[r], NULL,
					IID_PPV_ARGS(&race_lists[r])));
				transition(race_lists[r], move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
				race_lists[r]->CopyBufferRegion(move_pools[2], to, race_uploads[r], 0, bytes);
				transition(race_lists[r], move_pools[2], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
				CHECK(race_lists[r]->Close());
			}
			queue->ExecuteCommandLists(1, (ID3D12CommandList**)&race_lists[2]);
			meshes[TEST_A].views[0].BufferLocation = move_pools[2]->GetGPUVirtualAddress() + to;
		}
		if (test && move_test && f == 1601)
			meshes[TEST_A].views[0].BufferLocation = move_pools[2]->GetGPUVirtualAddress() + 20480;
		if (test && move_test && (f == 1701 || f == 1801))
			meshes[TEST_A].views[0].BufferLocation = move_pools[0]->GetGPUVirtualAddress() + (f == 1701 ? 327680 : 393216);
		if (test && move_test && f == 1451)
			meshes[TEST_A].views[0].BufferLocation = move_pools[0]->GetGPUVirtualAddress() + 262144;
		// Drawn from where those copies went, from the next frame on
		if (test && move_test && (f == 1201 || f == 1301))
			meshes[TEST_A].views[0].BufferLocation = move_pools[2]->GetGPUVirtualAddress() + (f == 1201 ? 8192 : 12288);
		if (test && move_test && f == 901)
			meshes[TEST_A].views[0].BufferLocation = move_pools[0]->GetGPUVirtualAddress() + 196608;
		if (test && move_test && f == 1001)
			meshes[TEST_A].views[0].BufferLocation = move_pools[2]->GetGPUVirtualAddress() + 4096;

		if (test && move_test && (f == 500 || f == 600 || f == 700 || f == 800)) {
			const D3D12_RESOURCE_STATES vb_state = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
			const UINT64 bytes = sizeof(test_vb);
			ID3D12GraphicsCommandList *list = lists[0];
			D3D12_VERTEX_BUFFER_VIEW *view = &meshes[TEST_A].views[0];

			if (!move_pools[0]) {
				for (ID3D12Resource *&pool : move_pools)
					pool = create_buffer(1 << 20, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
			}
			if (f == 500) {
				ID3D12Resource *from = meshes[TEST_A].vb[0];
				transition(list, from, vb_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
				list->CopyBufferRegion(move_pools[0], 65792, from, 0, bytes);
				transition(list, from, D3D12_RESOURCE_STATE_COPY_SOURCE, vb_state);
				transition(list, move_pools[0], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
				view->BufferLocation = move_pools[0]->GetGPUVirtualAddress() + 65792;
			} else if (f == 600) {
				transition(list, move_pools[0], vb_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
				list->CopyBufferRegion(move_pools[1], 256, move_pools[0], 65792, bytes);
				transition(list, move_pools[0], D3D12_RESOURCE_STATE_COPY_SOURCE, vb_state);
				transition(list, move_pools[1], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
				view->BufferLocation = move_pools[1]->GetGPUVirtualAddress() + 256;
			} else if (f == 700) {
				transition(list, move_pools[1], vb_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
				list->CopyResource(move_pools[2], move_pools[1]);
				transition(list, move_pools[1], D3D12_RESOURCE_STATE_COPY_SOURCE, vb_state);
				transition(list, move_pools[2], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
				view->BufferLocation = move_pools[2]->GetGPUVirtualAddress() + 256;
			} else {
				transition(list, move_pools[2], vb_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
				transition(list, move_pools[0], vb_state, D3D12_RESOURCE_STATE_COPY_DEST);
				list->CopyBufferRegion(move_pools[0], 131072, move_pools[2], 256, bytes / 2);
				list->CopyBufferRegion(move_pools[0], 131072 + bytes / 2, move_pools[2], 256 + bytes / 2, bytes / 2);
				transition(list, move_pools[2], D3D12_RESOURCE_STATE_COPY_SOURCE, vb_state);
				transition(list, move_pools[0], D3D12_RESOURCE_STATE_COPY_DEST, vb_state);
				view->BufferLocation = move_pools[0]->GetGPUVirtualAddress() + 131072;
			}
		}

		if (rereach && f >= warmup && f % 8 == 0) {
			UINT plain = (UINT)scene_parts.size();
			for (i = 0; i < rereach && plain < mesh_count; i++) {
				// Not those whose vb0 is a dynamic or ring one
				UINT m = plain + (f / 8 * rereach + i) % (mesh_count - plain);
				if (m % 17 == 3 || m % 12 == 5)
					continue;
				Mesh *mesh = &meshes[m];
				UINT16 *indices;
				UINT64 at = ring_alloc(frame, INDICES * 2, (void**)&indices);
				UINT j, v;

				for (j = 0; j < INDICES / 6; j++) {
					const UINT16 quad[6] = { 0, 1, 2, 2, 1, 3 };
					for (v = 0; v < 6; v++)
						indices[j * 6 + v] = (UINT16)(j * 4 + quad[v]);
				}
				if (f / 8 / ((mesh_count - plain + rereach - 1) / rereach) & 1)
					std::swap(indices[0], indices[1]);
				transition(lists[0], mesh->ib, decay ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_INDEX_BUFFER,
					D3D12_RESOURCE_STATE_COPY_DEST);
				lists[0]->CopyBufferRegion(mesh->ib, 0, frame->ring, at, INDICES * 2);
				transition(lists[0], mesh->ib, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);
			}
		}

		// And buffers that come and go, placed in a heap made once. Creating a
		// committed buffer every frame cost 0.5 ms or more, mostly in a wait
		// of the D3D12 runtime on a GPU synchronization object, and the cost
		// differed between processes: two with the same DLL were up to 30%
		// apart in the ZZMI lockstep bench.
		for (i = 0; i < churn; i++) {
			static ID3D12Heap *transient_heap;
			static ID3D12Resource *transient[8][BACK_BUFFERS];
			const UINT64 slot_bytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
			ID3D12Resource **slot = &transient[i % 8][index];
			D3D12_RESOURCE_DESC desc = {};

			if (!transient_heap) {
				D3D12_HEAP_DESC heap_desc = {};
				heap_desc.SizeInBytes = slot_bytes * 8 * BACK_BUFFERS;
				heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
				heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
				CHECK(device->CreateHeap(&heap_desc, IID_PPV_ARGS(&transient_heap)));
			}
			if (*slot)
				(*slot)->Release();
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = 4096 + ((f + i) % 4) * 4096;
			desc.Height = 1;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			CHECK(device->CreatePlacedResource(transient_heap, slot_bytes * ((i % 8) * BACK_BUFFERS + index), &desc,
				D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(slot)));
		}

		if (offscreen)
			transition(lists[0], side_target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
		else
			transition(lists[0], back_buffers[index], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
		lists[0]->ClearRenderTargetView(target, clear, 0, NULL);
		if (layer_stencil)
			lists[0]->ClearDepthStencilView(depth_handle, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0, 0x50, 0, nullptr);
		else if (layers)
			lists[0]->ClearDepthStencilView(depth_handle, D3D12_CLEAR_FLAG_DEPTH, 0, 0, 0, nullptr);

		auto hidden = [&](UINT m) {
			return appear_frames && m < scene_parts.size() && scene_parts[m].group != visible_group;
		};
		UINT draws_per_pass = mesh_count - min(mesh_count, draw_from);
		if (cycle_pipelines && appear_frames)
			for (UINT m = draw_from; m < mesh_count && m < scene_parts.size(); ++m)
				draws_per_pass -= hidden(m);

		auto record_pass = [&](UINT pass, bool unrelated = false) {
			UINT which = pass < first_list_passes ? 0 : 1;
			ID3D12GraphicsCommandList *list = lists[which];
			ID3D12PipelineState *pipeline = NULL;
			size_t next_pipeline = size_t(pass) * draws_per_pass;
			UINT m;

			list->OMSetRenderTargets(1, &target, FALSE, layers ? &depth_handle : nullptr);
			if (layer_stencil)
				list->OMSetStencilRef(0x42);
			for (m = draw_from; m < mesh_count; m++) {
				Mesh *mesh = &meshes[m];
				if (hidden(m))
					continue;
				D3D12_VERTEX_BUFFER_VIEW views[3] = { mesh->views[0], mesh->views[1], mesh->views[2] };
				D3D12_CPU_DESCRIPTOR_HANDLE dest;
				D3D12_GPU_DESCRIPTOR_HANDLE table;
				void *data;
				float *constants;
				UINT64 at;
				UINT t;

				// A material per mesh: most draws come with a
				// pipeline state other than the one before. A
				// bundle starts without one, so it is given the
				// one before or, first in the pass, its own.
				if (cycle_pipelines)
					pipeline = pipelines[next_pipeline++ % pipelines.size()];
				else if (m % 4 != 3 || (bundle_state && !pipeline))
					pipeline = pipelines[(m * 5 + pass) % pipelines.size()];

				// What sets the state of the draw: the list, or a
				// bundle it executes
				ID3D12GraphicsCommandList *state = list, *bundle = NULL;
				if (bundle_state) {
					ID3D12GraphicsCommandList *&slot = frame->bundles[(size_t)pass * mesh_count + m];
					ID3D12PipelineState *initial = bundle_initial ? pipeline : NULL;
					if (slot)
						CHECK(slot->Reset(frame->bundle_allocators[which], initial));
					else
						CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, frame->bundle_allocators[which], initial, IID_PPV_ARGS(&slot)));
					state = bundle = slot;
					bundle->SetDescriptorHeaps(1, &gpu_heap);
					bundle->SetGraphicsRootSignature(root_signature);
					if (root_constants)
						bundle->SetGraphicsRoot32BitConstant(2, std::bit_cast<UINT>(1.f), 1);
					bundle->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				}

				if (bundle ? !bundle_initial : cycle_pipelines || m % 4 != 3)
					state->SetPipelineState(pipeline);

				// Positions a buffer uploaded this frame, or handed
				// out from the upload buffer of the frame. Not a scene
				// part's with slot=vb0: its positions carry the hash.
				bool hashed_vb0 = scene_on_vb0 && m < scene_parts.size();
				if (vb_views) {
					const UINT start = VIEW_SPACING / 2 + (f % VIEW_COUNT) * VIEW_SPACING;
					views[0].BufferLocation += start;
					views[0].SizeInBytes = VIEW_COUNT * VIEW_SPACING - start;
				} else if (m % 17 == 3 && DYNAMIC_UPLOADS && !hashed_vb0) {
					views[0].BufferLocation = dynamic_buffers[(m / 17) % DYNAMIC_UPLOADS]->GetGPUVirtualAddress();
				} else if (m % 12 == 5 && m / 12 < RING_VBS && !hashed_vb0) {
					at = ring_alloc(frame, VERTICES * 12, &data);
					float *positions = (float*)data;
					UINT v;

					for (v = 0; v < VERTICES; v++) {
						positions[v * 3 + 0] = ((v & 1) ? 0.2f : -0.2f);
						positions[v * 3 + 1] = ((v & 2) ? 0.2f : -0.2f) + (f % 8) * 0.01f;
						positions[v * 3 + 2] = 0.5f;
					}
					views[0].BufferLocation = frame->ring->GetGPUVirtualAddress() + at;
				}

				at = ring_alloc(frame, 256, &data);
				constants = (float*)data;
				constants[0] = -0.95f + (m % 25) * 0.078f;
				constants[1] = -0.9f + (m / 25) * 0.12f + pass * 0.02f;
				constants[2] = 0.035f;
				constants[3] = 0.05f;
				constants[4] = constants[5] = constants[6] = constants[7] = 1.0f;
				if (material_transfer) {
					const float scene[16] = {
						constants[2],0,0,0, 0,constants[3],0,0, 0,0,0.25f,0, constants[0],constants[1],0.5f,1
					};
					memcpy(constants, scene, sizeof(scene));
				} else if (material_dot || material_product) {
					std::fill_n(constants + 8, 32, 0.0f);
					constants[8] = constants[13] = constants[18] = constants[35] = 1;
					if (material_product > 1) {
						const unsigned row = 6;
						memcpy(constants + 24, &row, sizeof(row));
						constants[35] = 0;
						constants[39] = 1;
						if (material_product == 3)
							constants[21] = -0.125f;
					}
				} else if (material_translation) {
					std::fill_n(constants + 8, 8, 0.0f);
					constants[13] = 0.5f;
				} else if (material_matrix || material_view || material_outputs) {
					constants[8] = constants[9] = 0;
					constants[12] = constants[16] = 1;
					constants[13] = constants[17] = 2;
				}

				// The views of the material, copied to where the
				// shaders will find them
				UINT span = TABLE + (root_uav ? 1 : 0);
				UINT cursor = (gpu_cursor.fetch_add(1) % (GPU_HEAP_DESCRIPTORS / span)) * span;
				dest.ptr = gpu_cpu_start.ptr + (SIZE_T)cursor * view_size;
				table.ptr = gpu_start.ptr + (UINT64)cursor * view_size;
				device->CopyDescriptorsSimple(root_signature_gap ? 1 : 2, dest, { cpu_start.ptr + (SIZE_T)(mesh->texture % (TEXTURES - 1)) * view_size },
					D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				if (root_signature_gap)
					device->CopyDescriptorsSimple(1, { dest.ptr + 3 * (SIZE_T)view_size }, { cpu_start.ptr + (SIZE_T)(mesh->texture % (TEXTURES - 1) + 1) * view_size }, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				for (t = 2; !root_signature_gap && t < TABLE; t++) {
					device->CopyDescriptorsSimple(1, { dest.ptr + (SIZE_T)t * view_size },
						{ cpu_start.ptr + (SIZE_T)((mesh->texture + t) % TEXTURES) * view_size },
						D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				}
				if (root_uav) {
					D3D12_UNORDERED_ACCESS_VIEW_DESC empty = {};
					empty.Format = DXGI_FORMAT_R32_UINT;
					empty.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
					empty.Buffer.NumElements = WIDTH * HEIGHT;
					device->CreateUnorderedAccessView(game_uav_buffer, NULL, &empty, { dest.ptr + (SIZE_T)TABLE * view_size });
				}

				state->IASetVertexBuffers(0, 3, views);
				auto indices = mesh->index_view;
				if (ib_views)
					indices.SizeInBytes = (INDICES + f % VIEW_COUNT) * sizeof(UINT16);
				state->IASetIndexBuffer(&indices);
				state->SetGraphicsRootConstantBufferView(0, frame->ring->GetGPUVirtualAddress() + at);
				if (!unset_srv_table)
					state->SetGraphicsRootDescriptorTable(1, table);
				if (bundle_draws)
					bundle->DrawIndexedInstanced(mesh->count, 1, mesh->first, 0, 0);
				if (bundle) {
					CHECK(bundle->Close());
					list->ExecuteBundle(bundle);
				}
				if (layer_delay) {
					const UINT phase = unrelated ? 4 : pass * draws_per_pass + m - draw_from + 1;
					if (phase == 2)
						list->ClearDepthStencilView(depth_handle, D3D12_CLEAR_FLAG_DEPTH, 0, 0, 0, nullptr);
					list->DrawIndexedInstanced(mesh->count, 1, mesh->first, 0, phase);
					if (phase == 2)
						list->DrawIndexedInstanced(6, 1, 18, 0, 3);
				} else if (layer_render_pass) {
					ID3D12GraphicsCommandList4 *pass_list;
					CHECK(list->QueryInterface(IID_PPV_ARGS(&pass_list)));
					D3D12_RENDER_PASS_RENDER_TARGET_DESC color = { target };
					color.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
					color.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
					D3D12_RENDER_PASS_DEPTH_STENCIL_DESC depth = { depth_handle };
					depth.DepthBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
					depth.DepthEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
					depth.StencilBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
					depth.StencilEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS;
					pass_list->BeginRenderPass(1, &color, &depth, D3D12_RENDER_PASS_FLAG_NONE);
					pass_list->DrawIndexedInstanced(mesh->count, 1, mesh->first, 0, 0);
					pass_list->EndRenderPass();
					pass_list->Release();
				} else if (!bundle_draws)
					list->DrawIndexedInstanced(mesh->count, 1, mesh->first, 0, 0);
				if (between_draws_fixture && !pass && m == TEST_TEXTURE)
					write_bc5_mip(list, 0);
			}
		};

		const bool sequential_layers = layer_delay && passes == 2;
		const UINT64 side_start = 3ull * f;
		auto submit_first = [&] {
			if (side) {
				if (!side_queue) {
					D3D12_COMMAND_QUEUE_DESC desc = {};
					desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
					CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&side_queue)));
					CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&side_fence)));
					CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&side_cpu_fence)));
				}
				if (layer_delay)
					CHECK(side_queue->Wait(fence, fence_value));
				CHECK(side_queue->Wait(side_cpu_fence, f));
				CHECK(side_queue->Signal(side_fence, side_start));
				CHECK(queue->Wait(side_fence, side_start));
				side_queue->ExecuteCommandLists(1, (ID3D12CommandList**)&lists[0]);
				CHECK(side_queue->Signal(side_fence, side_start + 1));
				if (!sequential_layers || !layer_late_wait)
					CHECK(queue->Wait(side_fence, side_start + 1));
				if (!sequential_layers)
					CHECK(side_cpu_fence->Signal(f));
			} else {
				queue->ExecuteCommandLists(1, (ID3D12CommandList**)&lists[0]);
			}
		};

		if (sequential_layers) {
			record_pass(0);
			CHECK(lists[0]->Close());
			submit_first();
			if (side && !layer_late_wait) {
				// The wait covers the layer capture but not this independent copy.
				reset_list(0);
				record_pass(0, true);
				CHECK(lists[0]->Close());
				side_queue->ExecuteCommandLists(1, (ID3D12CommandList**)&lists[0]);
				CHECK(side_queue->Signal(side_fence, side_start + 2));
			}
			record_pass(1);
			if (side) {
				CHECK(queue->Wait(side_fence, side_start + (layer_late_wait ? 1 : 2)));
				CHECK(side_cpu_fence->Signal(f));
			}
		} else if (threaded && passes > first_list_passes) {
			// The passes of the first list here and the others on a thread of their own, each to its list
			std::thread other([&] {
				for (UINT later = first_list_passes; later < passes; later++)
					record_pass(later);
			});
			for (pass = 0; pass < first_list_passes; pass++)
				record_pass(pass);
			other.join();
		} else {
			for (pass = 0; pass < passes; pass++)
				record_pass(pass);
		}

		if (probe_shader && f > 0)
			draw_probe_shader(lists[1]);
		if (offscreen && !scene_queue_mode) {
			transition(lists[1], side_target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
			transition(lists[1], back_buffers[index], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
			lists[1]->CopyResource(back_buffers[index], side_target);
			transition(lists[1], back_buffers[index], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
		} else if (scene_queue_mode) {
			transition(lists[1], side_target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
			CHECK(scene_copy_allocators[index]->Reset());
			CHECK(scene_copy_list->Reset(scene_copy_allocators[index], NULL));
			transition(scene_copy_list, back_buffers[index], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
			scene_copy_list->CopyResource(back_buffers[index], side_target);
			transition(scene_copy_list, back_buffers[index], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
			CHECK(scene_copy_list->Close());
		} else {
			transition(lists[1], back_buffers[index], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
		}
		for (auto *list : lists) {
			if (sequential_layers && list == lists[0])
				continue;
			if (split_fixture && (f + 1 < frame_count || list == lists[0])) {
				split.Flags = D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY;
				list->ResourceBarrier(1, &split);
			}
			if ((alias_fixture || unrelated_alias) && list == lists[1]) {
				D3D12_RESOURCE_BARRIER alias{};
				alias.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
				alias.Aliasing = {alias_pair[f % 2], alias_pair[1 - f % 2]};
				list->ResourceBarrier(1, &alias);
			}
			if (overwrite_fixture)
				write_bc5_mip(list, 0);
			if (late_top && list == lists[1])
				write_bc5_mip(list, 1, 0);
			CHECK(list->Close());
		}
		if (evict_test) {
			queue->ExecuteCommandLists(1, (ID3D12CommandList**)&empty_list);
			CHECK(device->MakeResident((UINT)evicted_buffers.size(), evicted_buffers.data()));
		}
		if (move_test && f == 1700)
			CHECK(queue->Wait(queue2_fence, 1));
		const UINT generated_before = deferred_generated / 2;
		start_generated(generated_before);
		finish_generated();
		const bool submit_together = !side && (alias_fixture || unrelated_alias || late_top);
		if (scene_queue_mode) {
			// After the copy of the frame before out of side_target
			CHECK(scene_queue->Wait(scene_fence, 2 * (UINT64)f));
			scene_queue->ExecuteCommandLists(1, (ID3D12CommandList**)&lists[0]);
		} else if (submit_together) {
			queue->ExecuteCommandLists(2, (ID3D12CommandList**)lists);
		} else if (!sequential_layers) {
			submit_first();
		}
		start_generated(deferred_generated - generated_before);
		finish_generated();
		deferred_generated = 0;
		if (move_test && f == 1800) {
			CHECK(queue->Signal(queue2_fence, 2));
			CHECK(queue2->Wait(queue2_fence, 2));
			queue2->ExecuteCommandLists(1, (ID3D12CommandList**)&queue2_list);
			CHECK(queue2->Signal(queue2_fence, 3));
			CHECK(queue->Wait(queue2_fence, 3));
		}
		if (scene_queue_mode) {
			scene_queue->ExecuteCommandLists(1, (ID3D12CommandList**)&lists[1]);
			CHECK(scene_queue->Signal(scene_fence, 2 * (UINT64)f + 1));
			CHECK(queue->Wait(scene_fence, 2 * (UINT64)f + 1));
			queue->ExecuteCommandLists(1, (ID3D12CommandList**)&scene_copy_list);
			CHECK(queue->Signal(scene_fence, 2 * (UINT64)f + 2));
		} else if (!submit_together) {
			queue->ExecuteCommandLists(1, (ID3D12CommandList**)&lists[1]);
		}
		if (move_test && f == 1700) {
			queue2->ExecuteCommandLists(1, (ID3D12CommandList**)&queue2_list);
			CHECK(queue2->Signal(queue2_fence, 1));
		}
		if (again_list && (f == 1600 || f == 1650))
			queue->ExecuteCommandLists(1, (ID3D12CommandList**)&again_list);
		if (move_list && (f == 1000 || f == 1100))
			queue->ExecuteCommandLists(1, (ID3D12CommandList**)&move_list);
		if (late_list && f == 1460)
			queue->ExecuteCommandLists(1, (ID3D12CommandList**)&late_list);
		if (move_test && f == 1950)
			queue->ExecuteCommandLists(1, (ID3D12CommandList**)&race_lists[1]);
		if (move_test && f == 1980)
			queue->ExecuteCommandLists(1, (ID3D12CommandList**)&race_lists[3]);

		if (between_draws_fixture)
			wait_for(signal());
		bool capture = std::binary_search(capture_frames.begin(), capture_frames.end(), f);
		if (capture || (dump && f == frame_count - 1)) {
			wait_for(signal());
			if (capture)
				printf("capture %u:\n", f);
			dump_back_buffer(f == frame_count - 1 ? dump : NULL, back_buffers[index]);
		}

		QueryPerformanceCounter(&t1);
		if (profile_present && f >= warmup)
			profiling = true;
		if (swap_chain->GetCurrentBackBufferIndex() != index && !index_mismatch_reported) {
			printf("frame %u drew to back buffer %u, its present shows %u\n", f, index, swap_chain->GetCurrentBackBufferIndex());
			index_mismatch_reported = true;
		}
		if (markers) {
			LatencyMarkerParams params = {};
			params.version = 88 | (1 << 16);
			params.frame_id = f;
			params.marker_type = 4; // PRESENT_START
			int status = set_latency_marker(device, &params);
			if (status && !marker_failure_reported) {
				printf("NvAPI_D3D_SetLatencyMarker at frame %u returned %d\n", f, status);
				marker_failure_reported = true;
			}
		}
		if (webui_probe && f == GENERATED_FROM + 1)
			printf("webui boundary %s\n", webui_probe("state"));
		CHECK(swap_chain->Present(0, DXGI_PRESENT_ALLOW_TEARING));
		if (webui_probe && f == GENERATED_FROM)
			printf("webui request %s\n", webui_probe(R"({"id":0,"seq":1})"));
		if (webui_probe && f == GENERATED_FROM + 1)
			printf("webui present %s\n", webui_probe("state"));
		if (wheel && f >= GENERATED_FROM && !check_wheel(hwnd, f - GENERATED_FROM + 1))
			return 1;
		if (interleave)
			deferred_generated = f >= GENERATED_FROM ? generated_presents : 0;
		else
			start_generated(f >= GENERATED_FROM ? generated_presents : 0);
		frame->fence = signal();
		if (profile_present)
			profiling = false;
		QueryPerformanceCounter(&t2);
		if (in_window >= 0) {
			if (in_window == 0) {
				appearances.push_back({ visible_group });
				DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
				if (adapter3 && SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
					appearances.back().vram = info.CurrentUsage;
					vram_budget = info.Budget;
				}
			}
			int slot = min(in_window, 3);
			appearances.back().ms[slot] += (t2.QuadPart - previous_end.QuadPart) * 1000.0 / freq.QuadPart;
			appearances.back().record[slot] += (t1.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart;
		}
		if (f >= warmup) {
			frame_ms.push_back((t2.QuadPart - previous_end.QuadPart) * 1000.0 / freq.QuadPart);
			record_ms.push_back((t1.QuadPart - t0.QuadPart) * 1000.0 / freq.QuadPart);
			present_ms.push_back((t2.QuadPart - t1.QuadPart) * 1000.0 / freq.QuadPart);
			if (lockstep.ends_block(f - warmup, f + 1 == frame_count)) {
				bool sampling = profiling;
				profiling = false;
				wait_for(signal());
				if (!lockstep.pass_turn(f + 1 == frame_count))
					return 1;
				profiling = sampling;
			}
		}
		previous_end = t2;
		InterlockedIncrement(&frames_done);

		if (f + 1 == warmup) {
			if (!lockstep.start())
				return 1;
			timed_load = machine_load_now();
			QueryPerformanceCounter(&previous_end);
			profiling = profile && !profile_present && !appear_frames;
		}
	}

	finish_generated();
	profiling = false;
	stop_profile();
	wait_for(signal());
	if (probe_shader) {
		D3D12_RESOURCE_DESC desc = probe_targets[0]->GetDesc();
		D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
		UINT rows = 0;
		UINT64 row_bytes = 0, total = 0;
		device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows, &row_bytes, &total);
		ID3D12Resource *readback = create_buffer(total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
		ID3D12CommandAllocator *allocator = NULL;
		ID3D12GraphicsCommandList *read_list = NULL;
		CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
		CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, NULL, IID_PPV_ARGS(&read_list)));
		transition(read_list, probe_targets[0], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
		D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
		dst.pResource = readback; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = footprint;
		src.pResource = probe_targets[0]; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		read_list->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
		CHECK(read_list->Close());
		queue->ExecuteCommandLists(1, (ID3D12CommandList**)&read_list);
		wait_for(signal());
		BYTE *mapped = NULL;
		CHECK(readback->Map(0, NULL, (void**)&mapped));
		UINT64 checksum = 14695981039346656037ull;
		for (UINT y = 0; y < rows; y++)
			for (UINT64 x = 0; x < row_bytes; x++)
				checksum = (checksum ^ mapped[footprint.Offset + y * footprint.Footprint.RowPitch + x]) * 1099511628211ull;
		printf("captured shader output %016llx\n", checksum);
		readback->Unmap(0, NULL);
		readback->Release(); read_list->Release(); allocator->Release();
	}
	if (profile) {
		report_profile();
	}

	if (appear_frames && !appearances.empty()) {
		report_appearances();
		print_other_processes_busy(timed_load);
	} else if (!frame_ms.empty()) {
		if (times_path && !lockstep.write_times(times_path, record_ms, &present_ms))
			return 1;
		double sum = 0;
		for (double ms : frame_ms)
			sum += ms;
		auto median = [](std::vector<double> &v) { std::sort(v.begin(), v.end()); return v[v.size() / 2]; };
		double frame_median = median(frame_ms);
		printf("%u draws a frame, %s: median %.3f ms, best tenth %.3f ms, mean %.3f ms a frame over %zu frames\n",
			mesh_count * passes, load_dll ? "with d3d11.dll" : "without", frame_median, frame_ms[frame_ms.size() / 10], sum / frame_ms.size(), frame_ms.size());
		printf("  of that recording and executing %.3f ms, presenting %.3f ms (medians)\n", median(record_ms), median(present_ms));
		if (lockstep.on())
			lockstep.print_other_processes_busy();
		else
			print_other_processes_busy(timed_load);
	}
	if (new_texture_count) {
		double ms = new_texture_ticks * 1000.0 / freq.QuadPart;
		printf("  new textures: %llu uploaded (%.1f MB of top mips%s), recording their copies %.3f ms in all, %.3f ms each, %.1f MB/s\n",
			new_texture_count, new_texture_bytes / 1048576.0, gpu_upload ? " from video memory" : "", ms, ms / new_texture_count,
			ms > 0 ? new_texture_bytes / 1048576.0 / (ms / 1000.0) : 0.0);
	}
	if (new_buffer_count) {
		double ms = new_buffer_ticks * 1000.0 / freq.QuadPart;
		printf("  new buffers: %llu uploaded (%.1f MB%s), recording their copies %.3f ms in all, %.3f ms each, %.1f MB/s\n",
			new_buffer_count, new_buffer_bytes / 1048576.0, gpu_upload ? " from video memory" : "", ms, ms / new_buffer_count,
			ms > 0 ? new_buffer_bytes / 1048576.0 / (ms / 1000.0) : 0.0);
	}
	if (markers) {
		LONG64 last_frame = -1;
		LONG calls = fake_marker_calls(&last_frame);
		printf("  markers: %ld PRESENT_START markers of %u frames reached nvapi64.dll, the last for frame %lld\n", calls, frame_count, last_frame);
	}
	if (contend)
		printf("  contend: %u rounds of making and releasing 80 MB\n", contend_rounds.load());
	if (scene_failures)
		printf("FAILED to give %u parts of the scene their hashes\n", scene_failures);
	if (debug)
		scene_failures += report_debug_errors();
	fflush(stdout);
	// The shim has threads of its own that are not worth shutting down
	ExitProcess(scene_failures ? 1 : 0);
}
