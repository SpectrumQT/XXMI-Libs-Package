// A D3D12 renderer that skins a mesh the way Unity does on D3D12: a compute
// dispatch reads vertices (t0), weights (t1) and bones (t2) and writes the
// skinned vertices (u0), as many as a root constant at b0 says. A draw then
// reads the skinned vertices as vb0 with the mesh's index buffer.
//
// The mod in run/Mods/skin (make_mod.py) replaces the mesh with its own,
// skinned there: the game mesh is a small square on the left, the mod's a
// wide bar on the right.
//
// skin.exe [frames=120] [nodll] [deform] [dump=file.bmp] [queuelife] [queuegone [rtss]] [devicelife] [second] [others=N] [second_at=N] [drawfirst] [unhashed] [reuse_at=N] [replace_at=N] [reupload_at=N] [fault_at=N] [stall_at=N] [rs11] [place] [noheap] [bindings]
// Prints what is drawn where the game's and the mod's meshes go. Exits with 1
// when D3D12 fails, an argument is unknown or a lifetime case goes wrong.
// queuelife: before that, does what RTSS did to ZZZ: holds a queue by an
// interface the queue proxy forwards, lets go of the proxy, then hands the
// proxy to D3D11On12CreateDevice (needs dx12_debug_layer for the interface).
// queuegone: an ordinary caller supplies a destroyed queue before and after
// Present, then supplies the first live queue after recreating the swap chain.
// rtss: queuegone with the calls made from RTSSHooks64.dll (rtss_hooks.cpp),
// as RTSS does: the destroyed queue is refused before Present and replaced by
// the presenting queue after it, and the first queue is replaced by the queue
// of the recreated swap chain (check.sh looks for that in the log).
// devicelife: the same with the device, before the one the frames use is made.
// second: another game mesh above the square, of as many vertices but with
// weights and indices of its own, which no mod is for.
// others=N: that mesh skinned and drawn N more times, each to a buffer of its
// own; prints the time recording and executing a frame took.
// second_at=N: the second mesh only from frame N on.
// drawfirst: each frame draws what the frame before skinned, then skins.
// nonindexed: draw six collinear vertices with the index buffer still bound.
// unhashed: the weights are copied into their buffers from other GPU
// buffers, so nothing could hash what is in them.
// reuse_at=N: until frame N the buffer the square is skinned to has the second
// mesh skinned to it and drawn with its indices instead.
// replace_at=N: the second mesh is skinned to a placed buffer and drawn with
// its indices; at frame N that buffer makes way for a larger one at the same
// address, which a mesh of 320 vertices is skinned to and drawn with the
// square's indices; from frame 2N the second mesh is skinned to a buffer of
// its own again and drawn where it was.
// reupload_at=N: at frame N the square's index buffer is written again by a copy
// from another GPU buffer, which nothing can hash, and at frame 2N by one from
// upload memory again, as a game that moves or streams in a mesh would.
// fault_at=N: at frame N the square is drawn from the address of a buffer that
// has been released, a page fault that removes the device; exits with 0 once
// it is removed, after giving dx12_dred time to write its report.
// stall_at=N: after frame N, with the window in front, presents nothing for
// 4 s, for dx12_stall_dump_seconds.
// second_shader_at=N: from frame N, draw the second mesh with the shader that reads b0.
// rs11: root signatures of version 1.1, as Unreal makes them, in place of 1.0.
// place: the draws' vertex shader adds a vector it reads from a root constant
// buffer (b0) to the positions, which is all zeros.
// noheap: unbinds descriptor heaps before drawing; the game's draw shaders
// use no descriptor tables, so only a mod's shaders can need a view heap.
// bindings: adds a 768-byte vertex constant buffer with distinct values in
// its 256-byte regions, and a pixel SRV at t0 for binding checks.
// skinmotion: alternate the bone position and publish a value in the draw's CBV.
// merged: rotate two skin outputs, with the previous pose at vb3 and a partial bone view.
// twopass: draw the square twice on the same list.

#include <windows.h>
#include "../common/window.h"
#include "../common/lod.h"
#include <d3d12.h>
#include <d3d11on12.h>
#include <dxgi1_6.h>
#include <cmath>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <wrl/client.h>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")

#define CHECK(x) do { HRESULT hr__ = (x); if (FAILED(hr__)) { printf("FAILED %s = 0x%08x at line %d\n", #x, (unsigned)hr__, __LINE__); fflush(stdout); ExitProcess(1); } } while (0)

static const UINT WIDTH = 640, HEIGHT = 360, BACK_BUFFERS = 3;
// A grid of GX x GY vertices, the square of the game
static const UINT GX = 20, GY = 15, GAME_VERTICES = GX * GY;
static const UINT GAME_INDICES = (GX - 1) * (GY - 1) * 6;

struct Vertex { float p[3], n[3], t[4]; };
struct Weight { float w[4]; UINT i[4]; };

static ID3D12Device *device;
static ID3D12CommandQueue *queue;
static IDXGISwapChain3 *swap_chain;
static ID3D12Resource *back_buffers[BACK_BUFFERS];
static ID3D12DescriptorHeap *rtv_heap, *gpu_heap;
static UINT rtv_size, view_size;
static ID3D12Fence *fence;
static HANDLE fence_event;
static UINT64 fence_value;

static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
	if (message == WM_DESTROY) {
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(hwnd, message, wparam, lparam);
}

static ID3D12Resource* create_buffer(UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state, bool uav = false)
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
	desc.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
	CHECK(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, NULL, IID_PPV_ARGS(&resource)));
	return resource;
}

static void transition(ID3D12GraphicsCommandList *list, ID3D12Resource *resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER barrier = {};

	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = resource;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = before;
	barrier.Transition.StateAfter = after;
	list->ResourceBarrier(1, &barrier);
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

static std::vector<char> read_file(const char *name)
{
	char path[MAX_PATH], *slash;
	std::vector<char> data;
	FILE *f;

	GetModuleFileNameA(NULL, path, MAX_PATH);
	slash = strrchr(path, '\\');
	strcpy_s(slash + 1, MAX_PATH - (slash + 1 - path), name);
	if (fopen_s(&f, path, "rb")) {
		printf("cannot read %s\n", path);
		ExitProcess(1);
	}
	fseek(f, 0, SEEK_END);
	data.resize(ftell(f));
	fseek(f, 0, SEEK_SET);
	fread(data.data(), 1, data.size(), f);
	fclose(f);
	return data;
}

// Uploads data to a default heap buffer of exactly that size
static ID3D12Resource* upload(ID3D12GraphicsCommandList *list, std::vector<ID3D12Resource*> *staging, const void *data, UINT64 bytes,
		D3D12_RESOURCE_STATES state)
{
	ID3D12Resource *buffer = create_buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
	ID3D12Resource *source = create_buffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
	void *cpu;

	CHECK(source->Map(0, NULL, &cpu));
	memcpy(cpu, data, bytes);
	source->Unmap(0, NULL);
	list->CopyBufferRegion(buffer, 0, source, 0, bytes);
	transition(list, buffer, D3D12_RESOURCE_STATE_COPY_DEST, state);
	staging->push_back(source);
	return buffer;
}

// The same, but filled by a copy from another default heap buffer
static ID3D12Resource* upload_unhashed(ID3D12GraphicsCommandList *list, std::vector<ID3D12Resource*> *staging, const void *data,
		UINT64 bytes, D3D12_RESOURCE_STATES state)
{
	ID3D12Resource *source = upload(list, staging, data, bytes, D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12Resource *buffer = create_buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);

	list->CopyBufferRegion(buffer, 0, source, 0, bytes);
	transition(list, buffer, D3D12_RESOURCE_STATE_COPY_DEST, state);
	staging->push_back(source);
	return buffer;
}

static bool signature_1_1;

static ID3D12RootSignature* root_signature(const D3D12_ROOT_SIGNATURE_DESC *desc)
{
	ID3DBlob *blob = NULL, *errors = NULL;
	ID3D12RootSignature *signature;
	D3D12_VERSIONED_ROOT_SIGNATURE_DESC versioned = {};
	std::vector<D3D12_ROOT_PARAMETER1> parameters(desc->NumParameters);
	std::vector<std::vector<D3D12_DESCRIPTOR_RANGE1>> ranges(desc->NumParameters);
	HRESULT hr;

	for (UINT i = 0; i < desc->NumParameters; i++) {
		const D3D12_ROOT_PARAMETER &from = desc->pParameters[i];

		parameters[i].ParameterType = from.ParameterType;
		parameters[i].ShaderVisibility = from.ShaderVisibility;
		if (from.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS) {
			parameters[i].Constants = from.Constants;
		} else if (from.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
			for (UINT j = 0; j < from.DescriptorTable.NumDescriptorRanges; j++) {
				const D3D12_DESCRIPTOR_RANGE &range = from.DescriptorTable.pDescriptorRanges[j];

				ranges[i].push_back({ range.RangeType, range.NumDescriptors, range.BaseShaderRegister, range.RegisterSpace,
					D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, range.OffsetInDescriptorsFromTableStart });
			}
			parameters[i].DescriptorTable = { (UINT)ranges[i].size(), ranges[i].data() };
		} else {
			parameters[i].Descriptor = { from.Descriptor.ShaderRegister, from.Descriptor.RegisterSpace,
				D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE };
		}
	}
	versioned.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
	versioned.Desc_1_1 = { desc->NumParameters, parameters.data(), desc->NumStaticSamplers, desc->pStaticSamplers, desc->Flags };
	hr = signature_1_1 ? D3D12SerializeVersionedRootSignature(&versioned, &blob, &errors)
		: D3D12SerializeRootSignature(desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors);
	if (FAILED(hr)) {
		printf("root signature: %s\n", errors ? (const char*)errors->GetBufferPointer() : "?");
		ExitProcess(1);
	}
	CHECK(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&signature)));
	blob->Release();
	return signature;
}

static void check_picture(ID3D12Resource *back_buffer, const char *dump, bool split)
{
	D3D12_RESOURCE_DESC desc = back_buffer->GetDesc();
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
	D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
	ID3D12CommandAllocator *allocator;
	ID3D12GraphicsCommandList *list;
	ID3D12Resource *readback;
	UINT64 bytes;
	BYTE *data;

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
	// In NDC: the game's square spans x -0.8..-0.2, the mod's bar (static)
	// x 0.1..0.5, and shifted by its compute shader x 0.5..0.9. The mod's
	// vertices drawn with the game's indices reach its lower rows only.
	struct { const char *name; float x, y; bool split_only; } spots[] = {
		{ "game square", -0.5f, 0.0f },
		{ "mod bar where it is in its file", 0.3f, 0.0f },
		{ "mod bar, its lower rows", 0.3f, -0.15f },
		{ "mod bar where its compute shader moves it", 0.7f, 0.0f },
		{ "animated bar lower band", 0.71f, -0.15f, true },
		{ "animated bar between bands", 0.71f, -0.08f, true },
		{ "  ... with the game's vertices: count wrong", 0.7f, 0.6f },
		{ "  ... with the game's vertices: stride wrong", 0.7f, -0.6f },
		{ "  ... with the game's vertices: data wrong", 0.7f, 0.3f },
		{ "second game square", -0.5f, 0.65f },
		{ "mod bar moved by rigid bone", 0.3f, 0.8f },
		{ "mod bar moved by its compute shader at the second bone position", 0.7f, 0.85f },
	};
	for (auto &spot : spots) {
		if (spot.split_only && !split)
			continue;
		UINT px = (UINT)((spot.x * 0.5f + 0.5f) * WIDTH), py = (UINT)((1.0f - (spot.y * 0.5f + 0.5f)) * HEIGHT);
		const BYTE *p = data + (UINT64)py * footprint.Footprint.RowPitch + px * 4;
		bool drawn = !(p[0] < 40 && p[1] < 40 && p[2] < 60);

		printf("  %-44s %s (%u,%u,%u)\n", spot.name, drawn ? "DRAWN" : "empty", p[0], p[1], p[2]);
	}
	if (dump) {
		FILE *f;
		if (!fopen_s(&f, dump, "wb")) {
			BITMAPFILEHEADER file = {};
			BITMAPINFOHEADER info = {};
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
			for (UINT y = 0; y < HEIGHT; y++) {
				for (UINT x = 0; x < WIDTH; x++) {
					const BYTE *p = data + (UINT64)y * footprint.Footprint.RowPitch + x * 4;
					BYTE bgra[4] = { p[2], p[1], p[0], 255 };
					fwrite(bgra, 4, 1, f);
				}
			}
			fclose(f);
		}
	}
	readback->Unmap(0, NULL);
	readback->Release();
	list->Release();
	allocator->Release();
}

typedef HRESULT (*RtssCreateOn12)(PFN_D3D11ON12_CREATE_DEVICE create, IUnknown *device, UINT flags,
	const D3D_FEATURE_LEVEL *levels, UINT level_count, IUnknown *const *queues, UINT queue_count, UINT node_mask,
	ID3D11Device **on12, ID3D11DeviceContext **context, D3D_FEATURE_LEVEL *chosen);
static PFN_D3D11ON12_CREATE_DEVICE on12_direct;
static RtssCreateOn12 on12_from_rtss;

static HRESULT WINAPI create_on12_as_rtss(IUnknown *device, UINT flags, const D3D_FEATURE_LEVEL *levels, UINT level_count,
	IUnknown *const *queues, UINT queue_count, UINT node_mask, ID3D11Device **on12, ID3D11DeviceContext **context,
	D3D_FEATURE_LEVEL *chosen)
{
	return on12_from_rtss(on12_direct, device, flags, levels, level_count, queues, queue_count, node_mask, on12, context, chosen);
}

#include "rays.h"

int main(int argc, char **argv)
{
	UINT frame_count = 120, i, f;
	bool load_dll = true, deform = false, queue_life = false, queue_gone = false, rtss = false, device_life = false, second = false;
	UINT others = 0, second_at = 0, reuse_at = 0, replace_at = 0, reupload_at = 0, fault_at = 0, stall_at = 0;
	UINT second_shader_at = 0;
	bool draw_first = false, nonindexed = false, unhashed = false, place_vector = false, no_heap = false, bindings = false, rigid = false, unused_blend = false;
	bool skin_motion = false, merged = false, root_bones = false, two_pass = false, uv = false, shared_ib = false;
	bool shared_weights = false, conflicting_uv = false, split_skin = false, skin_queue = false, rotate = false;
	bool unused_uv = false, discard_uv = false, submit_uv = false, partial_uv = false;
	bool lod_parts = false, lod_compact = false, lod_split = false;
	UINT lod_base = 0;
	bool lod_instance = false, sparse_palette = false;
	bool rays = false, private_rays = false, palette_rays = false, visibility_rays = false, partial_blas = false;
	bool registration = false, short_indices = false, toggle_pose = false, search_hits = false, alias_texture = false, written_deltas = false;
	bool pause_rays = false, warmup_rays = false;
	bool raster_pose = false, raster_guards = false, trace_parts = false, trace_surface = false;
	UINT delayed_presents = 0;
	bool visibility_table = false, late_scene = false, indirect_visibility = false;
	bool multiple_rows = false, share_after_close = false;
	bool split_visibility = false, native_parts = false, joined_parts = false, split_blas = false, dual_blas = false, auxiliary = false, barrier_prefix = false;
	bool separate_build = false, repeat_scene = false;
	bool overwrite_part = false, indirect_overwrite = false, indirect_unused = false;
	const char *dump = NULL;
	HMODULE dll = NULL;

	for (int a = 1; a < argc; a++) {
		if (!strncmp(argv[a], "frames=", 7)) frame_count = atoi(argv[a] + 7);
		else if (!strncmp(argv[a], "dump=", 5)) dump = argv[a] + 5;
		else if (!strcmp(argv[a], "nodll")) load_dll = false;
		else if (!strcmp(argv[a], "lod_parts")) lod_parts = true;
		else if (!strcmp(argv[a], "lod_compact")) lod_compact = true;
		else if (!strcmp(argv[a], "lod_split")) lod_split = true;
		else if (!strcmp(argv[a], "lod_shifted")) lod_base = 3;
		else if (!strcmp(argv[a], "lod_instance")) lod_instance = true;
		else if (!strcmp(argv[a], "sparse_palette")) sparse_palette = true;
		else if (!strcmp(argv[a], "rays")) rays = true;
		else if (!strcmp(argv[a], "private_rays")) private_rays = true;
		else if (!strcmp(argv[a], "registration")) private_rays = registration = true;
		else if (!strcmp(argv[a], "warmup_rays")) warmup_rays = true;
		else if (!strcmp(argv[a], "pause_rays")) pause_rays = true;
		else if (!strcmp(argv[a], "raster_guards")) raster_guards = true;
		else if (!strcmp(argv[a], "raster_pose")) private_rays = raster_pose = true;
		else if (!strncmp(argv[a], "delayed_presents=", 17)) delayed_presents = atoi(argv[a] + 17);
		else if (!strcmp(argv[a], "short_indices")) short_indices = true;
		else if (!strcmp(argv[a], "toggle_pose")) toggle_pose = true;
		else if (!strcmp(argv[a], "written_deltas")) written_deltas = true;
		else if (!strcmp(argv[a], "palette_rays")) private_rays = palette_rays = true;
		else if (!strcmp(argv[a], "search_hits")) search_hits = true;
		else if (!strcmp(argv[a], "alias_texture")) alias_texture = true;
		else if (!strcmp(argv[a], "visibility_rays")) visibility_rays = true;
		else if (!strcmp(argv[a], "partial_blas")) partial_blas = true;
		else if (!strcmp(argv[a], "visibility_table")) visibility_table = true;
		else if (!strcmp(argv[a], "late_scene")) late_scene = true;
		else if (!strcmp(argv[a], "indirect_visibility")) indirect_visibility = true;
		else if (!strcmp(argv[a], "multiple_rows")) multiple_rows = true;
		else if (!strcmp(argv[a], "trace_parts")) trace_parts = true;
		else if (!strcmp(argv[a], "trace_surface")) trace_surface = true;
		else if (!strcmp(argv[a], "share_after_close")) share_after_close = true;
		else if (!strcmp(argv[a], "split_visibility")) split_visibility = true;
		else if (!strcmp(argv[a], "separate_build")) separate_build = true;
		else if (!strcmp(argv[a], "repeat_scene")) separate_build = repeat_scene = true;
		else if (!strcmp(argv[a], "native_parts")) native_parts = true;
		else if (!strcmp(argv[a], "split_blas")) split_blas = true;
		else if (!strcmp(argv[a], "dual_blas")) dual_blas = true;
		else if (!strcmp(argv[a], "auxiliary")) auxiliary = true;
		else if (!strcmp(argv[a], "joined_parts")) joined_parts = true;
		else if (!strcmp(argv[a], "barrier_prefix")) barrier_prefix = true;
		else if (!strcmp(argv[a], "overwrite_part")) overwrite_part = true;
		else if (!strcmp(argv[a], "indirect_overwrite")) indirect_overwrite = true;
		else if (!strcmp(argv[a], "indirect_unused")) indirect_unused = second = true;
		else if (!strcmp(argv[a], "deform")) deform = true;
		else if (!strcmp(argv[a], "queuelife")) queue_life = true;
		else if (!strcmp(argv[a], "devicelife")) device_life = true;
		else if (!strcmp(argv[a], "queuegone")) queue_gone = true;
		else if (!strcmp(argv[a], "rtss")) rtss = true;
		else if (!strcmp(argv[a], "second")) second = true;
		else if (!strncmp(argv[a], "others=", 7)) others = atoi(argv[a] + 7);
		else if (!strncmp(argv[a], "second_at=", 10)) second_at = atoi(argv[a] + 10);
		else if (!strcmp(argv[a], "drawfirst")) draw_first = true;
		else if (!strcmp(argv[a], "nonindexed")) nonindexed = true;
		else if (!strcmp(argv[a], "unhashed")) unhashed = true;
		else if (!strncmp(argv[a], "reuse_at=", 9)) reuse_at = atoi(argv[a] + 9);
		else if (!strncmp(argv[a], "replace_at=", 11)) replace_at = atoi(argv[a] + 11);
		else if (!strncmp(argv[a], "reupload_at=", 12)) reupload_at = atoi(argv[a] + 12);
		else if (!strncmp(argv[a], "fault_at=", 9)) fault_at = atoi(argv[a] + 9);
		else if (!strncmp(argv[a], "stall_at=", 9)) stall_at = atoi(argv[a] + 9);
		else if (!strncmp(argv[a], "second_shader_at=", 17)) second_shader_at = atoi(argv[a] + 17);
		else if (!strcmp(argv[a], "rs11")) signature_1_1 = true;
		else if (!strcmp(argv[a], "place")) place_vector = true;
		else if (!strcmp(argv[a], "noheap")) no_heap = true;
		else if (!strcmp(argv[a], "bindings")) bindings = place_vector = true;
		else if (!strcmp(argv[a], "rigid")) rigid = true;
		else if (!strcmp(argv[a], "unusedblend")) unused_blend = true;
		else if (!strcmp(argv[a], "skinmotion")) skin_motion = place_vector = true;
		else if (!strcmp(argv[a], "merged")) merged = skin_motion = true;
		else if (!strcmp(argv[a], "rootbones")) root_bones = true;
		else if (!strcmp(argv[a], "twopass")) two_pass = true;
		else if (!strcmp(argv[a], "uv")) uv = true;
		else if (!strcmp(argv[a], "sharedweights")) shared_weights = second = true;
		else if (!strcmp(argv[a], "conflictinguv")) conflicting_uv = uv = true;
		else if (!strcmp(argv[a], "unuseduv")) unused_uv = uv = true;
		else if (!strcmp(argv[a], "discarduv")) discard_uv = split_skin = uv = true;
		else if (!strcmp(argv[a], "submituv")) submit_uv = split_skin = uv = true;
		else if (!strcmp(argv[a], "partialuv")) partial_uv = uv = true;
		else if (!strcmp(argv[a], "splitskin")) split_skin = true;
		else if (!strcmp(argv[a], "skinqueue")) skin_queue = true;
		else if (!strcmp(argv[a], "rotate")) rotate = true;
		else if (!strcmp(argv[a], "sameib")) shared_ib = true;
		else {
			printf("unknown argument %s\n", argv[a]);
			return 1;
		}
	}

	if (load_dll) {
		wchar_t path[MAX_PATH];

		GetModuleFileNameW(NULL, path, MAX_PATH);
		wcscpy_s(wcsrchr(path, L'\\') + 1, 16, L"d3d11.dll");
		if (!(dll = LoadLibraryW(path))) {
			printf("could not load %ls: %lu\n", path, GetLastError());
			return 1;
		}
	}

	WNDCLASSW window_class = {};
	window_class.lpfnWndProc = window_proc;
	window_class.hInstance = GetModuleHandleW(NULL);
	window_class.lpszClassName = L"SkinHarness";
	RegisterClassW(&window_class);
	RECT rect = { 0, 0, (LONG)WIDTH, (LONG)HEIGHT };
	AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
	HWND hwnd = CreateWindowW(L"SkinHarness", L"SkinHarness", WS_OVERLAPPEDWINDOW, 50, 50, rect.right - rect.left,
		rect.bottom - rect.top, NULL, NULL, window_class.hInstance, NULL);
	show_harness_window(hwnd, stall_at != 0);

	IDXGIFactory4 *factory;
	IDXGISwapChain1 *swap_chain1;
	CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));

	if (device_life) {
		PFN_D3D11ON12_CREATE_DEVICE create_on12 = (PFN_D3D11ON12_CREATE_DEVICE)GetProcAddress(
			dll ? dll : LoadLibraryW(L"d3d11.dll"), "D3D11On12CreateDevice");
		D3D12_COMMAND_QUEUE_DESC desc = {};
		ID3D12Device *short_lived, *real;
		ID3D12CommandQueue *real_queue;
		IUnknown *held = NULL;

		CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&short_lived)));
		// Forwarded by the proxy: the original device, whose queues are not
		// proxies either
		CHECK(short_lived->QueryInterface(__uuidof(ID3D12DebugDevice), (void**)&held));
		CHECK(held->QueryInterface(IID_PPV_ARGS(&real)));
		CHECK(real->CreateCommandQueue(&desc, IID_PPV_ARGS(&real_queue)));
		short_lived->Release();
		for (i = 0; i < 4; i++) {
			IUnknown *queues[] = { real_queue };
			ID3D11Device *on12;

			CHECK(create_on12(short_lived, 0, NULL, 0, queues, 1, 0, &on12, NULL, NULL));
			on12->Release();
		}
		real_queue->Release();
		real->Release();
		held->Release();
		printf("devicelife: D3D11On12CreateDevice took the device 4 times after the proxy was let go of\n");
		fflush(stdout);
	}

	CHECK(D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
	D3D12_COMMAND_QUEUE_DESC queue_desc = {};
	queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));

	if (queue_life) {
		PFN_D3D11ON12_CREATE_DEVICE create_on12 = (PFN_D3D11ON12_CREATE_DEVICE)GetProcAddress(
			dll ? dll : LoadLibraryW(L"d3d11.dll"), "D3D11On12CreateDevice");
		ID3D12CommandQueue *short_lived;
		IUnknown *held = NULL;

		CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&short_lived)));
		CHECK(short_lived->QueryInterface(__uuidof(ID3D12DebugCommandQueue), (void**)&held));
		short_lived->Release();
		for (i = 0; i < 4; i++) {
			IUnknown *queues[] = { short_lived };
			ID3D11Device *on12;

			CHECK(create_on12(device, 0, NULL, 0, queues, 1, 0, &on12, NULL, NULL));
			on12->Release();
		}
		held->Release();
		printf("queuelife: D3D11On12CreateDevice took the queue 4 times after the proxy was let go of\n");
		fflush(stdout);
	}

	PFN_D3D11ON12_CREATE_DEVICE create_on12 = NULL;
	ID3D12CommandQueue *gone = NULL;
	if (queue_gone) {
		ID3D11Device *on12 = NULL;
		IUnknown *queues[1];
		HRESULT hr;

		create_on12 = (PFN_D3D11ON12_CREATE_DEVICE)GetProcAddress(
			dll ? dll : LoadLibraryW(L"d3d11.dll"), "D3D11On12CreateDevice");
		if (rtss) {
			wchar_t path[MAX_PATH];
			GetModuleFileNameW(NULL, path, MAX_PATH);
			wchar_t *name = wcsrchr(path, L'\\') + 1;
			wcscpy_s(name, path + MAX_PATH - name, L"RTSSHooks64.dll");
			// By its path: a running RTSS puts its own RTSSHooks64.dll into
			// this process, which LoadLibraryW of the name alone would return
			HMODULE hooks = LoadLibraryW(path);
			on12_direct = create_on12;
			on12_from_rtss = hooks ? (RtssCreateOn12)GetProcAddress(hooks, "create_on12") : NULL;
			if (!on12_from_rtss) {
				printf("queuegone: %ls or its create_on12 was not found (error %lu)\n", path, GetLastError());
				return 1;
			}
			create_on12 = create_on12_as_rtss;
		}
		CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&gone)));
		gone->Release();

		// Nothing else may be made where the proxy was, or a live object
		// there would be refused as the destroyed one
		for (size_t size = 16; size <= 256; size += 8) {
			void *blocks[64];

			for (int i = 0; i < 64; i++)
				blocks[i] = malloc(size);
			for (int i = 0; i < 64; i++) {
				if (blocks[i] == (void*)gone) {
					printf("queuegone: an allocation of %zu bytes took the destroyed queue's address\n", size);
					return 1;
				}
			}
			for (int i = 0; i < 64; i++)
				free(blocks[i]);
		}

		queues[0] = gone;
		hr = create_on12(device, 0, NULL, 0, queues, 1, 0, &on12, NULL, NULL);
		printf("queuegone: D3D11On12CreateDevice with a destroyed queue returned 0x%x%s\n", hr,
			hr == E_INVALIDARG && !on12 ? "" : " (expected 0x80070057 and no device)");
		fflush(stdout);
		if (hr != E_INVALIDARG || on12)
			return 1;

		// Queues made afterwards are alive and taken, whatever address
		// they got
		for (int i = 0; i < 8; i++) {
			ID3D12CommandQueue *alive;

			CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&alive)));
			queues[0] = alive;
			hr = create_on12(device, 0, NULL, 0, queues, 1, 0, &on12, NULL, NULL);
			if (FAILED(hr) || !on12 || alive == gone) {
				printf("queuegone: a live queue %p was refused or took the destroyed one's address (0x%x)\n", alive, hr);
				return 1;
			}
			on12->Release();
			on12 = NULL;
			alive->Release();
		}
		printf("queuegone: 8 live queues made afterwards were taken\n");
		fflush(stdout);
	}

	DXGI_SWAP_CHAIN_DESC1 swap_desc = {};
	swap_desc.Width = WIDTH;
	swap_desc.Height = HEIGHT;
	swap_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	swap_desc.SampleDesc.Count = 1;
	swap_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	swap_desc.BufferCount = BACK_BUFFERS;
	swap_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	CHECK(factory->CreateSwapChainForHwnd(queue, hwnd, &swap_desc, NULL, NULL, &swap_chain1));
	CHECK(swap_chain1->QueryInterface(IID_PPV_ARGS(&swap_chain)));

	D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {};
	rtv_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	view_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	heap_desc.NumDescriptors = BACK_BUFFERS;
	CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&rtv_heap)));
	heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
	heap_desc.NumDescriptors = 1024;
	heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
	CHECK(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&gpu_heap)));
	D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
	for (i = 0; i < BACK_BUFFERS; i++) {
		CHECK(swap_chain->GetBuffer(i, IID_PPV_ARGS(&back_buffers[i])));
		device->CreateRenderTargetView(back_buffers[i], NULL, { rtv.ptr + i * rtv_size });
	}
	CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
	fence_event = CreateEventW(NULL, FALSE, FALSE, NULL);

	D3D12_DESCRIPTOR_RANGE ranges[3] = {};
	ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
	ranges[0].NumDescriptors = root_bones ? 2 : 3;
	ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
	ranges[1].NumDescriptors = 1;
	ranges[1].OffsetInDescriptorsFromTableStart = 3;
	ranges[2] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 1, 0, 8};
	D3D12_ROOT_PARAMETER skin_parameters[3] = {};
	skin_parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	skin_parameters[0].Constants.Num32BitValues = 1;
	skin_parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	skin_parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	skin_parameters[1].DescriptorTable.NumDescriptorRanges = indirect_unused ? 3 : 2;
	skin_parameters[1].DescriptorTable.pDescriptorRanges = ranges;
	skin_parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
	skin_parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	skin_parameters[2].Descriptor.ShaderRegister = 2;
	D3D12_ROOT_SIGNATURE_DESC skin_signature_desc = {};
	skin_signature_desc.NumParameters = root_bones ? 3 : 2;
	skin_signature_desc.pParameters = skin_parameters;
	ID3D12RootSignature *skin_signature = root_signature(&skin_signature_desc);
	std::vector<char> skin_cs = read_file(merged ? "skin_merged_cs.cso" : rigid ? "skin_rigid_cs.cso" : "skin_cs.cso");
	D3D12_COMPUTE_PIPELINE_STATE_DESC skin_pso_desc = {};
	skin_pso_desc.pRootSignature = skin_signature;
	skin_pso_desc.CS = { skin_cs.data(), skin_cs.size() };
	ID3D12PipelineState *skin_pso;
	CHECK(device->CreateComputePipelineState(&skin_pso_desc, IID_PPV_ARGS(&skin_pso)));

	D3D12_ROOT_PARAMETER draw_parameters[3] = {};
	draw_parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
	draw_parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
	D3D12_DESCRIPTOR_RANGE draw_srv = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
	draw_parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	draw_parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	draw_parameters[1].DescriptorTable = { 1, &draw_srv };
	D3D12_ROOT_SIGNATURE_DESC draw_signature_desc = {};
	draw_signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
	draw_signature_desc.NumParameters = bindings ? 2 : place_vector ? 1 : 0;
	draw_signature_desc.pParameters = draw_parameters;
	Dx12Ray::VertexStream captured{};
	HitTexture texture;
	CacheFrame cache_frame;
	cache_frame.guards = raster_guards;
	if (private_rays) {
		UINT count = UINT(read_file("Mods\\skin\\pos.buf").size() / sizeof(Vertex));
		if (count < GAME_VERTICES || bindings || place_vector || second || nonindexed)
			return 1;
		const UINT stride = palette_rays ? 12 : sizeof(Vertex);
		const UINT offset = palette_rays ? 0 : 16;
		captured.buffer.Attach(create_buffer(offset + UINT64(count) * stride, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true));
		captured.view = {captured.buffer->GetGPUVirtualAddress() + offset, count * stride, stride};
		draw_srv.NumDescriptors = 3;
		draw_parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		draw_parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		draw_parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
		draw_parameters[2].Constants = {0, 0, 1};
		draw_signature_desc.NumParameters = ARRAYSIZE(draw_parameters);
	}
	ID3D12RootSignature *draw_signature = root_signature(&draw_signature_desc);
	const bool lod = lod_parts || lod_compact || lod_split;
	std::vector<char> vs = read_file(lod ? "lod_vs.cso" : merged ? "draw_vs_merged.cso" : private_rays ? "draw_vs_capture.cso" :
		bindings ? "draw_vs_bindings.cso" : place_vector ? "draw_vs_place.cso" :
		unused_uv ? "draw_vs_unused_uv.cso" : uv ? "draw_vs_uv.cso" : "draw_vs.cso");
	std::vector<char> ps = read_file(lod ? "lod_ps.cso" : private_rays ? "draw_ps_capture.cso" : bindings ? "draw_ps_bindings.cso" : "draw_ps.cso");
	UINT place_offset = skin_motion ? 256 : 0;
	UINT place_bytes = place_offset + (bindings ? 768 : 256);
	ID3D12Resource *place_buffer = create_buffer(place_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
	void *place_data;
	CHECK(place_buffer->Map(0, NULL, &place_data));
	memset(place_data, 0, place_bytes);
	if (skin_motion)
		static_cast<float*>(place_data)[place_offset / sizeof(float) + 3] = 1.0f;
	if (bindings) {
		static_cast<float*>(place_data)[place_offset / sizeof(float) + 65] = 0.75f;
		static_cast<float*>(place_data)[place_offset / sizeof(float) + 129] = 0.5f;
	}
	place_buffer->Unmap(0, NULL);
	std::vector<D3D12_INPUT_ELEMENT_DESC> layout = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
	};
	if (private_rays) {
		layout.push_back({ "SOURCE", 0, DXGI_FORMAT_R32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
		layout.push_back({ "TEXCOORD", 0, DXGI_FORMAT_R16G16_FLOAT, 1, 4, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
		layout.push_back({ "TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 1, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
	} else if (unused_uv) {
		layout.push_back({ "TEXCOORD", 0, DXGI_FORMAT_R16_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
		layout.push_back({ "COLOR", 0, DXGI_FORMAT_R16_FLOAT, 1, 2, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
	} else if (uv)
		layout.push_back({ "TEXCOORD", 0, DXGI_FORMAT_R32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
	if (unused_blend)
		layout.push_back({ "BLENDINDICES", 0, DXGI_FORMAT_R32_UINT, 2, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
	if (merged) {
		layout.push_back({ "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(Vertex, n), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
		// Every mod vertex carries the transformed first game vertex for comparison.
		layout.push_back({ "POSITION", 2, DXGI_FORMAT_R32G32B32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1 });
		layout.push_back({ "POSITION", 1, DXGI_FORMAT_R32G32B32_FLOAT, 3, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
	}
	if (lod) {
		layout.push_back({ "TEXCOORD", 0, DXGI_FORMAT_R32_FLOAT, 1, 0 });
		layout.push_back({ "BLENDWEIGHT", 0, lod_split ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT, 2, 0 });
		if (lod_instance) {
			layout.back().InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
			layout.back().InstanceDataStepRate = 1;
		}
		for (auto &element : layout)
			element.InputSlot += lod_base;
	}
	D3D12_GRAPHICS_PIPELINE_STATE_DESC draw_pso_desc = {};
	draw_pso_desc.pRootSignature = draw_signature;
	draw_pso_desc.VS = { vs.data(), vs.size() };
	draw_pso_desc.PS = { ps.data(), ps.size() };
	draw_pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	draw_pso_desc.SampleMask = ~0u;
	draw_pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	draw_pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	draw_pso_desc.RasterizerState.DepthClipEnable = TRUE;
	draw_pso_desc.InputLayout = { layout.data(), (UINT)layout.size() };
	draw_pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	draw_pso_desc.NumRenderTargets = 1;
	draw_pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	draw_pso_desc.SampleDesc.Count = 1;
	ID3D12PipelineState *draw_pso;
	CHECK(device->CreateGraphicsPipelineState(&draw_pso_desc, IID_PPV_ARGS(&draw_pso)));

	// The mesh: a square from x -0.8 to -0.2, bone 0 moves it by y -0.0
	std::vector<Vertex> vertices(GAME_VERTICES);
	std::vector<Weight> weights(GAME_VERTICES);
	std::vector<UINT> indices;
	for (UINT y = 0; y < GY; y++) {
		for (UINT x = 0; x < GX; x++) {
			Vertex &v = vertices[y * GX + x];
			v = {};
			v.p[0] = -0.8f + 0.6f * x / (GX - 1);
			v.p[1] = -0.3f + 0.6f * y / (GY - 1);
			v.p[2] = 0.5f;
			v.n[2] = 1;
			v.t[0] = 1;
			v.t[3] = 1;
			weights[y * GX + x] = { { 1, 0, 0, 0 }, { 0, 0, 0, 0 } };
		}
	}
	for (UINT y = 0; y + 1 < GY; y++) {
		for (UINT x = 0; x + 1 < GX; x++) {
			UINT a = y * GX + x, b = a + 1, c = a + GX, d = c + 1;
			indices.insert(indices.end(), { a, b, c, b, d, c });
		}
	}
	float bones[3][16] = {};
	if (merged) {
		bones[0][0] = bones[0][5] = bones[0][10] = bones[0][15] = 1;
		bones[1][1] = 1;
		bones[1][4] = -1;
		bones[1][10] = bones[1][15] = 1;
		bones[1][12] = 0.1f;
		bones[1][13] = 0.8f;
	} else
		bones[1][7] = 0.8f;

	// The second mesh: a square from y 0.45 to 0.85, its weights split over
	// two entries of bone 0 and its triangles wound the other way
	std::vector<Vertex> vertices2(vertices);
	std::vector<Weight> weights2(GAME_VERTICES);
	std::vector<UINT> indices2;
	for (i = 0; i < GAME_VERTICES; i++) {
		vertices2[i].p[1] = 0.45f + 0.4f * (i / GX) / (GY - 1);
		weights2[i] = { { 0.5f, 0.5f, 0, 0 }, { 0, 0, 0, 0 } };
	}
	for (i = 0; i < indices.size(); i += 3)
		indices2.insert(indices2.end(), { indices[i], indices[i + 2], indices[i + 1] });
	if (others)
		second = true;

	ID3D12CommandAllocator *allocators[BACK_BUFFERS];
	for (i = 0; i < BACK_BUFFERS; i++)
		CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators[i])));
	ID3D12GraphicsCommandList *list;
	CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0], NULL, IID_PPV_ARGS(&list)));
	std::vector<ID3D12Resource*> staging;
	Microsoft::WRL::ComPtr<ID3D12Resource> lod_buffers[8];
	D3D12_VERTEX_BUFFER_VIEW lod_streams[6];
	D3D12_INDEX_BUFFER_VIEW lod_indices[2];
	if (lod_split) {
		std::ifstream file("Mods/streams.buf", std::ios::binary);
		const auto level = [&](UINT part, const auto &mesh) {
			const auto stream = [&](UINT slot, const auto &data) {
				auto &buffer = lod_buffers[3 * part + slot];
				buffer.Attach(upload(list, &staging, data, sizeof(data), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER));
				lod_streams[3 * part + slot] = {buffer->GetGPUVirtualAddress(), sizeof(data), sizeof(data[0])};
			};
			stream(0, mesh.positions);
			stream(1, mesh.uv);
			stream(2, mesh.weights);
			auto &buffer = lod_buffers[6 + part];
			buffer.Attach(upload(list, &staging, mesh.indices, sizeof(mesh.indices), D3D12_RESOURCE_STATE_INDEX_BUFFER));
			lod_indices[part] = {buffer->GetGPUVirtualAddress(), sizeof(mesh.indices), DXGI_FORMAT_R16_UINT};
		};
		level(0, SplitLodInputs<3>(file));
		level(1, SplitLodInputs<2>(file));
	} else if (lod) {
		LodInputs mesh;
		const auto stream = [&](unsigned slot, const auto &data) {
			lod_buffers[slot].Attach(upload(list, &staging, data, sizeof(data), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER));
			lod_streams[slot] = {lod_buffers[slot]->GetGPUVirtualAddress(), sizeof(data), sizeof(data[0])};
			if (lod_compact) {
				char compact[3 * sizeof(data[0])];
				compact_lod(compact, data);
				auto &buffer = lod_buffers[slot + 3];
				buffer.Attach(upload(list, &staging, compact, sizeof(compact), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER));
				lod_streams[slot + 3] = {buffer->GetGPUVirtualAddress(), sizeof(compact), sizeof(data[0])};
			}
		};
		stream(0, mesh.positions);
		stream(1, mesh.uv);
		stream(2, mesh.weights);
		for (unsigned part = 0; part < 2; ++part) {
			auto &buffer = lod_buffers[6 + part];
			const UINT bytes = lod_compact && !part ? 12 : 6;
			buffer.Attach(upload(list, &staging, mesh.indices + (lod_compact ? 0 : 3 * part), bytes, D3D12_RESOURCE_STATE_INDEX_BUFFER));
			lod_indices[part] = {buffer->GetGPUVirtualAddress(), bytes, DXGI_FORMAT_R16_UINT};
		}
	}
	const D3D12_RESOURCE_STATES read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
	ID3D12Resource *vertex_buffer = upload(list, &staging, vertices.data(), vertices.size() * sizeof(Vertex), read);
	std::vector<UINT> rigid_weights(GAME_VERTICES, 0);
	ID3D12Resource *weight_buffer = rigid ? upload(list, &staging, rigid_weights.data(), rigid_weights.size() * sizeof(UINT), read) : (unhashed ? upload_unhashed : upload)(list, &staging, weights.data(), weights.size() * sizeof(Weight), read);
	ID3D12Resource *bone_buffer = upload(list, &staging, bones, 2 * sizeof(bones[0]), read);
	ID3D12Resource *moved_bone = NULL;
	if (skin_motion) {
		if (merged) {
			std::swap(bones[1], bones[2]);
			std::swap(bones[0], bones[1]);
			bones[1][13] = 0.85f;
		} else
			bones[1][7] = 0.85f;
		moved_bone = upload(list, &staging, bones, (merged ? 3 : 2) * sizeof(bones[0]), read);
	}
	ID3D12Resource *index_buffer = upload(list, &staging, indices.data(), indices.size() * sizeof(UINT), D3D12_RESOURCE_STATE_INDEX_BUFFER);
	Microsoft::WRL::ComPtr<ID3D12Resource> cache_indices;
	if (private_rays && !palette_rays) {
		const UINT16 triangles[] = {0xffff, 0xffff, 0, 1, 2, 3, 4, 5};
		const UINT start = raster_pose ? 0 : 1 + UINT(short_indices);
		const UINT end = raster_pose ? ARRAYSIZE(triangles) : 5;
		cache_indices.Attach(upload(list, &staging, triangles + start, (end - start) * sizeof(UINT16),
			D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_INDEX_BUFFER));
	}
	ID3D12Resource *index_staging = staging.back(), *index_gpu = NULL;
	Microsoft::WRL::ComPtr<ID3D12Heap> cell_heap;
	Microsoft::WRL::ComPtr<ID3D12Resource> cell_indices;
	if (native_parts && second) {
		constexpr UINT16 a = 7 * GX;
		const UINT16 cell[] = {0, a, a + 1, a + GX, a + 1, a + GX + 1, a + GX, 0};
		if (separate_build) {
			D3D12_HEAP_DESC heap = {};
			heap.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
			heap.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
			heap.SizeInBytes = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
			CHECK(device->CreateHeap(&heap, IID_PPV_ARGS(&cell_heap)));
			auto *source = upload(list, &staging, cell, sizeof(cell), D3D12_RESOURCE_STATE_COPY_SOURCE);
			staging.push_back(source);
			auto desc = source->GetDesc();
			CHECK(device->CreatePlacedResource(cell_heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
				nullptr, IID_PPV_ARGS(&cell_indices)));
			list->CopyBufferRegion(cell_indices.Get(), 0, source, 0, sizeof(cell));
			transition(list, cell_indices.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		} else
			cell_indices.Attach(upload(list, &staging, cell, sizeof(cell), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
	}
	D3D12_VERTEX_BUFFER_VIEW uv_views[2] = {};
	if (private_rays)
		texture.Record(list, captured.view.SizeInBytes / captured.view.StrideInBytes, layout);
	if (uv) {
		float values[GAME_VERTICES] = {};
		for (auto &view : uv_views) {
			ID3D12Resource *buffer = upload(list, &staging, values, sizeof(values), D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			view = { buffer->GetGPUVirtualAddress(), sizeof(values), sizeof(values[0]) };
			values[0] = 1.0f;
		}
	}
	if (reupload_at)
		index_gpu = upload(list, &staging, indices.data(), indices.size() * sizeof(UINT), D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12Resource *skinned = create_buffer(GAME_VERTICES * sizeof(Vertex), D3D12_HEAP_TYPE_DEFAULT,
		D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, true);
	ID3D12Resource *previous_skin = merged || rotate ? create_buffer(GAME_VERTICES * sizeof(Vertex), D3D12_HEAP_TYPE_DEFAULT,
		D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, true) : nullptr;
	ID3D12Resource *vertex_buffer2 = NULL, *weight_buffer2 = NULL, *index_buffer2 = NULL;
	std::vector<ID3D12Resource*> skinned2;
	if (second || reuse_at || replace_at) {
		vertex_buffer2 = upload(list, &staging, vertices2.data(), vertices2.size() * sizeof(Vertex), read);
		weight_buffer2 = (unhashed ? upload_unhashed : upload)(list, &staging, weights2.data(), weights2.size() * sizeof(Weight), read);
		index_buffer2 = upload(list, &staging, indices2.data(), indices2.size() * sizeof(UINT), D3D12_RESOURCE_STATE_INDEX_BUFFER);
		for (i = 0; second && i <= others && i < 250; i++)
			skinned2.push_back(create_buffer(GAME_VERTICES * sizeof(Vertex), D3D12_HEAP_TYPE_DEFAULT,
				D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, true));
	}
	CHECK(list->Close());
	queue->ExecuteCommandLists(1, (ID3D12CommandList**)&list);
	wait_for(signal());

	// The views of the skinning dispatch, written into the shader visible heap
	D3D12_CPU_DESCRIPTOR_HANDLE cpu = gpu_heap->GetCPUDescriptorHandleForHeapStart();
	D3D12_GPU_DESCRIPTOR_HANDLE table = gpu_heap->GetGPUDescriptorHandleForHeapStart();
	if (private_rays) {
		device->CreateShaderResourceView(texture.original.Get(), &texture.view, {cpu.ptr + 4 * view_size});
		device->CreateShaderResourceView(texture.detail.Get(), &texture.view, {cpu.ptr + 5 * view_size});
		device->CreateShaderResourceView(palette_rays ? nullptr : texture.detail.Get(), &texture.view, {cpu.ptr + 6 * view_size});
	}
	ID3D12Resource *srv_buffers[3] = { vertex_buffer, weight_buffer, bone_buffer };
	UINT srv_counts[3] = { GAME_VERTICES, GAME_VERTICES, rigid || merged || sparse_palette ? 2u : 1u }, srv_strides[3] = { sizeof(Vertex), rigid ? 4u : (UINT)sizeof(Weight), 64 };
	for (i = 0; i < 3; i++) {
		D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
		srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Buffer.NumElements = srv_counts[i];
		srv.Buffer.StructureByteStride = srv_strides[i];
		device->CreateShaderResourceView(srv_buffers[i], &srv, { cpu.ptr + i * view_size });
	}
	D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
	uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uav.Buffer.NumElements = GAME_VERTICES;
	uav.Buffer.StructureByteStride = sizeof(Vertex);
	device->CreateUnorderedAccessView(skinned, NULL, &uav, { cpu.ptr + 3 * view_size });
	if (indirect_unused) {
		device->CreateUnorderedAccessView(nullptr, nullptr, &uav, {cpu.ptr + 8 * view_size});
		device->CreateUnorderedAccessView(skinned, nullptr, &uav, {cpu.ptr + 12 * view_size});
	}
	// A table of four views a copy of the second mesh, from descriptor 4 on
	for (UINT m = 0; m < skinned2.size(); m++) {
		ID3D12Resource *buffers2[3] = { vertex_buffer2, shared_weights ? weight_buffer : weight_buffer2, bone_buffer };
		for (i = 0; i < 3; i++) {
			D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
			srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.Buffer.NumElements = srv_counts[i];
			srv.Buffer.StructureByteStride = srv_strides[i];
			device->CreateShaderResourceView(buffers2[i], &srv, { cpu.ptr + (4 * (m + 1) + i) * view_size });
		}
		device->CreateUnorderedAccessView(skinned2[m], NULL, &uav, { cpu.ptr + (4 * (m + 1) + 3) * view_size });
	}

	D3D12_GPU_DESCRIPTOR_HANDLE table_reuse = { table.ptr + 1000 * view_size };
	if (reuse_at) {
		ID3D12Resource *buffers2[3] = { vertex_buffer2, weight_buffer2, bone_buffer };
		for (i = 0; i < 3; i++) {
			D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
			srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.Buffer.NumElements = srv_counts[i];
			srv.Buffer.StructureByteStride = srv_strides[i];
			device->CreateShaderResourceView(buffers2[i], &srv, { cpu.ptr + (1000 + i) * view_size });
		}
		device->CreateUnorderedAccessView(skinned, NULL, &uav, { cpu.ptr + 1003 * view_size });
	}

	auto write_table = [&](UINT at, ID3D12Resource *source, ID3D12Resource *weight, UINT count,
			ID3D12Resource *output, ID3D12Resource *bone = nullptr) {
		ID3D12Resource *buffers[3] = { source, weight, bone ? bone : bone_buffer };
		UINT counts[3] = { count, count, merged ? 2u : 1u };
		D3D12_UNORDERED_ACCESS_VIEW_DESC output_uav = uav;
		for (UINT v = 0; v < 3; v++) {
			D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
			srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.Buffer.FirstElement = v == 2 && bone ? 1 : 0;
			srv.Buffer.NumElements = counts[v];
			srv.Buffer.StructureByteStride = srv_strides[v];
			device->CreateShaderResourceView(buffers[v], &srv, { cpu.ptr + (at + v) * view_size });
		}
		output_uav.Buffer.NumElements = count;
		device->CreateUnorderedAccessView(output, NULL, &output_uav, { cpu.ptr + (at + 3) * view_size });
	};
	const UINT motion_table = 1016;
	if (native_parts && second)
		write_table(4, vertex_buffer, weight_buffer, GAME_VERTICES, skinned2.front());
	if (skin_motion || rotate)
		write_table(motion_table, vertex_buffer, weight_buffer, GAME_VERTICES, previous_skin ? previous_skin : skinned,
			skin_motion ? moved_bone : nullptr);
	// replace_at: the mesh of 320 vertices, the heap the two placed buffers
	// share their address in and the second mesh's buffer of its own
	const UINT REPLACE_VERTICES = 320;
	ID3D12Heap *replace_heap = NULL;
	ID3D12Resource *placed = NULL, *own2 = NULL, *vertex_buffer3 = NULL, *weight_buffer3 = NULL;
	auto place = [&](UINT64 bytes) {
		D3D12_RESOURCE_DESC desc = {};
		ID3D12Resource *resource;
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = bytes;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		CHECK(device->CreatePlacedResource(replace_heap, 0, &desc, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, NULL, IID_PPV_ARGS(&resource)));
		return resource;
	};
	if (replace_at) {
		std::vector<Vertex> vertices3(REPLACE_VERTICES, vertices[0]);
		std::vector<Weight> weights3(REPLACE_VERTICES, weights[0]);
		D3D12_HEAP_DESC heap_desc3 = {};
		for (i = 0; i < GAME_VERTICES; i++)
			vertices3[i] = vertices[i];
		heap_desc3.SizeInBytes = 65536;
		heap_desc3.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
		heap_desc3.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
		CHECK(device->CreateHeap(&heap_desc3, IID_PPV_ARGS(&replace_heap)));
		CHECK(allocators[0]->Reset());
		CHECK(list->Reset(allocators[0], NULL));
		vertex_buffer3 = upload(list, &staging, vertices3.data(), vertices3.size() * sizeof(Vertex), read);
		weight_buffer3 = upload(list, &staging, weights3.data(), weights3.size() * sizeof(Weight), read);
		CHECK(list->Close());
		queue->ExecuteCommandLists(1, (ID3D12CommandList**)&list);
		wait_for(signal());
		placed = place(GAME_VERTICES * sizeof(Vertex));
		own2 = create_buffer(GAME_VERTICES * sizeof(Vertex), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, true);
		write_table(1004, vertex_buffer2, weight_buffer2, GAME_VERTICES, placed);
		write_table(1012, vertex_buffer2, weight_buffer2, GAME_VERTICES, own2);
	}

	D3D12_VERTEX_BUFFER_VIEW vb_view = { skinned->GetGPUVirtualAddress(), GAME_VERTICES * (UINT)sizeof(Vertex), sizeof(Vertex) };
	D3D12_INDEX_BUFFER_VIEW ib_view = { index_buffer->GetGPUVirtualAddress(), (UINT)(indices.size() * sizeof(UINT)), DXGI_FORMAT_R32_UINT };
	D3D12_INDEX_BUFFER_VIEW ib_view_reuse = ib_view;
	if (index_buffer2)
		ib_view_reuse = { index_buffer2->GetGPUVirtualAddress(), (UINT)(indices2.size() * sizeof(UINT)), DXGI_FORMAT_R32_UINT };
	UINT64 frame_fences[BACK_BUFFERS] = {};
	D3D12_VIEWPORT viewport = { 0, 0, (float)WIDTH, (float)HEIGHT, 0, 1 };
	D3D12_RECT scissor = { 0, 0, (LONG)WIDTH, (LONG)HEIGHT };
	const float clear[4] = { 0.1f, 0.1f, 0.15f, 1 };
	MSG message;
	LARGE_INTEGER frequency, before, after;
	double recording = 0;
	UINT timed_frames = 0;
	ID3D12RootSignature *second_draw_signature = nullptr;
	ID3D12PipelineState *second_draw_pso = nullptr;
	QueryPerformanceFrequency(&frequency);

	VisibilityProbe previous, probe, indirect_probe;
	Microsoft::WRL::ComPtr<ID3D12CommandAllocator> build_allocator;
	Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> build_list, raster_list, query_list, prefix_list;
	Microsoft::WRL::ComPtr<ID3D12CommandQueue> build_queue;
	Microsoft::WRL::ComPtr<ID3D12Fence> build_done;
	bool previous_ray_frame = false;
	for (f = 0; f < frame_count; f++) {
		UINT back = swap_chain->GetCurrentBackBufferIndex();

		if (second_shader_at && f == second_shader_at) {
			const auto late_vs = read_file("draw_vs_place.cso");
			auto signature_desc = draw_signature_desc;
			if (!signature_desc.NumParameters)
				signature_desc.NumParameters = 1;
			second_draw_signature = root_signature(&signature_desc);
			auto late_desc = draw_pso_desc;
			late_desc.pRootSignature = second_draw_signature;
			late_desc.VS = { late_vs.data(), late_vs.size() };
			CHECK(device->CreateGraphicsPipelineState(&late_desc, IID_PPV_ARGS(&second_draw_pso)));
		}
		while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
		wait_for(frame_fences[back]);
		if (replace_at && f == replace_at) {
			wait_for(signal());
			placed->Release();
			placed = place(REPLACE_VERTICES * sizeof(Vertex));
			write_table(1008, vertex_buffer3, weight_buffer3, REPLACE_VERTICES, placed);
		}
		D3D12_VERTEX_BUFFER_VIEW vb_square = vb_view;
		if (previous_skin && f % 2)
			vb_square.BufferLocation = previous_skin->GetGPUVirtualAddress();
		if (fault_at && f == fault_at) {
			wait_for(signal());
			ID3D12Resource *gone = create_buffer(GAME_VERTICES * sizeof(Vertex), D3D12_HEAP_TYPE_DEFAULT,
				D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			vb_square.BufferLocation = gone->GetGPUVirtualAddress();
			gone->Release();
		}
		UINT phase = f < replace_at ? 0 : f < 2 * replace_at ? 1 : 2;
		ID3D12Resource *replace_output = phase == 2 ? own2 : placed;
		UINT replace_count = phase == 1 ? REPLACE_VERTICES : GAME_VERTICES;
		QueryPerformanceCounter(&before);
		CHECK(allocators[back]->Reset());
		CHECK(list->Reset(allocators[back], NULL));
		const UINT probe_frame = frame_count - 1 - UINT(registration) - UINT(delayed_presents != 0);
		const bool paused = pause_rays && f >= 304 && f < 454;
		const bool ray_frame = raster_pose ? f >= 300 && !paused : f == probe_frame;
		if ((registration && f == probe_frame + 1) || (raster_pose && previous_ray_frame))
			transition(list, captured.buffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		previous_ray_frame = ray_frame;

		// deform: the game writes the vertices it skins every frame, as it
		// does those of a face with blend shapes, before skinning them
		if (deform) {
			transition(list, vertex_buffer, read, D3D12_RESOURCE_STATE_COPY_DEST);
			list->CopyBufferRegion(vertex_buffer, 0, staging[0], 0, vertices.size() * sizeof(Vertex));
			transition(list, vertex_buffer, D3D12_RESOURCE_STATE_COPY_DEST, read);
		}
		if (reupload_at && (f == reupload_at || f == 2 * reupload_at)) {
			transition(list, index_buffer, D3D12_RESOURCE_STATE_INDEX_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST);
			list->CopyBufferRegion(index_buffer, 0, f == reupload_at ? index_gpu : index_staging, 0, indices.size() * sizeof(UINT));
			transition(list, index_buffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);
		}
		UINT meshes2 = f >= second_at ? (UINT)skinned2.size() : 0;
		auto skin_meshes = [&]() {
			list->SetDescriptorHeaps(1, &gpu_heap);
			auto *output = previous_skin && f % 2 ? previous_skin : skinned;
			transition(list, output, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			list->SetComputeRootSignature(skin_signature);
			list->SetPipelineState(skin_pso);
			list->SetComputeRoot32BitConstant(0, GAME_VERTICES, 0);
			D3D12_GPU_DESCRIPTOR_HANDLE active = f < reuse_at ? table_reuse : table;
			if ((skin_motion || rotate) && f % 2)
				active.ptr += motion_table * view_size;
			list->SetComputeRootDescriptorTable(1, active);
			if (root_bones)
				list->SetComputeRootShaderResourceView(2, skin_motion && f % 2
					? moved_bone->GetGPUVirtualAddress() + srv_strides[2] : bone_buffer->GetGPUVirtualAddress());
			list->Dispatch((GAME_VERTICES + 63) / 64, 1, 1);
			transition(list, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			if (replace_at) {
				transition(list, replace_output, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				list->SetComputeRoot32BitConstant(0, replace_count, 0);
				list->SetComputeRootDescriptorTable(1, { table.ptr + (1004 + 4 * phase) * view_size });
				list->Dispatch((replace_count + 63) / 64, 1, 1);
				transition(list, replace_output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			}
			for (UINT m = 0; m < meshes2; m++) {
				transition(list, skinned2[m], D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				list->SetComputeRootDescriptorTable(1, { table.ptr + 4 * (m + 1) * view_size });
				list->Dispatch((GAME_VERTICES + 63) / 64, 1, 1);
				transition(list, skinned2[m], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			}
		};
		auto draw_meshes = [&](ID3D12GraphicsCommandList *list, UINT uv_index = 0) {
			if (no_heap)
				list->SetDescriptorHeaps(0, &gpu_heap);
			transition(list, back_buffers[back], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
			D3D12_CPU_DESCRIPTOR_HANDLE target = { rtv.ptr + back * rtv_size };
			list->OMSetRenderTargets(1, &target, FALSE, NULL);
			list->ClearRenderTargetView(target, clear, 0, NULL);
			list->RSSetViewports(1, &viewport);
			list->RSSetScissorRects(1, &scissor);
			list->SetGraphicsRootSignature(draw_signature);
			if (captured.buffer) {
				list->SetGraphicsRootUnorderedAccessView(0, captured.view.BufferLocation);
				list->SetGraphicsRoot32BitConstant(2, captured.view.StrideInBytes, 0);
			}
			if (place_vector)
				list->SetGraphicsRootConstantBufferView(0, place_buffer->GetGPUVirtualAddress() + place_offset);
			if (bindings)
				list->SetGraphicsRootDescriptorTable(1, gpu_heap->GetGPUDescriptorHandleForHeapStart());
			if (private_rays)
				list->SetGraphicsRootDescriptorTable(1, {table.ptr + 4 * view_size});
			list->SetPipelineState(draw_pso);
			list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			list->IASetVertexBuffers(0, 1, &vb_square);
			if (merged) {
				list->IASetVertexBuffers(1, 1, &vb_square);
				auto last = vb_view;
				last.BufferLocation = (f % 2 ? skinned : previous_skin)->GetGPUVirtualAddress();
				list->IASetVertexBuffers(3, 1, &last);
			}
			list->IASetIndexBuffer(f < reuse_at ? &ib_view_reuse : &ib_view);
			if (partial_uv && f + 1 < frame_count) {
				list->IASetVertexBuffers(1, 1, &uv_views[1]);
				list->DrawIndexedInstanced(3, 1, 0, 0, 0);
				auto partial = uv_views[1];
				partial.SizeInBytes -= partial.StrideInBytes;
				list->IASetVertexBuffers(1, 1, &partial);
				list->DrawIndexedInstanced(3, 1, 0, 0, 0);
			}
			if (uv)
				list->IASetVertexBuffers(1, 1, &uv_views[uv_index]);
			if (two_pass || conflicting_uv)
				list->DrawIndexedInstanced(GAME_INDICES, 1, 0, 0, 0);
			if (conflicting_uv)
				list->IASetVertexBuffers(1, 1, &uv_views[1]);
			if (lod_compact || lod_split) {
				const auto variant = lod_split ? f >= frame_count / 2 : (f / 2) % 2;
				list->IASetVertexBuffers(lod_base, 3, lod_streams + 3 * variant);
				list->IASetIndexBuffer(&lod_indices[variant]);
				list->DrawIndexedInstanced(lod_split ? 42 : variant ? 3 : 6, 1, 0, 0, 0);
			} else if (lod_parts) {
				list->IASetVertexBuffers(lod_base, 3, lod_streams);
				for (auto &part : lod_indices) {
					list->IASetIndexBuffer(&part);
					list->DrawIndexedInstanced(3, 1, 0, 0, 0);
				}
			} else if (nonindexed)
				list->DrawInstanced(6, 1, 0, 0);
			else
				list->DrawIndexedInstanced(GAME_INDICES, 1, 0, 0, 0);
			if (auxiliary)
				list->DrawIndexedInstanced(GAME_INDICES, 1, 0, 0, 0);
			if (joined_parts)
				for (UINT i = native_parts ? 1 : 0; i < 3; ++i)
					list->DrawIndexedInstanced(6, 1, (7 * (GX - 1) + i) * 6, 0, 0);
			if (replace_at) {
				D3D12_VERTEX_BUFFER_VIEW vb_view3 = { replace_output->GetGPUVirtualAddress(), replace_count * (UINT)sizeof(Vertex), sizeof(Vertex) };
				list->IASetVertexBuffers(0, 1, &vb_view3);
				list->IASetIndexBuffer(phase == 1 ? &ib_view : &ib_view_reuse);
				list->DrawIndexedInstanced(GAME_INDICES, 1, 0, 0, 0);
			}
			if (uv && meshes2)
				list->IASetVertexBuffers(1, 1, &uv_views[1]);
			if (skin_motion && meshes2)
				list->SetGraphicsRootConstantBufferView(0, place_buffer->GetGPUVirtualAddress());
			if (second_draw_pso && meshes2) {
				list->SetPipelineState(second_draw_pso);
				list->SetGraphicsRootSignature(second_draw_signature);
				list->SetGraphicsRootConstantBufferView(0, place_buffer->GetGPUVirtualAddress());
				if (bindings)
					list->SetGraphicsRootDescriptorTable(1, gpu_heap->GetGPUDescriptorHandleForHeapStart());
			}
			for (UINT m = 0; m < meshes2; m++) {
				D3D12_VERTEX_BUFFER_VIEW vb_view2 = { skinned2[m]->GetGPUVirtualAddress(), GAME_VERTICES * (UINT)sizeof(Vertex), sizeof(Vertex) };
				D3D12_INDEX_BUFFER_VIEW ib_view2 = { index_buffer2->GetGPUVirtualAddress(), (UINT)(indices2.size() * sizeof(UINT)), DXGI_FORMAT_R32_UINT };
				list->IASetVertexBuffers(0, 1, &vb_view2);
				list->IASetIndexBuffer(shared_ib ? &ib_view : &ib_view2);
				list->DrawIndexedInstanced(GAME_INDICES, 1, 0, 0, shared_ib ? 1 : 0);
			}
			if (captured.buffer) {
				if (ray_frame) {
					transition(list, captured.buffer.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				} else {
					D3D12_RESOURCE_BARRIER barrier = {};
					barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
					barrier.UAV.pResource = captured.buffer.Get();
					list->ResourceBarrier(1, &barrier);
				}
			}
			transition(list, back_buffers[back], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
		};
		const bool split = visibility_rays && split_visibility && f + 1 == frame_count;
		auto *last = list;
		auto record_raster = [&] {
			CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[back], nullptr, IID_PPV_ARGS(&raster_list)));
			raster_list->SetDescriptorHeaps(1, &gpu_heap);
			draw_meshes(raster_list.Get());
		};
		if (split) {
			skin_meshes();
			auto *build = list;
			if (separate_build) {
				CHECK(list->Close());
				queue->ExecuteCommandLists(1, (ID3D12CommandList**)&list);
				CHECK(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&build_allocator)));
				CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, build_allocator.Get(), nullptr, IID_PPV_ARGS(&build_list)));
				build = build_list.Get();
				if (trace_surface)
					record_raster();
			}
			auto *alternate = native_parts && meshes2 ? skinned2.front() : nullptr;
			probe.dual_blas = dual_blas;
			probe.Build(build, skinned, index_buffer, partial_blas, 0, multiple_rows ? previous.bottom.Get() : nullptr,
				native_parts || joined_parts, alternate, cell_indices.Get(), split_blas);
			transition(build, skinned, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			transition(build, index_buffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_INDEX_BUFFER);
			CHECK(build->Close());
			if (multiple_rows && share_after_close)
				probe.ShareAfterClose();
			if (separate_build && !trace_surface)
				record_raster();
			ID3D12CommandList *commands = build;
			if (native_parts || joined_parts) {
				D3D12_COMMAND_QUEUE_DESC desc = {};
				CHECK(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&build_queue)));
				CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&build_done)));
				CHECK(build_queue->Wait(fence, signal()));
				build_queue->ExecuteCommandLists(1, &commands);
				CHECK(build_queue->Signal(build_done.Get(), 1));
				CHECK(queue->Wait(build_done.Get(), 1));
			} else {
				queue->ExecuteCommandLists(1, &commands);
			}
			if (!separate_build)
				record_raster();
			auto *tail = raster_list.Get();
			if (indirect_overwrite || indirect_unused) {
				auto *output = indirect_unused ? skinned2.front() : skinned;
				transition(tail, output, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				tail->SetComputeRootSignature(skin_signature);
				tail->SetPipelineState(skin_pso);
				tail->SetComputeRoot32BitConstant(0, GAME_VERTICES, 0);
				if (root_bones)
					tail->SetComputeRootShaderResourceView(2, bone_buffer->GetGPUVirtualAddress());
				tail->SetComputeRootDescriptorTable(1, {table.ptr + (indirect_unused ? 4 * view_size : 0)});
				probe.DispatchIndirect(tail, false);
				transition(tail, output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			}
			if (barrier_prefix) {
				CHECK(tail->Close());
				CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[back], nullptr, IID_PPV_ARGS(&prefix_list)));
				tail = prefix_list.Get();
				D3D12_RESOURCE_BARRIER barrier = {};
				barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
				barrier.UAV.pResource = probe.top.Get();
				tail->ResourceBarrier(1, &barrier);
			}
			if (alternate && overwrite_part) {
				transition(tail, alternate, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST);
				tail->CopyBufferRegion(alternate, 7 * GX * sizeof(Vertex), staging[0], 0, sizeof(Vertex));
				transition(tail, alternate, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			}
			CHECK(tail->Close());
			ID3D12CommandList *raster = raster_list.Get();
			queue->ExecuteCommandLists(1, &raster);
			CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[back], nullptr, IID_PPV_ARGS(&query_list)));
			last = query_list.Get();
		} else if (skin_queue && f + 1 == frame_count) {
			skin_meshes();
			CHECK(list->Close());
			CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&build_queue)));
			CHECK(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&build_done)));
			CHECK(build_queue->Wait(fence, signal()));
			ID3D12CommandList *commands = list;
			build_queue->ExecuteCommandLists(1, &commands);
			// The consumer has no previous queue. Establish the dependency only after recording the draw.
			record_raster();
			last = raster_list.Get();
			CHECK(build_queue->Signal(build_done.Get(), 1));
			CHECK(queue->Wait(build_done.Get(), 1));
		} else if (submit_uv && f > 2) {
			// Keep drawing the same output past UV tracking expiry.
			draw_meshes(list);
		} else if (split_skin) {
			skin_meshes();
			CHECK(list->Close());
			ID3D12CommandList *commands = list;
			queue->ExecuteCommandLists(1, &commands);
			CHECK(list->Reset(allocators[back], nullptr));
			if ((discard_uv || submit_uv) && f == 2) {
				draw_meshes(list, 1);
				CHECK(list->Close());
				if (submit_uv)
					queue->ExecuteCommandLists(1, &commands);
				CHECK(list->Reset(allocators[back], nullptr));
			}
			draw_meshes(list);
		} else if (draw_first) {
			draw_meshes(list);
			skin_meshes();
		} else {
			skin_meshes();
			draw_meshes(list);
		}
		if (((multiple_rows || late_scene) && f + 2 == frame_count) || (warmup_rays && f + 1 == probe_frame)) {
			previous.Build(list, skinned, index_buffer, false, 4);
			transition(list, skinned, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			transition(list, index_buffer, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_INDEX_BUFFER);
		}
		if (visibility_rays && f + 1 == frame_count) {
			if (!split)
				probe.Build(list, skinned, index_buffer, partial_blas, 0, multiple_rows ? previous.bottom.Get() : nullptr);
			probe.Record(last, visibility_table, indirect_visibility, split);
		}
		CHECK(last->Close());
		if ((split_skin || skin_queue) && overwrite_part && f + 1 == frame_count) {
			// Submit a write between the already submitted skin and the recorded consumer.
			CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[back], nullptr, IID_PPV_ARGS(&prefix_list)));
			transition(prefix_list.Get(), skinned, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST);
			prefix_list->CopyBufferRegion(skinned, 0, staging[0], 0, sizeof(Vertex));
			transition(prefix_list.Get(), skinned, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			CHECK(prefix_list->Close());
		}
		if (alias_texture && palette_rays && ray_frame) {
			wait_for(signal());
			device->CreateShaderResourceView(texture.original.Get(), &texture.view, {cpu.ptr + 6 * view_size});
		} else if (private_rays && !palette_rays && ray_frame) {
			wait_for(signal());
			auto changed = texture.view;
			changed.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, 0, 0, 0);
			device->CreateShaderResourceView(texture.original.Get(), &changed, {cpu.ptr + 4 * view_size});
		}
		if (split && multiple_rows && !share_after_close) {
			wait_for(signal());
			probe.ShareAfterClose();
		} else if (!split && multiple_rows && share_after_close && probe.rows)
			probe.ShareAfterClose();
		if (late_scene && f + 1 == frame_count && previous.top && probe.heap && visibility_table && !signature_1_1)
			probe.SetScene(previous.top.Get());
		if (split && trace_parts) {
			probe.TraceParts(allocators[back], true, texture.original.Get());
			probe.TraceParts(allocators[back], false, texture.original.Get());
		}
		if (split && trace_surface)
			probe.TraceParts(allocators[back], true, texture.original.Get(), skinned, index_buffer);
		ID3D12CommandList *batch[] = {prefix_list.Get(), last};
		queue->ExecuteCommandLists(prefix_list ? 2 : 1, prefix_list ? batch : batch + 1);
		if (split && repeat_scene) {
			Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> consumer;
			CHECK(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[back], nullptr, IID_PPV_ARGS(&consumer)));
			indirect_probe.top = probe.top;
			indirect_probe.Record(consumer.Get(), true, true, true);
			CHECK(consumer->Close());
			ID3D12CommandList *query = consumer.Get();
			queue->ExecuteCommandLists(1, &query);
			wait_for(signal());
			indirect_probe.Report();

			D3D12_RAYTRACING_INSTANCE_DESC *row;
			D3D12_RANGE no_read = {};
			CHECK(probe.rows->Map(0, &no_read, reinterpret_cast<void**>(&row)));
			row->Transform[0][3] = 4;
			probe.rows->Unmap(0, nullptr);
			ID3D12CommandList *rebuild = build_list.Get();
			queue->ExecuteCommandLists(1, &rebuild);
			queue->ExecuteCommandLists(1, &query);
			wait_for(signal());
			indirect_probe.Report();
		}
		if (fault_at && f == fault_at) {
			HRESULT reason = S_OK;

			for (int waited = 0; waited < 10000 && reason == S_OK; waited += 50) {
				Sleep(50);
				reason = device->GetDeviceRemovedReason();
			}
			printf("fault_at: removed reason 0x%08x\n", (unsigned)reason);
			fflush(stdout);
			Sleep(3000);
			ExitProcess(reason == S_OK ? 1 : 0);
		}
		QueryPerformanceCounter(&after);
		if (f >= 60) {
			recording += (double)(after.QuadPart - before.QuadPart) / frequency.QuadPart;
			timed_frames++;
		}

		if (ray_frame || f + 1 == frame_count)
			wait_for(signal());
		if (f + 1 == frame_count) {
			if (visibility_rays)
				probe.Report();
			printf("frame %u:\n", f);
			check_picture(back_buffers[back], dump, private_rays);
		}
		cache_frame.present_before_recording = raster_pose && (cache_frame.index == 5 || cache_frame.index == 6 || cache_frame.index == 9 || cache_frame.index == 10);
		cache_frame.present_before_submission = raster_pose && cache_frame.index == 8;
		if (ray_frame && (rays || private_rays))
			check_rays(skinned, index_buffer, cache_indices.Get(), captured, palette_rays, texture, toggle_pose,
				delayed_presents, written_deltas, palette_rays && search_hits, raster_pose ? &cache_frame : nullptr);
		if (!cache_frame.present_before_recording && !cache_frame.present_before_submission && (!ray_frame || !delayed_presents))
			CHECK(swap_chain->Present(0, 0));
		frame_fences[back] = signal();
		if (stall_at && f == stall_at) {
			SetForegroundWindow(hwnd);
			Sleep(4000);
			printf("stall_at: the window was %sin front\n", GetForegroundWindow() == hwnd ? "" : "not ");
		}
	}
	wait_for(signal());
	if (second_draw_pso) {
		second_draw_pso->Release();
		second_draw_signature->Release();
	}
	if (timed_frames)
		printf("recording and executing %.4f ms a frame (%u skinned meshes)\n", recording * 1000 / timed_frames, 1 + (UINT)skinned2.size());

	if (queue_gone) {
		IUnknown *queues[] = { gone };
		ID3D11Device *on12 = NULL;
		HRESULT hr = create_on12(device, 0, NULL, 0, queues, 1, 0, &on12, NULL, NULL);

		const bool expected = rtss ? SUCCEEDED(hr) && on12 : hr == E_INVALIDARG && !on12;
		printf("queuegone: after the swap chain presented, D3D11On12CreateDevice with the destroyed queue returned 0x%x%s\n",
			hr, expected ? "" : rtss ? " (expected a device on the presenting queue)" : " (expected E_INVALIDARG and no device)");
		fflush(stdout);
		if (!expected)
			return 1;
		if (on12) {
			on12->Release();
			on12 = NULL;
		}

		// The game's first queue is still live after the swap chain moves to the next one.
		ID3D12CommandQueue *next_queue;
		IDXGISwapChain1 *next;
		for (i = 0; i < BACK_BUFFERS; i++)
			back_buffers[i]->Release();
		swap_chain->Release();
		swap_chain1->Release();
		CHECK(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&next_queue)));
		CHECK(factory->CreateSwapChainForHwnd(next_queue, hwnd, &swap_desc, NULL, NULL, &next));
		queues[0] = queue;
		hr = create_on12(device, 0, NULL, 0, queues, 1, 0, &on12, NULL, NULL);
		printf("queuegone: after the swap chain was made again on another queue, D3D11On12CreateDevice with the first queue returned 0x%x\n", hr);
		fflush(stdout);
		if (FAILED(hr) || !on12)
			return 1;
		on12->Release();
		next->Release();
		next_queue->Release();
	}
	return 0;
}
