// A small Vulkan program that renders like a game would for a mesh: shaders
// from SPIR-V (shader.vert and shader.frag as vs.spv and ps.spv, build.bat
// compiles them), a vertex and an index buffer uploaded through a staging
// buffer, an indexed draw into a swap chain. For checking the Vulkan side of
// d3d11.dll without a game.
//
//   harness.exe [seconds] [--instance] [--immediate] [--pool] [--nodll] [--noext] [--draws N]
//               [--rewrite] [--bonetick] [--round-up-last] [--pool-transfer | --pool-no-transfer] [--unmap-pool] [--unmapped | --map2 | --gpufilled] [--compute]
//               [--upload late|unmapped|discard|fill|srcfill|lastfill]
//               [--generated N [--overlay [--overlay-draws N]]] [--submits N [--unsignalled-parts] [--record-ahead]]
//               [--markers] [--aux-queue | --aux-queue2 | --split-present | --extra-signal | --relay-signal] [--reload 1|2|3] [--d3d11-first] [--d3d11-late] [--switch-ini] [--profile] [--reset-sets N]
//               [--efmi file [--characters N] [--passes N] [--appear N]] [--lowmip [--wide]]
//               [--frames N [--min-seconds N]] [--resize N] [--rotate] [--cbring N] [--bind2 | --vb2] [--tail] [--occlusion]
//               [--material-secondary | --extra-target] [--dynamic-blend | --unused-blend] [--compatible-pass] [--red-only]
//               [--warmup N] [--lockstep <ring>:<index>:<count> [--block N] [--times file]]
//
// --instance gets the device's functions from vkGetInstanceProcAddr instead
// of vkGetDeviceProcAddr, which are the loader's exports. --pool draws the
// mesh from one mapped buffer that was filled without a copy. --noext leaves
// out the external memory extensions. --profile samples the recording thread
// (STEADY in the environment: the steady frames of --appear). The times
// printed are of the frames after the first --warmup (30). --lockstep makes
// those frames take turns with other harness processes, --block (4) frames
// at a time (../common/lockstep.h); it needs --frames. --times writes the
// recording time and the cycles of each of those frames for lockstep.py.
// The other options are described where main declares them. Prints the
// pixels at the middle and a corner and the checksum of the last picture;
// exits with 1 when a Vulkan call fails or an argument is unknown.

#define _CRT_SECURE_NO_WARNINGS
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include "../common/dhash_fixture.h"
#include <vulkan/vulkan.h>
#include <d3d11.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <map>
#include <string>
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <semaphore>
#include <xmmintrin.h>
#include <limits.h>
#include <thread>
#include <functional>
#include <dbghelp.h>
#include "../common/window.h"
#include "../common/wheel.h"
#include "../common/isolate.h"
#include "../common/lockstep.h"
#include "../common/watchdog.h"
#include "../common/lod.h"

#pragma comment(lib, "dbghelp.lib")

// RTSS can insert an overlay pass after the render semaphore is signalled,
// leaving the present without a wait for the overlay's final layout transition.
extern "C" __declspec(dllexport) DWORD RTSSHooksCompatibility = 0;

// The sampling profiler of the D3D12 harness: --profile, for what is between
// beginning the command buffer of a frame and having handed it to the queue
#include "../common/profile.inc"

#define INSTANCE_FUNCS(X) \
	X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceQueueFamilyProperties) \
	X(GetPhysicalDeviceMemoryProperties) X(CreateDevice) X(GetDeviceProcAddr) X(CreateWin32SurfaceKHR) \
	X(DestroySurfaceKHR) X(GetPhysicalDeviceSurfaceSupportKHR) X(GetPhysicalDeviceSurfaceCapabilitiesKHR) \
	X(GetPhysicalDeviceSurfaceFormatsKHR) X(GetPhysicalDeviceSurfacePresentModesKHR) X(GetPhysicalDeviceProperties) X(EnumerateDeviceExtensionProperties)

#define DEVICE_FUNCS(X) \
	X(CreateQueryPool) X(DestroyQueryPool) X(GetQueryPoolResults) X(CmdResetQueryPool) X(CmdBeginQuery) X(CmdEndQuery) \
	X(DestroyDevice) X(GetDeviceQueue) X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(GetSwapchainImagesKHR) \
	X(AcquireNextImageKHR) X(QueuePresentKHR) X(CreateImageView) X(DestroyImageView) X(CreateRenderPass) \
	X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateShaderModule) X(DestroyShaderModule) \
	X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateGraphicsPipelines) X(DestroyPipeline) \
	X(CreateComputePipelines) X(CmdDispatch) \
	X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) \
	X(BindBufferMemory) X(MapMemory) X(UnmapMemory) X(CreateCommandPool) X(DestroyCommandPool) \
	X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdCopyBuffer) X(CmdBeginRenderPass) \
	X(CmdEndRenderPass) X(CmdBindPipeline) X(CmdBindVertexBuffers) X(CmdBindIndexBuffer) X(CmdDrawIndexed) \
	X(CmdSetViewport) X(CmdSetScissor) X(CmdSetBlendConstants) X(QueueSubmit) X(QueueWaitIdle) X(DeviceWaitIdle) X(CreateSemaphore) \
	X(DestroySemaphore) X(ResetCommandBuffer) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) \
	X(CreateDescriptorPool) X(DestroyDescriptorPool) X(ResetDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
	X(CmdBindDescriptorSets) X(CmdPipelineBarrier) X(CmdCopyImageToBuffer) X(CreateImage) X(DestroyImage) \
	X(GetImageMemoryRequirements) X(BindImageMemory) X(CmdCopyBufferToImage) X(CreateSampler) X(DestroySampler) \
	X(CmdFillBuffer) X(CmdCopyImage)

static struct {
#define X(name) PFN_vk##name name;
	INSTANCE_FUNCS(X)
	DEVICE_FUNCS(X)
#undef X
} vk;

#define CHECK(call) \
	do { \
		VkResult check_result = (call); \
		if (check_result != VK_SUCCESS) { \
			printf("FAILED %s = %d\n", #call, check_result); \
			exit(1); \
		} \
	} while (0)

static std::vector<uint32_t> load(const char *name)
{
	std::vector<uint32_t> code;
	FILE *file = fopen(name, "rb");
	long bytes;

	if (!file) {
		printf("FAILED no %s\n", name);
		exit(1);
	}
	fseek(file, 0, SEEK_END);
	bytes = ftell(file);
	fseek(file, 0, SEEK_SET);
	code.resize(bytes / 4);
	fread(code.data(), 4, code.size(), file);
	fclose(file);
	return code;
}

static VkPhysicalDeviceMemoryProperties memory_properties;
static VkDevice device;

static VkBuffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags wanted, VkDeviceMemory *memory,
		const void *next = nullptr)
{
	VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	VkMemoryAllocateInfo allocate = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	VkMemoryRequirements requirements;
	VkBuffer buffer;
	uint32_t i;

	info.size = size;
	info.usage = usage;
	info.pNext = next;
	CHECK(vk.CreateBuffer(device, &info, NULL, &buffer));
	vk.GetBufferMemoryRequirements(device, buffer, &requirements);

	for (i = 0; i < memory_properties.memoryTypeCount; i++) {
		if ((requirements.memoryTypeBits & (1u << i))
		    && (memory_properties.memoryTypes[i].propertyFlags & wanted) == wanted)
			break;
	}
	allocate.allocationSize = requirements.size;
	allocate.memoryTypeIndex = i;
	CHECK(vk.AllocateMemory(device, &allocate, NULL, memory));
	CHECK(vk.BindBufferMemory(device, buffer, *memory, 0));
	return buffer;
}

static VkImage make_image(const VkImageCreateInfo &info, VkDeviceMemory *memory)
{
	VkImage image;
	VkMemoryRequirements needs;
	VkMemoryAllocateInfo allocate = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	CHECK(vk.CreateImage(device, &info, NULL, &image));
	vk.GetImageMemoryRequirements(device, image, &needs);
	allocate.allocationSize = needs.size;
	allocate.memoryTypeIndex = std::countr_zero(needs.memoryTypeBits);
	CHECK(vk.AllocateMemory(device, &allocate, NULL, memory));
	CHECK(vk.BindImageMemory(device, image, *memory, 0));
	return image;
}

struct Vertex {
	float pos[3];
	float color[4];
	unsigned char indices[4];
};

static bool probe_d3d11(PFN_D3D11_CREATE_DEVICE create_device)
{
	ID3D11Device *probe;
	ID3D11DeviceContext *context;
	if (!create_device || FAILED(create_device(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
			D3D11_SDK_VERSION, &probe, nullptr, &context))) {
		printf("FAILED creating the D3D11 probe device\n");
		return false;
	}
	context->Release();
	probe->Release();
	return true;
}

int main(int argc, char **argv)
{
	static const Vertex vertices[4] = {
		{ { -0.5f, -0.5f, 0.5f }, { 1, 0, 0, 1 } },
		{ { 0.5f, -0.5f, 0.5f }, { 0, 1, 0, 1 } },
		{ { 0.5f, 0.5f, 0.5f }, { 0, 0, 1, 1 } },
		{ { -0.5f, 0.5f, 0.5f }, { 1, 1, 0, 1 } },
	};
	static const uint16_t indices[6] = { 0, 1, 2, 0, 2, 3 };
	bool instance_path = false, load_dll = true, pool_path = false, share = true, profile = false;
	bool lod = false, transition = false, lod_parts = false, lod_once = false;
	bool lod_packed = false, lod_uniform = false, lod_split = false;
	bool lod_compact = false, lod_mismatch = false, lod_chain = false, lod_reversed = false, lod_automatic = false;
	unsigned lod_base = 0;
	int draws = 1;
	// Presents between those of the frames drawn, each with a submission
	// that draws nothing, as frame generation makes them
	int generated = 0;
	bool wheel = false;
	// --overlay: those presents are made by a thread of their own, as frame
	// generation's pacer does, and their submissions draw 3 indices with the
	// game's pipeline, as an overlay over every picture presented does
	bool overlay = false;
	// --overlay-draws N: the overlay's submission draws its 3 indices N
	// times, as frame generation compositing the UI with draws of its own
	int overlay_draws = 1;
	// --markers: the present of each frame drawn follows a Reflex
	// PRESENT_START marker (VK_NV_low_latency2) with the frame's number
	bool markers = false;
	// --rotate: the swap chain has one image more than the surface needs, and
	// when the driver hands out the image presented last, that one is kept
	// for the next frame and another one acquired, so that no image is
	// presented twice in a row (not with --generated)
	bool rotate = false;
	// --submits N: a frame is drawn by N submissions on the same queue, each
	// drawing the mesh, chained by binary semaphores (the first waits for the
	// acquired image, the last signals the one the present waits for), as an
	// engine that submits many times a frame does
	int submits = 1;
	// --unsignalled-parts: only the last of those signals a semaphore and
	// only the first waits for one, the others go by the order of the queue
	bool unsignalled_parts = false;
	// --record-ahead: all of those are recorded before the first is
	// submitted, as an engine recording on several threads does
	bool record_ahead = false;
	// --unmapped: the memory the texture is filled through is unmapped before
	// the copy is recorded, as the game does for many of its textures
	bool unmapped = false;
	// --map2: that memory is mapped with vkMapMemory2KHR and stays mapped
	bool map2 = false;
	// --bind2: the mesh is bound with vkCmdBindVertexBuffers2EXT and
	// vkCmdBindIndexBuffer2KHR (Vulkan 1.3, VK_EXT_extended_dynamic_state
	// and VK_KHR_maintenance5); --vb2: only its vertex buffer that way
	bool bind2 = false, vb2 = false;
	// --tail: after the draws of the mesh, its first 3 indices are drawn
	// with the vertex and index buffers still bound
	bool transfer = false, tail = false, occlusion = false, dynamic_blend = false;
	bool unused_blend = false, compatible_pass = false, red_only = false;
	bool round_up_last = false;
	// --gpufilled: the GPU fills that buffer with vkCmdCopyBuffer just before
	// the copy to the texture; the CPU never maps it
	bool gpufilled = false;
	// --lowmip: the texture is filled by vkCmdCopyImage from the second level
	// of one twice its size with two levels, as texture streaming makes a
	// texture without its top level
	bool lowmip = false, bc5_fixture = false, bc_color_fixture = false, bc6h_fixture = false, material_array = false, material_pair = false;
	bool material_secondary = false, extra_target = false, material_srgb = false;
	bool staged_signal = false, submit2_fixture = false, khr_instance = false, mip_order = false, block_copy = false;
	bool aux_queue = false, split_present = false, extra_signal = false, relay_signal = false;
	bool inline_refresh = false, refresh_fixture = false, discard_refresh = false, partial_fixture = false, tiled_fixture = false, discard_mip = false;
	// --wide: with --lowmip, that one is 4x1 and the texture 2x1, a side of
	// 1 being that of the level above it too
	bool wide = false;
	// --upload <how>: the order of the upload of vb and ib through the staging
	// buffer, for a draw without --pool. late: the staging buffer is filled
	// after the copies are recorded, before they are submitted. unmapped: it is
	// unmapped before they are recorded. discard: after the upload, a copy of
	// other indices to ib is recorded and the command buffer reset unsubmitted.
	// fill: after the upload, ib is filled with zeroes on the GPU. srcfill:
	// after the upload, the indices in the staging buffer are filled with
	// zeroes on the GPU and copied to ib again, in one submission. lastfill:
	// the command buffer of the last frame fills ib with zeroes before its
	// draw.
	const char *upload = "";
	// --rewrite: halfway through, the indices in the pool are written in
	// another order, which is other indices with another hash for the same draw
	bool rewrite = false;
	// The red and green channels on separate pages identify the frame each SRV read.
	bool bonetick = false;
	bool immediate = false;
	bool pool_transfer = false, pool_no_transfer = false, unmap_pool = false;
	// --cbring N: the constants move to another of N places every frame, as
	// in the ring buffer of a game, and the place before is zeroed
	int cbring = 0;
	// --efmi <file>: the draws of characters as the game of the EFMI mods
	// makes them, for the parts the file lists by the hash and the number
	// of their indices, of --characters characters in --passes passes
	const char *efmi = NULL;
	// --appear N: the parts of the mod of the third column of the list are
	// drawn from frame 120 + mod * N for N frames, and the frames timed
	int appear = 0, groups = 0;
	struct Appearance { int group; double ms[4], record[4]; };
	std::vector<Appearance> appearances;
	int efmi_passes = 5, efmi_characters = 4;
	setvbuf(stdout, NULL, _IONBF, 0);
	double seconds = 8;
	Lockstep lockstep;
	const char *times_path = NULL;
	bool compute = false;
	bool switch_ini = false;
	bool late_entry = false;
	unsigned warmup = 30;
	unsigned frame_limit = 0, resize_frame = 0;
	double min_seconds = 0;
	int reload = 0;
	bool d3d11_first = false;
	bool d3d11_late = false;
	// Each frame the descriptor pool is reset and the sets drawn with are
	// allocated and written again, with as many more of the first layout
	int reset_sets = -1;
	HMODULE loader;
	PFN_vkGetInstanceProcAddr get_instance;
	PFN_vkCreateInstance create_instance;
	int i;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--instance"))
			instance_path = true;
		else if (!strcmp(argv[i], "--compute"))
			compute = true;
		else if (!strcmp(argv[i], "--switch-ini"))
			switch_ini = true;
		else if (!strcmp(argv[i], "--late-entry"))
			late_entry = true;
		else if (!strcmp(argv[i], "--immediate"))
			immediate = true;
		else if (!strcmp(argv[i], "--pool"))
			pool_path = true;
		else if (!strcmp(argv[i], "--nodll"))
			load_dll = false;
		else if (!strcmp(argv[i], "--noext"))
			share = false;
		else if (!strcmp(argv[i], "--profile"))
			profile = true;
		else if (!strcmp(argv[i], "--rewrite"))
			rewrite = true;
		else if (!strcmp(argv[i], "--bonetick"))
			bonetick = true;
		else if (!strcmp(argv[i], "--pool-transfer"))
			pool_transfer = true;
		else if (!strcmp(argv[i], "--pool-no-transfer"))
			pool_no_transfer = true;
		else if (!strcmp(argv[i], "--unmap-pool"))
			unmap_pool = true;
		else if (!strcmp(argv[i], "--reset-sets") && i + 1 < argc)
			reset_sets = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--cbring") && i + 1 < argc)
			cbring = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--appear") && i + 1 < argc)
			appear = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--efmi") && i + 1 < argc)
			efmi = argv[++i];
		else if (!strcmp(argv[i], "--passes") && i + 1 < argc)
			efmi_passes = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--characters") && i + 1 < argc)
			efmi_characters = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--overlay"))
			overlay = true;
		else if (!strcmp(argv[i], "--overlay-draws") && i + 1 < argc)
			overlay_draws = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--unmapped"))
			unmapped = true;
		else if (!strcmp(argv[i], "--map2"))
			map2 = true;
		else if (!strcmp(argv[i], "--lod"))
			lod = true;
		else if (!strcmp(argv[i], "--lod-automatic"))
			lod_automatic = lod = true;
		else if (!strcmp(argv[i], "--lod-packed"))
			lod_packed = lod = true;
		else if (!strcmp(argv[i], "--lod-split"))
			lod_split = lod_packed = lod = true;
		else if (!strcmp(argv[i], "--lod-uniform"))
			lod_uniform = lod_packed = lod = true;
		else if (!strcmp(argv[i], "--lod-shifted"))
			lod_base = 3;
		else if (!strcmp(argv[i], "--lod-transition"))
			transition = lod = pool_path = true;
		else if (!strcmp(argv[i], "--lod-chain"))
			lod_chain = lod = pool_path = true;
		else if (!strcmp(argv[i], "--lod-reversed"))
			lod_reversed = transition = lod = pool_path = true;
		else if (!strcmp(argv[i], "--lod-compact") || !strcmp(argv[i], "--lod-mismatch")) {
			lod_mismatch = !strcmp(argv[i], "--lod-mismatch");
			lod_compact = transition = lod = pool_path = true;
		}
		else if (!strcmp(argv[i], "--lod-once"))
			lod_once = lod = pool_path = true;
		else if (!strcmp(argv[i], "--lod-parts"))
			lod_parts = lod = pool_path = true;
		else if (!strcmp(argv[i], "--bind2"))
			bind2 = vb2 = true;
		else if (!strcmp(argv[i], "--vb2"))
			vb2 = true;
		else if (!strcmp(argv[i], "--occlusion"))
			occlusion = true;
		else if (!strcmp(argv[i], "--transfer"))
			transfer = true;
		else if (!strcmp(argv[i], "--tail"))
			tail = true;
		else if (!strcmp(argv[i], "--dynamic-blend"))
			dynamic_blend = true;
		else if (!strcmp(argv[i], "--unused-blend"))
			unused_blend = true;
		else if (!strcmp(argv[i], "--compatible-pass"))
			compatible_pass = true;
		else if (!strcmp(argv[i], "--red-only"))
			red_only = true;
		else if (!strcmp(argv[i], "--round-up-last"))
			round_up_last = true;
		else if (!strcmp(argv[i], "--gpufilled"))
			gpufilled = true;
		else if (!strcmp(argv[i], "--bc5-khr-instance"))
			bc5_fixture = khr_instance = true;
		else if (!strcmp(argv[i], "--bc5-block-copy"))
			bc5_fixture = block_copy = true;
		else if (!strcmp(argv[i], "--bc5-mip-order"))
			bc5_fixture = mip_order = true;
		else if (!strcmp(argv[i], "--aux-queue"))
			aux_queue = true;
		else if (!strcmp(argv[i], "--aux-queue2"))
			aux_queue = submit2_fixture = true;
		else if (!strcmp(argv[i], "--split-present"))
			aux_queue = split_present = true;
		else if (!strcmp(argv[i], "--extra-signal"))
			aux_queue = extra_signal = true;
		else if (!strcmp(argv[i], "--relay-signal"))
			aux_queue = relay_signal = true;
		else if (!strcmp(argv[i], "--bc5-submit2"))
			bc5_fixture = submit2_fixture = true;
		else if (!strcmp(argv[i], "--bc5-stage"))
			bc5_fixture = submit2_fixture = staged_signal = true;
		else if (!strcmp(argv[i], "--bc5-inline"))
			bc5_fixture = refresh_fixture = inline_refresh = true;
		else if (!strcmp(argv[i], "--bc5-tiles"))
			bc5_fixture = partial_fixture = tiled_fixture = true;
		else if (!strcmp(argv[i], "--bc5-discard-mip"))
			bc5_fixture = partial_fixture = discard_mip = true;
		else if (!strcmp(argv[i], "--bc5-partial"))
			bc5_fixture = partial_fixture = true;
		else if (!strcmp(argv[i], "--bc5-refresh"))
			bc5_fixture = refresh_fixture = true;
		else if (!strcmp(argv[i], "--bc5-discard"))
			bc5_fixture = refresh_fixture = discard_refresh = true;
		else if (!strcmp(argv[i], "--bc5-mip"))
			bc5_fixture = true;
		else if (!strcmp(argv[i], "--bc6h-mip"))
			bc_color_fixture = bc6h_fixture = true;
		else if (!strcmp(argv[i], "--bc7-mip"))
			bc_color_fixture = true;
		else if (!strcmp(argv[i], "--lowmip"))
			lowmip = true;
		else if (!strcmp(argv[i], "--material-pair"))
			material_pair = true;
		else if (!strcmp(argv[i], "--material-srgb"))
			material_srgb = material_pair = true;
		else if (!strcmp(argv[i], "--material-array"))
			material_array = true;
		else if (!strcmp(argv[i], "--material-secondary"))
			material_secondary = true;
		else if (!strcmp(argv[i], "--extra-target"))
			extra_target = true;
		else if (!strcmp(argv[i], "--wide"))
			wide = true;
		else if (!strcmp(argv[i], "--upload") && i + 1 < argc && (!strcmp(argv[i + 1], "late")
		    || !strcmp(argv[i + 1], "unmapped") || !strcmp(argv[i + 1], "discard") || !strcmp(argv[i + 1], "fill")
		    || !strcmp(argv[i + 1], "srcfill") || !strcmp(argv[i + 1], "lastfill")))
			upload = argv[++i];
		else if (!strcmp(argv[i], "--generated") && i + 1 < argc)
			generated = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--submits") && i + 1 < argc)
			submits = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--markers"))
			markers = true;
		else if (!strcmp(argv[i], "--wheel"))
			wheel = true;
		else if (!strcmp(argv[i], "--rotate"))
			rotate = true;
		else if (!strcmp(argv[i], "--unsignalled-parts"))
			unsignalled_parts = true;
		else if (!strcmp(argv[i], "--record-ahead"))
			record_ahead = true;
		else if (!strcmp(argv[i], "--reload") && i + 1 < argc)
			reload = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--d3d11-first"))
			d3d11_first = true;
		else if (!strcmp(argv[i], "--d3d11-late"))
			d3d11_late = true;
		else if (!strcmp(argv[i], "--draws") && i + 1 < argc)
			draws = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--lockstep") && i + 1 < argc) {
			if (!lockstep.parse(argv[++i]))
				return 1;
		}
		else if (!strcmp(argv[i], "--warmup") && i + 1 < argc) {
			int value = atoi(argv[++i]);
			warmup = value > 0 ? value : 1;
		}
		else if (!strcmp(argv[i], "--block") && i + 1 < argc) {
			int value = atoi(argv[++i]);
			lockstep.block = value > 0 ? value : 1;
		}
		else if (!strcmp(argv[i], "--times") && i + 1 < argc)
			times_path = argv[++i];
		else if ((!strcmp(argv[i], "--frames") || !strcmp(argv[i], "--resize")) && i + 1 < argc) {
			const bool resize = !strcmp(argv[i], "--resize");
			const char *value = argv[++i];
			char *end;
			unsigned long long count = strtoull(value, &end, 10);
			if (*value < '0' || *value > '9' || *end || !count || count > UINT_MAX) {
				printf("invalid frame count: %s\n", value);
				return 1;
			}
			if (resize)
				resize_frame = (unsigned)count;
			else
				frame_limit = (unsigned)count;
		}
		else if (!strcmp(argv[i], "--min-seconds") && i + 1 < argc) {
			char *end;
			min_seconds = strtod(argv[++i], &end);
			if (end == argv[i] || *end || !std::isfinite(min_seconds) || min_seconds < 0) {
				printf("invalid minimum duration: %s\n", argv[i]);
				return 1;
			}
		}
		else {
			char *end;
			seconds = strtod(argv[i], &end);
			if (end == argv[i] || *end) {
				printf("unknown argument %s\n", argv[i]);
				return 1;
			}
		}
	}

	const bool present_on_auxiliary = split_present || extra_signal || relay_signal;
	if (present_on_auxiliary && (split_present + extra_signal + relay_signal > 1 || !pool_path || frame_limit < 4 || min_seconds || rotate || generated || resize_frame || markers)) {
		printf("Use one of --split-present, --extra-signal or --relay-signal with --pool --frames N (N >= 4) and no minimum duration, rotation, generated frames, resize or markers\n");
		return 1;
	}
	if (rotate && generated) {
		printf("--rotate does not go with --generated\n");
		return 1;
	}
	if (material_secondary && extra_target) {
		printf("--material-secondary cannot be combined with --extra-target\n");
		return 1;
	}
	if (cbring < 0 || cbring > 32) {
		printf("--cbring takes 0 to 32 places\n");
		return 1;
	}
	if (unmap_pool && (rewrite || bonetick || aux_queue || cbring)) {
		printf("--unmap-pool requires static buffer contents\n");
		return 1;
	}
	if (pool_transfer && pool_no_transfer) {
		printf("Use only one of --pool-transfer and --pool-no-transfer\n");
		return 1;
	}
	if (submits < 1 || submits > 64) {
		printf("--submits takes 1 to 64 submissions\n");
		return 1;
	}
	if ((frame_limit && appear) || (min_seconds && !frame_limit)) {
		printf("--frames cannot be combined with --appear; --min-seconds requires --frames\n");
		return 1;
	}
	// The members of a ring take as many turns, so they need as many timed frames
	if (lockstep.on() && (frame_limit <= warmup || min_seconds)) {
		printf("--lockstep needs more --frames than --warmup and cannot be combined with --min-seconds\n");
		return 1;
	}

	if (load_dll && !LoadLibraryA("d3d11.dll")) {
		printf("FAILED loading d3d11.dll: %lu\n", GetLastError());
		return 1;
	}

	if (reload || d3d11_first) {
		if (reload == 1 || reload == 2) {
			const bool inspect_only = reload == 2;
			HMODULE probe = LoadLibraryExW(L"vulkan-1.dll", NULL, inspect_only ? DONT_RESOLVE_DLL_REFERENCES : 0);
			if (!probe)
				return 1;
			HMODULE unrelated = LoadLibraryW(L"version.dll");
			if (!unrelated || !FreeLibrary(unrelated) || !FreeLibrary(probe))
				return 1;
			HMODULE remaining = GetModuleHandleW(L"vulkan-1.dll");
			if (inspect_only && remaining) {
				printf("FAILED: the inspection-only Vulkan loader was pinned\n");
				return 1;
			}
			if (!inspect_only && load_dll && remaining != probe) {
				printf("FAILED: the executable Vulkan loader was not kept loaded\n");
				return 1;
			}
		}
		// A D3D11 support check opens the log of the DLL as a game would
		auto create_device = (PFN_D3D11_CREATE_DEVICE)GetProcAddress(GetModuleHandleA("d3d11.dll"), "D3D11CreateDevice");
		printf("d3d11.dll %p, D3D11CreateDevice %p\n", GetModuleHandleA("d3d11.dll"), create_device);
		if (d3d11_first) {
			if (!probe_d3d11(create_device))
				return 1;
		} else if (create_device)
			printf("D3D11CreateDevice %p = 0x%lx\n", create_device, create_device(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, NULL, NULL, NULL));
	}

	// --reload 3: the code the DLL patched in vulkan-1.dll put back as it was,
	// as whatever restores changed code would, with the DLL still loaded.
	// What is put back is found in a copy of the file mapped as an image,
	// along the jumps the exports start with there.
	if (reload == 3) {
		HMODULE live = LoadLibraryW(L"vulkan-1.dll");
		wchar_t path[MAX_PATH];
		GetModuleFileNameW(live, path, MAX_PATH);
		// A copy, as mapping the loaded file again hands back the module
		wchar_t copy[MAX_PATH];
		GetTempPathW(MAX_PATH, copy);
		wcscat_s(copy, L"vulkan-1-pristine.dll");
		CopyFileW(path, copy, FALSE);
		HMODULE image = LoadLibraryExW(copy, NULL, LOAD_LIBRARY_AS_IMAGE_RESOURCE);
		printf("vulkan-1.dll %p, its copy mapped at %p\n", live, image);
		BYTE *pristine = (BYTE*)((ULONG_PTR)image & ~(ULONG_PTR)3);
		IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS*)((BYTE*)live + ((IMAGE_DOS_HEADER*)live)->e_lfanew);
		ptrdiff_t size = nt->OptionalHeader.SizeOfImage;
		const char *names[] = { "vkCreateInstance", "vkCreateDevice", "vkGetDeviceProcAddr" };
		for (const char *name : names) {
			ptrdiff_t offset = (BYTE*)GetProcAddress(live, name) - (BYTE*)live;
			int put_back = 0;
			for (int jump = 0; jump < 8 && offset >= 0 && offset + 16 <= size; jump++) {
				BYTE *at = (BYTE*)live + offset, *from = pristine + offset;
				if (memcmp(at, from, 16)) {
					DWORD old;
					VirtualProtect(at, 16, PAGE_EXECUTE_READWRITE, &old);
					memcpy(at, from, 16);
					VirtualProtect(at, 16, old, &old);
					put_back++;
				}
				if (from[0] == 0xE9)
					offset += 5 + *(INT32*)(from + 1);
				else if (from[0] == 0xEB)
					offset += 2 + *(INT8*)(from + 1);
				else
					break;
			}
			printf("%s: %d patched places put back\n", name, put_back);
		}
		FreeLibrary(image);
		LoadLibraryW(L"version.dll");
	}

	loader = LoadLibraryW(L"vulkan-1.dll");
	printf("vulkan-1.dll at %p\n", loader);
	get_instance = (PFN_vkGetInstanceProcAddr)GetProcAddress(loader, "vkGetInstanceProcAddr");
	create_instance = (PFN_vkCreateInstance)get_instance(NULL, "vkCreateInstance");

	const char *instance_extensions[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
	VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
	VkInstanceCreateInfo instance_info = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
	VkInstance instance;
	app.apiVersion = vb2 || submit2_fixture || aux_queue ? VK_API_VERSION_1_3 : VK_API_VERSION_1_1;
	instance_info.pApplicationInfo = &app;
	instance_info.enabledExtensionCount = ARRAYSIZE(instance_extensions);
	instance_info.ppEnabledExtensionNames = instance_extensions;
	CHECK(create_instance(&instance_info, NULL, &instance));

#define X(name) vk.name = (PFN_vk##name)get_instance(instance, "vk" #name);
	INSTANCE_FUNCS(X)
#undef X

	WNDCLASSA window_class = {};
	window_class.lpfnWndProc = DefWindowProcA;
	window_class.hInstance = GetModuleHandle(NULL);
	window_class.lpszClassName = "VkHarness";
	RegisterClassA(&window_class);
	HWND window = CreateWindowA("VkHarness", "VkHarness", WS_OVERLAPPEDWINDOW, 100, 100, 640, 480,
		NULL, NULL, window_class.hInstance, NULL);
	show_harness_window(window);
	auto report_origin = [window]() {
		POINT origin{};
		if (ClientToScreen(window, &origin))
			printf("client origin: %ld %ld\n", origin.x, origin.y);
	};
	report_origin();

	VkWin32SurfaceCreateInfoKHR surface_info = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
	VkSurfaceKHR surface;
	surface_info.hinstance = window_class.hInstance;
	surface_info.hwnd = window;
	CHECK(vk.CreateWin32SurfaceKHR(instance, &surface_info, NULL, &surface));

	VkPhysicalDevice physical_devices[8];
	uint32_t physical_count = ARRAYSIZE(physical_devices);
	if (vk.EnumeratePhysicalDevices(instance, &physical_count, physical_devices) < 0 || !physical_count) {
		printf("FAILED no Vulkan device\n");
		return 1;
	}
	VkPhysicalDevice physical = physical_devices[0];
	VkPhysicalDeviceProperties properties;
	vk.GetPhysicalDeviceProperties(physical, &properties);
	printf("device: %s\n", properties.deviceName);
	vk.GetPhysicalDeviceMemoryProperties(physical, &memory_properties);

	VkQueueFamilyProperties families[16];
	uint32_t family_count = ARRAYSIZE(families), family = 0;
	vk.GetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families);
	for (family = 0; family < family_count; family++) {
		VkBool32 presents = VK_FALSE;
		vk.GetPhysicalDeviceSurfaceSupportKHR(physical, family, surface, &presents);
		if (presents && (families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)
		    && (!compute || (families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)))
			break;
	}
	if (family == family_count) {
		printf("FAILED no queue family that draws and presents\n");
		return 1;
	}

	// The last two as a game has them that shares memory with another API
	std::vector<const char*> device_extensions = { VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
		VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,
		VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME };
	if (!share)
		device_extensions.resize(1);
	if (khr_instance)
		device_extensions.push_back(VK_KHR_COPY_COMMANDS_2_EXTENSION_NAME);
	if (map2)
		device_extensions.push_back(VK_KHR_MAP_MEMORY_2_EXTENSION_NAME);
	VkPhysicalDeviceExtendedDynamicStateFeaturesEXT dynamic_state_features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT };
	VkPhysicalDeviceMaintenance5FeaturesKHR maintenance5_features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR };
	if (vb2) {
		const char *wanted[] = { VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME, VK_KHR_MAINTENANCE_5_EXTENSION_NAME };
		std::vector<VkExtensionProperties> available;
		uint32_t available_count = 0;

		if (properties.apiVersion < VK_API_VERSION_1_3) {
			printf("FAILED the device lacks Vulkan 1.3\n");
			return 1;
		}
		CHECK(vk.EnumerateDeviceExtensionProperties(physical, NULL, &available_count, NULL));
		available.resize(available_count);
		CHECK(vk.EnumerateDeviceExtensionProperties(physical, NULL, &available_count, available.data()));
		for (const char *name : wanted) {
			if (std::none_of(available.begin(), available.begin() + available_count,
					[name](const VkExtensionProperties &found) { return !strcmp(found.extensionName, name); })) {
				printf("FAILED the device lacks %s\n", name);
				return 1;
			}
			device_extensions.push_back(name);
		}
		dynamic_state_features.extendedDynamicState = VK_TRUE;
		dynamic_state_features.pNext = &maintenance5_features;
		maintenance5_features.maintenance5 = VK_TRUE;
	}
	if (markers) {
		const char *wanted[] = { VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_PRESENT_ID_EXTENSION_NAME, VK_NV_LOW_LATENCY_2_EXTENSION_NAME };
		std::vector<VkExtensionProperties> available;
		uint32_t available_count = 0;

		CHECK(vk.EnumerateDeviceExtensionProperties(physical, NULL, &available_count, NULL));
		available.resize(available_count);
		CHECK(vk.EnumerateDeviceExtensionProperties(physical, NULL, &available_count, available.data()));
		for (const char *name : wanted) {
			if (std::none_of(available.begin(), available.begin() + available_count,
					[name](const VkExtensionProperties &found) { return !strcmp(found.extensionName, name); })) {
				printf("FAILED the device lacks %s\n", name);
				return 1;
			}
			device_extensions.push_back(name);
		}
	}
	if (aux_queue && families[family].queueCount < 2) {
		printf("FAILED the fixture requires two graphics queues\n");
		return 1;
	}
	float priorities[] = {1, 1};
	VkDeviceQueueCreateInfo queue_info = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
	VkDeviceCreateInfo device_info = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
	queue_info.queueFamilyIndex = family;
	queue_info.queueCount = aux_queue ? 2 : 1;
	queue_info.pQueuePriorities = priorities;
	VkPhysicalDeviceFeatures features{};
	features.textureCompressionBC = bc5_fixture || bc_color_fixture;
	device_info.pEnabledFeatures = &features;
	device_info.queueCreateInfoCount = 1;
	device_info.pQueueCreateInfos = &queue_info;
	device_info.enabledExtensionCount = (uint32_t)device_extensions.size();
	device_info.ppEnabledExtensionNames = device_extensions.data();
	if (vb2)
		device_info.pNext = &dynamic_state_features;
	VkPhysicalDeviceSynchronization2Features sync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
	if (submit2_fixture) {
		sync2.synchronization2 = VK_TRUE;
		sync2.pNext = const_cast<void*>(device_info.pNext);
		device_info.pNext = &sync2;
	}
	VkPhysicalDeviceTimelineSemaphoreFeatures timeline{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES};
	if (aux_queue) {
		timeline.timelineSemaphore = VK_TRUE;
		timeline.pNext = const_cast<void*>(device_info.pNext);
		device_info.pNext = &timeline;
	}
	CHECK(vk.CreateDevice(physical, &device_info, NULL, &device));

	if (instance_path) {
#define X(name) vk.name = (PFN_vk##name)get_instance(instance, "vk" #name);
		DEVICE_FUNCS(X)
#undef X
	} else {
#define X(name) vk.name = (PFN_vk##name)vk.GetDeviceProcAddr(device, "vk" #name);
		DEVICE_FUNCS(X)
#undef X
	}
#define X(name) if (!vk.name) { printf("FAILED no vk" #name "\n"); return 1; }
	DEVICE_FUNCS(X)
#undef X
	PFN_vkCmdBindVertexBuffers2EXT bind_vertex_buffers2 = NULL;
	PFN_vkCmdBindIndexBuffer2KHR bind_index_buffer2 = NULL;
	if (vb2) {
		bind_vertex_buffers2 = (PFN_vkCmdBindVertexBuffers2EXT)vk.GetDeviceProcAddr(device, "vkCmdBindVertexBuffers2EXT");
		bind_index_buffer2 = (PFN_vkCmdBindIndexBuffer2KHR)vk.GetDeviceProcAddr(device, "vkCmdBindIndexBuffer2KHR");
		if (!bind_vertex_buffers2 || !bind_index_buffer2) {
			printf("FAILED no vkCmdBindVertexBuffers2EXT or vkCmdBindIndexBuffer2KHR\n");
			return 1;
		}
	}

	auto queue_submit2 = (PFN_vkQueueSubmit2)vk.GetDeviceProcAddr(device, "vkQueueSubmit2");
	VkSemaphore early_signal{};
	if (staged_signal) {
		VkSemaphoreCreateInfo semaphore_info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
		CHECK(vk.CreateSemaphore(device, &semaphore_info, nullptr, &early_signal));
	}
	PFN_vkSetLatencyMarkerNV set_latency_marker = NULL;
	if (markers) {
		set_latency_marker = (PFN_vkSetLatencyMarkerNV)vk.GetDeviceProcAddr(device, "vkSetLatencyMarkerNV");
		if (!set_latency_marker) {
			printf("FAILED no vkSetLatencyMarkerNV\n");
			return 1;
		}
	}
	VkQueue queue;
	vk.GetDeviceQueue(device, family, 0, &queue);
	VkQueue auxiliary{};
	VkSemaphore gate{};
	if (aux_queue) {
		vk.GetDeviceQueue(device, family, 1, &auxiliary);
		VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
		type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
		VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
		CHECK(vk.CreateSemaphore(device, &info, nullptr, &gate));
	}

	VkSurfaceCapabilitiesKHR capabilities;
	VkSurfaceFormatKHR formats[64];
	uint32_t format_count = ARRAYSIZE(formats);
	vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &capabilities);
	if (vk.GetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &format_count, formats) < 0 || !format_count) {
		printf("FAILED no surface format\n");
		return 1;
	}

	VkSwapchainCreateInfoKHR swapchain_info = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
	VkSwapchainKHR swapchain;
	swapchain_info.surface = surface;
	swapchain_info.minImageCount = (capabilities.minImageCount < 2 ? 2 : capabilities.minImageCount) + (rotate || split_present ? 1 : 0);
	if (capabilities.maxImageCount && swapchain_info.minImageCount > capabilities.maxImageCount) {
		printf("FAILED the surface takes at most %u images\n", capabilities.maxImageCount);
		return 1;
	}
	swapchain_info.imageFormat = formats[0].format;
	swapchain_info.imageColorSpace = formats[0].colorSpace;
	swapchain_info.imageExtent = capabilities.currentExtent;
	swapchain_info.imageArrayLayers = 1;
	// To read back what the last frame looks like
	swapchain_info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	printf("format: %d\n", formats[0].format);
	swapchain_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	swapchain_info.preTransform = capabilities.currentTransform;
	swapchain_info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
	swapchain_info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
	if (immediate) {
		VkPresentModeKHR modes[16];
		uint32_t count = ARRAYSIZE(modes);
		if (vk.GetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, modes) >= 0)
			for (uint32_t i = 0; i < count; ++i)
				if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR)
					swapchain_info.presentMode = modes[i];
	}
	swapchain_info.clipped = VK_TRUE;
	VkSwapchainLatencyCreateInfoNV latency_info = { VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV };
	latency_info.latencyModeEnable = VK_TRUE;
	if (markers)
		swapchain_info.pNext = &latency_info;
	CHECK(vk.CreateSwapchainKHR(device, &swapchain_info, NULL, &swapchain));

	VkImage images[16];
	uint32_t image_count = ARRAYSIZE(images);
	CHECK(vk.GetSwapchainImagesKHR(device, swapchain, &image_count, images));

	VkAttachmentDescription attachments[2] = {};
	auto &attachment = attachments[0];
	VkAttachmentReference references[] = {
		{ material_secondary ? VK_ATTACHMENT_UNUSED : 0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL },
		{ extra_target ? 1u : 0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL },
	};
	VkSubpassDescription subpass = {};
	VkRenderPassCreateInfo pass_info = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
	VkQueryPool queries = VK_NULL_HANDLE;
	if (occlusion) {
		VkQueryPoolCreateInfo query = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
		query.queryType = VK_QUERY_TYPE_OCCLUSION;
		query.queryCount = 1;
		CHECK(vk.CreateQueryPool(device, &query, nullptr, &queries));
	}
	VkRenderPass pass;
	attachment.format = formats[0].format;
	attachment.samples = VK_SAMPLE_COUNT_1_BIT;
	attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
	attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	attachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	if (extra_target) {
		attachments[1] = attachment;
		attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		attachments[1].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	}
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = material_secondary || extra_target ? 2 : 1;
	subpass.pColorAttachments = references;
	pass_info.attachmentCount = extra_target ? 2 : 1;
	pass_info.pAttachments = attachments;
	pass_info.subpassCount = 1;
	pass_info.pSubpasses = &subpass;
	// Order the initial layout transition after acquire and later loads
	// after submissions without a semaphore (--unsignalled-parts).
	VkSubpassDependency after_parts = {};
	after_parts.srcSubpass = VK_SUBPASS_EXTERNAL;
	after_parts.dstSubpass = 0;
	after_parts.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	after_parts.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
	after_parts.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	after_parts.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
	pass_info.dependencyCount = 1;
	pass_info.pDependencies = &after_parts;
	CHECK(vk.CreateRenderPass(device, &pass_info, NULL, &pass));
	VkRenderPass load_pass;
	attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
	attachment.initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
	CHECK(vk.CreateRenderPass(device, &pass_info, NULL, &load_pass));

	VkImageView views[16][2];
	VkImage targets[16];
	VkDeviceMemory target_memory[16];
	VkFramebuffer framebuffers[16];
	auto create_framebuffers = [&]() {
		for (uint32_t n = 0; n < image_count; n++) {
			VkImageViewCreateInfo view_info = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
			VkFramebufferCreateInfo framebuffer_info = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
			view_info.image = images[n];
			view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
			view_info.format = formats[0].format;
			view_info.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
			CHECK(vk.CreateImageView(device, &view_info, NULL, &views[n][0]));
			if (extra_target) {
				// The D3D12 fallback tracks vkCreateImage attachments but not swapchain images.
				VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
				info.imageType = VK_IMAGE_TYPE_2D;
				info.format = attachment.format;
				info.extent = { capabilities.currentExtent.width, capabilities.currentExtent.height, 1 };
				info.mipLevels = info.arrayLayers = 1;
				info.samples = attachment.samples;
				info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
				view_info.image = targets[n] = make_image(info, &target_memory[n]);
				CHECK(vk.CreateImageView(device, &view_info, NULL, &views[n][1]));
			}
			framebuffer_info.renderPass = pass;
			framebuffer_info.attachmentCount = pass_info.attachmentCount;
			framebuffer_info.pAttachments = views[n];
			framebuffer_info.width = capabilities.currentExtent.width;
			framebuffer_info.height = capabilities.currentExtent.height;
			framebuffer_info.layers = 1;
			CHECK(vk.CreateFramebuffer(device, &framebuffer_info, NULL, &framebuffers[n]));
		}
	};
	unsigned image_presents[ARRAYSIZE(images)] = {};
	auto destroy_framebuffers = [&]() {
		for (uint32_t n = 0; n < image_count; n++) {
			printf("image %u presents: %u\n", n, image_presents[n]);
			image_presents[n] = 0;
			vk.DestroyFramebuffer(device, framebuffers[n], NULL);
			vk.DestroyImageView(device, views[n][0], NULL);
			if (extra_target) {
				vk.DestroyImageView(device, views[n][1], NULL);
				vk.DestroyImage(device, targets[n], NULL);
				vk.FreeMemory(device, target_memory[n], NULL);
			}
		}
	};
	create_framebuffers();
	printf("swapchain: %u x %u, %u images\n", capabilities.currentExtent.width, capabilities.currentExtent.height, image_count);

	std::vector<uint32_t> vs_code = load("vs.spv");
	std::vector<uint32_t> ps_code = load("ps.spv");
	VkShaderModuleCreateInfo module_info = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
	VkShaderModule vs, ps;
	module_info.codeSize = vs_code.size() * 4;
	module_info.pCode = vs_code.data();
	CHECK(vk.CreateShaderModule(device, &module_info, NULL, &vs));
	module_info.codeSize = ps_code.size() * 4;
	module_info.pCode = ps_code.data();
	CHECK(vk.CreateShaderModule(device, &module_info, NULL, &ps));

	// The uniform block of the vertex shader, bound with an offset the way
	// an engine with one buffer for the constants of all its draws does
	// and the bones, as a storage buffer
	VkDescriptorSetLayoutBinding set_bindings[2] = {};
	VkDescriptorSetLayoutCreateInfo set_layout_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	VkDescriptorSetLayout set_layout;
	set_bindings[0].binding = 1;
	set_bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
	set_bindings[0].descriptorCount = 1;
	set_bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	set_bindings[1].binding = 2;
	set_bindings[1].descriptorType = transfer ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	set_bindings[1].descriptorCount = 1;
	set_bindings[1].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
	set_layout_info.bindingCount = 2;
	set_layout_info.pBindings = set_bindings;
	CHECK(vk.CreateDescriptorSetLayout(device, &set_layout_info, NULL, &set_layout));

	// What the fragment shader samples, in a set of its own
	VkDescriptorSetLayoutBinding texture_bindings[3] = {};
	VkDescriptorSetLayout set_layouts[2];
	texture_bindings[0].binding = 2;
	texture_bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	texture_bindings[0].descriptorCount = 1;
	texture_bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	texture_bindings[1].binding = 4;
	texture_bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
	texture_bindings[1].descriptorCount = 1;
	texture_bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	texture_bindings[2] = texture_bindings[0];
	texture_bindings[2].binding = 5;
	const uint32_t texture_count = material_array || material_pair ? 3 : 2;
	set_layout_info.bindingCount = texture_count;
	set_layout_info.pBindings = texture_bindings;
	CHECK(vk.CreateDescriptorSetLayout(device, &set_layout_info, NULL, &set_layouts[1]));
	set_layouts[0] = set_layout;

	const uint32_t extra_sets = reset_sets > 0 ? (uint32_t)reset_sets : 0;
	VkDescriptorPoolSize pool_size[4] = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1 + extra_sets },
		{ set_bindings[1].descriptorType, 1 + extra_sets }, { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, texture_count - 1 }, { VK_DESCRIPTOR_TYPE_SAMPLER, 1 } };
	VkDescriptorPoolCreateInfo descriptor_pool_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
	VkDescriptorPool descriptor_pool;
	descriptor_pool_info.maxSets = 2 + extra_sets;
	descriptor_pool_info.poolSizeCount = 4;
	descriptor_pool_info.pPoolSizes = pool_size;
	CHECK(vk.CreateDescriptorPool(device, &descriptor_pool_info, NULL, &descriptor_pool));

	VkDescriptorSetAllocateInfo set_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	VkDescriptorSet descriptor_sets[2];
	set_info.descriptorPool = descriptor_pool;
	set_info.descriptorSetCount = 2;
	set_info.pSetLayouts = set_layouts;
	CHECK(vk.AllocateDescriptorSets(device, &set_info, descriptor_sets));
	VkDescriptorSet descriptor_set = descriptor_sets[0];

	VkPipelineLayoutCreateInfo layout_info = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	VkPipelineLayout layout;
	layout_info.setLayoutCount = 2;
	layout_info.pSetLayouts = set_layouts;
	CHECK(vk.CreatePipelineLayout(device, &layout_info, NULL, &layout));

	VkPipelineShaderStageCreateInfo stages[2] = {};
	stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = vs;
	stages[0].pName = "main";
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = ps;
	stages[1].pName = "main";

	VkVertexInputBindingDescription bindings[] = {
		{ 0, lod ? 12u : unsigned(sizeof(Vertex)), VK_VERTEX_INPUT_RATE_VERTEX },
		{ 1, 4, VK_VERTEX_INPUT_RATE_VERTEX }, { 2, 32, VK_VERTEX_INPUT_RATE_VERTEX }
	};
	VkVertexInputAttributeDescription attributes[3] = {
		{ 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 },
		{ 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 12 },
		{ 2, 0, VK_FORMAT_R8G8B8A8_UINT, 28 },
	};
	VkPipelineVertexInputStateCreateInfo input = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
	VkPipelineInputAssemblyStateCreateInfo assembly = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
	VkPipelineViewportStateCreateInfo viewport_state = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
	VkPipelineRasterizationStateCreateInfo raster = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
	VkPipelineMultisampleStateCreateInfo multisample = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
	VkPipelineColorBlendAttachmentState blend_attachments[2] = {};
	VkPipelineColorBlendStateCreateInfo blend = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
	VkDynamicState dynamic_states[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS };
	VkPipelineDynamicStateCreateInfo dynamic = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	VkGraphicsPipelineCreateInfo pipeline_info = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
	VkPipeline pipeline;
	if (lod) {
		attributes[1] = {1, 2, VK_FORMAT_R32G32B32A32_SFLOAT, 0};
		if (lod_packed) {
			bindings[0].stride = 16;
			bindings[1].stride = lod_uniform ? 8 : 12;
			bindings[2].stride = 12;
			attributes[1].format = VK_FORMAT_R32G32_SFLOAT;
		}
		attributes[2] = {2, 1, VK_FORMAT_R8G8B8A8_UINT, 0};
		for (auto &binding : bindings)
			binding.binding += lod_base;
		for (auto &attribute : attributes)
			attribute.binding += lod_base;
	}
	input.vertexBindingDescriptionCount = lod ? 3 : 1;
	input.pVertexBindingDescriptions = bindings;
	input.vertexAttributeDescriptionCount = 3;
	input.pVertexAttributeDescriptions = attributes;
	assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	viewport_state.viewportCount = 1;
	viewport_state.scissorCount = 1;
	raster.polygonMode = VK_POLYGON_MODE_FILL;
	raster.cullMode = VK_CULL_MODE_NONE;
	raster.lineWidth = 1;
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
	blend_attachments[0].colorWriteMask = blend_attachments[1].colorWriteMask = red_only ? VK_COLOR_COMPONENT_R_BIT : 0xf;
	blend.attachmentCount = subpass.colorAttachmentCount;
	blend.pAttachments = blend_attachments;
	if (dynamic_blend) {
		for (auto &attachment : blend_attachments) {
			attachment.blendEnable = VK_TRUE;
			attachment.srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR;
			attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
			attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		}
	}
	dynamic.dynamicStateCount = dynamic_blend || unused_blend ? 3 : 2;
	dynamic.pDynamicStates = dynamic_states;
	pipeline_info.stageCount = 2;
	pipeline_info.pStages = stages;
	pipeline_info.pVertexInputState = &input;
	pipeline_info.pInputAssemblyState = &assembly;
	pipeline_info.pViewportState = &viewport_state;
	pipeline_info.pRasterizationState = &raster;
	pipeline_info.pMultisampleState = &multisample;
	pipeline_info.pColorBlendState = &blend;
	pipeline_info.pDynamicState = &dynamic;
	pipeline_info.layout = layout;
	pipeline_info.renderPass = pass;
	if (compatible_pass)
		CHECK(vk.CreateRenderPass(device, &pass_info, NULL, &pipeline_info.renderPass));
	CHECK(vk.CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline));
	VkPipeline lower_pipeline = VK_NULL_HANDLE;
	if (lod_packed) {
		bindings[1].stride = 8;
		CHECK(vk.CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &lower_pipeline));
	}
	if (compatible_pass) {
		vk.DestroyRenderPass(device, pipeline_info.renderPass, NULL);
		pipeline_info.renderPass = pass;
	}
	auto bind_graphics = [&](VkCommandBuffer buffer, VkPipeline graphics) {
		vk.CmdBindPipeline(buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics);
		if (dynamic_blend) {
			const float preserve[4] = {};
			vk.CmdSetBlendConstants(buffer, preserve);
		}
	};
	if (!late_entry) {
		vk.DestroyShaderModule(device, vs, NULL);
		vk.DestroyShaderModule(device, ps, NULL);
	}

	VkPipeline compute_pipeline = VK_NULL_HANDLE;
	if (compute) {
		auto code = load("cs.spv");
		module_info.codeSize = code.size() * sizeof(uint32_t);
		module_info.pCode = code.data();
		VkComputePipelineCreateInfo info = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
		info.layout = layout;
		info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		info.stage.pName = "main";
		CHECK(vk.CreateShaderModule(device, &module_info, NULL, &info.stage.module));
		CHECK(vk.CreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, NULL, &compute_pipeline));
		vk.DestroyShaderModule(device, info.stage.module, NULL);
	}

	// One staging buffer for both, as an allocator would hand out
	VkDeviceMemory staging_memory, vb_memory, ib_memory;
	VkBuffer staging = make_buffer(4096, VK_BUFFER_USAGE_TRANSFER_SRC_BIT
		| (!strcmp(upload, "srcfill") ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : 0),
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &staging_memory);
	VkBuffer vb = make_buffer(sizeof(vertices), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &vb_memory);
	VkBuffer ib = make_buffer(sizeof(indices), VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &ib_memory);
	void *mapped;
	bool late = !strcmp(upload, "late"), staging_mapped = true;
	VkBuffer lod_streams[6]{};
	VkDeviceMemory lod_memory[6]{};
	const unsigned stream_count = lod_split ? 4 : lod_packed ? 2 : lod_compact ? 6 : 3;
	const auto upload_lod = [&]<unsigned Count>(const LodInputs<Count> &inputs) {
		const void *data[]{inputs.positions, inputs.uv, inputs.weights};
		const size_t sizes[]{sizeof(inputs.positions), sizeof(inputs.uv), sizeof(inputs.weights)};
		for (unsigned i = 0; i < stream_count; ++i) {
			const auto stride = sizes[i % 3] / Count;
			lod_streams[i] = make_buffer(stride * (i < 3 ? Count : 3), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &lod_memory[i]);
			CHECK(vk.MapMemory(device, lod_memory[i], 0, VK_WHOLE_SIZE, 0, &mapped));
			if (i < 3)
				memcpy(mapped, data[i], sizes[i]);
			else {
				if (i == 3)
					compact_lod(mapped, inputs.positions);
				else if (i == 4)
					compact_lod(mapped, inputs.uv);
				else
					compact_lod(mapped, inputs.weights);
				if (i == 5 && lod_mismatch)
					static_cast<uint32_t *>(mapped)[4] = 7;
			}
		}
	};
	if (lod_packed) {
		std::ifstream file("Mods/streams.buf", std::ios::binary);
		for (unsigned i = 0; i < 2; ++i) {
			const unsigned bytes = 40 * (i || lod_uniform ? 36 : 40) + 84;
			lod_streams[i] = make_buffer(bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &lod_memory[i]);
			CHECK(vk.MapMemory(device, lod_memory[i], 0, VK_WHOLE_SIZE, 0, &mapped));
			if (!file.read(static_cast<char *>(mapped), bytes))
				return 1;
			if (lod_split && i) {
				for (unsigned slot = 0; slot < 2; ++slot) {
					const unsigned size = slot ? 320 : 640;
					lod_streams[2 + slot] = make_buffer(size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
						VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &lod_memory[2 + slot]);
					void *stream;
					CHECK(vk.MapMemory(device, lod_memory[2 + slot], 0, VK_WHOLE_SIZE, 0, &stream));
					memcpy(stream, static_cast<char *>(mapped) + slot * 640, size);
				}
			}
		}
	} else if (lod_automatic)
		upload_lod(LodInputs<40>{});
	else if (lod)
		upload_lod(LodInputs<>{});
	CHECK(vk.MapMemory(device, staging_memory, 0, VK_WHOLE_SIZE, 0, &mapped));
	if (!late) {
		memcpy((char*)mapped + 256, vertices, sizeof(vertices));
		memcpy((char*)mapped + 1024, indices, sizeof(indices));
	}
	if (!strcmp(upload, "unmapped")) {
		vk.UnmapMemory(device, staging_memory);
		staging_mapped = false;
	}

	VkCommandPoolCreateInfo pool_info = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
	VkCommandBufferAllocateInfo cmd_info = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
	VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	VkCommandPool pool;
	VkCommandBuffer cmd;
	pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
	pool_info.queueFamilyIndex = family;
	CHECK(vk.CreateCommandPool(device, &pool_info, NULL, &pool));
	cmd_info.commandPool = pool;
	cmd_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	cmd_info.commandBufferCount = 1;
	CHECK(vk.AllocateCommandBuffers(device, &cmd_info, &cmd));
	submit.commandBufferCount = 1;
	submit.pCommandBuffers = &cmd;

	VkBufferCopy vb_copy = { 256, 0, sizeof(vertices) }, ib_copy = { 1024, 0, sizeof(indices) };
	CHECK(vk.BeginCommandBuffer(cmd, &begin));
	vk.CmdCopyBuffer(cmd, staging, vb, 1, &vb_copy);
	vk.CmdCopyBuffer(cmd, staging, ib, 1, &ib_copy);
	CHECK(vk.EndCommandBuffer(cmd));
	if (late) {
		memcpy((char*)mapped + 256, vertices, sizeof(vertices));
		memcpy((char*)mapped + 1024, indices, sizeof(indices));
	}
	CHECK(vk.QueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
	CHECK(vk.QueueWaitIdle(queue));
	if (!strcmp(upload, "discard")) {
		static const uint16_t other[6] = { 0, 2, 3, 0, 1, 2 };
		VkBufferCopy other_copy = { 2048, 0, sizeof(other) };

		memcpy((char*)mapped + 2048, other, sizeof(other));
		CHECK(vk.BeginCommandBuffer(cmd, &begin));
		vk.CmdCopyBuffer(cmd, staging, ib, 1, &other_copy);
		CHECK(vk.EndCommandBuffer(cmd));
		CHECK(vk.ResetCommandBuffer(cmd, 0));
	} else if (!strcmp(upload, "fill")) {
		CHECK(vk.BeginCommandBuffer(cmd, &begin));
		vk.CmdFillBuffer(cmd, ib, 0, VK_WHOLE_SIZE, 0);
		CHECK(vk.EndCommandBuffer(cmd));
		CHECK(vk.QueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
		CHECK(vk.QueueWaitIdle(queue));
	} else if (!strcmp(upload, "srcfill")) {
		VkBufferMemoryBarrier filled = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
		filled.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		filled.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		filled.srcQueueFamilyIndex = filled.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		filled.buffer = staging;
		filled.offset = 1024;
		filled.size = sizeof(indices);
		CHECK(vk.BeginCommandBuffer(cmd, &begin));
		vk.CmdFillBuffer(cmd, staging, 1024, sizeof(indices), 0);
		vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 1, &filled, 0, NULL);
		vk.CmdCopyBuffer(cmd, staging, ib, 1, &ib_copy);
		CHECK(vk.EndCommandBuffer(cmd));
		CHECK(vk.QueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
		CHECK(vk.QueueWaitIdle(queue));
	}

	// Or the way of an engine that keeps its meshes in one buffer it has
	// mapped: no copy for Vulkan to see, and the index buffer followed by
	// the vertices after some padding
	VkDeviceMemory pool_memory;
	// A nonempty creation chain keeps the capture hook from adding TRANSFER_SRC.
	// Zero handle types require no external memory.
	VkExternalMemoryBufferCreateInfo local_memory = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO };
	VkBuffer pool_buffer = make_buffer(16 << 20, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT
		| VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | (transfer ? 0 : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)
		| (pool_transfer ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0),
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &pool_memory, pool_no_transfer ? &local_memory : nullptr);
	VkDeviceSize pool_ib = lod_chain ? 240 : 256, pool_vb = 272;
	void *pool_mapped;
	// A white texture of two by two, so that a draw is the colour it was
	// before there was one
	VkImageCreateInfo texture_info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	VkImageViewCreateInfo texture_view_info = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	VkSamplerCreateInfo sampler_info = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	VkImageMemoryBarrier texture_barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
	VkBufferImageCopy texture_copy = {};
	VkDeviceMemory texture_memory, texels_memory;
	VkImage texture;
	VkImageView texture_view;
	VkSampler sampler;
	void *texels_mapped;
	VkDeviceMemory texels_source_memory;
	VkBuffer texels_source = VK_NULL_HANDLE;
	VkDeviceSize texel_bytes = lowmip || bc5_fixture || bc_color_fixture ? 80 : 16;
	if ((bc5_fixture || bc_color_fixture) && (lowmip || gpufilled)) return 1;
	VkBuffer texels = make_buffer(texel_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | (gpufilled ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : 0),
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &texels_memory);
	if (gpufilled) {
		texels_source = make_buffer(16, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &texels_source_memory);
		CHECK(vk.MapMemory(device, texels_source_memory, 0, VK_WHOLE_SIZE, 0, &texels_mapped));
	} else if (map2) {
		PFN_vkMapMemory2KHR map_memory2 = (PFN_vkMapMemory2KHR)vk.GetDeviceProcAddr(device, "vkMapMemory2KHR");
		VkMemoryMapInfoKHR map_info = { VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR };
		map_info.memory = texels_memory;
		map_info.size = VK_WHOLE_SIZE;
		if (!map_memory2) {
			printf("FAILED no vkMapMemory2KHR\n");
			return 1;
		}
		CHECK(map_memory2(device, &map_info, &texels_mapped));
	} else {
		CHECK(vk.MapMemory(device, texels_memory, 0, VK_WHOLE_SIZE, 0, &texels_mapped));
	}
	memset(texels_mapped, 0xff, (size_t)texel_bytes);
	if (bc6h_fixture)
		memset(texels_mapped, 0, 80);
	else if (bc5_fixture || bc_color_fixture)
		for (unsigned block = 0; block < 5; ++block)
			fill_dhash_block((char*)texels_mapped + block * 16, bc_color_fixture, block == 4);
	if (unmapped && map2) {
		PFN_vkUnmapMemory2KHR unmap_memory2 = (PFN_vkUnmapMemory2KHR)vk.GetDeviceProcAddr(device, "vkUnmapMemory2KHR");
		VkMemoryUnmapInfoKHR unmap_info = { VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR };
		unmap_info.memory = texels_memory;
		CHECK(unmap_memory2(device, &unmap_info));
	} else if (unmapped) {
		vk.UnmapMemory(device, texels_memory);
	}
	texture_info.imageType = VK_IMAGE_TYPE_2D;
	texture_info.format = VK_FORMAT_R8G8B8A8_UNORM;
	texture_info.extent = { 2, lowmip && wide ? 1u : 2u, 1 };
	texture_info.mipLevels = 1;
	if (bc5_fixture || bc_color_fixture) {
		texture_info.format = bc6h_fixture ? VK_FORMAT_BC6H_UFLOAT_BLOCK : bc_color_fixture ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC5_UNORM_BLOCK;
		texture_info.extent = {8, 8, 1};
		texture_info.mipLevels = 2;
	}
	texture_info.arrayLayers = material_srgb ? 2 : 1;
	texture_info.samples = VK_SAMPLE_COUNT_1_BIT;
	texture_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	if (material_srgb)
		texture_info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
	texture = make_image(texture_info, &texture_memory);
	texture_view_info.image = texture;
	texture_view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
	texture_view_info.format = texture_info.format;
	texture_view_info.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	texture_view_info.subresourceRange.baseMipLevel = partial_fixture ? 0 : texture_info.mipLevels - 1;
	if (mip_order) {
		texture_view_info.subresourceRange.baseMipLevel = 0;
		texture_view_info.subresourceRange.levelCount = 2;
	}
	CHECK(vk.CreateImageView(device, &texture_view_info, NULL, &texture_view));
	sampler_info.maxLod = 16;
	CHECK(vk.CreateSampler(device, &sampler_info, NULL, &sampler));

	VkImage full = VK_NULL_HANDLE;
	VkDeviceMemory full_memory;
	UINT full_height = wide ? 1 : 4;
	if (lowmip || block_copy) {
		VkImageCreateInfo full_info = texture_info;

		full_info.extent = { 4, full_height, 1 };
		if (block_copy) {
			full_info.format = VK_FORMAT_R32G32B32A32_UINT;
			full_info.extent = {2, 2, 1};
		}
		full_info.mipLevels = 2;
		full_info.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		full = make_image(full_info, &full_memory);
	}

	texture_barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	texture_barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	texture_barrier.srcQueueFamilyIndex = texture_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	texture_barrier.image = texture;
	texture_barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, texture_info.mipLevels, 0, 1};
	texture_copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
	texture_copy.imageExtent = texture_info.extent;
	CHECK(vk.BeginCommandBuffer(cmd, &begin));
	if (gpufilled) {
		VkBufferCopy fill = { 0, 0, 16 };
		VkMemoryBarrier filled = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
		filled.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		filled.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		vk.CmdCopyBuffer(cmd, texels_source, texels, 1, &fill);
		vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &filled, 0, NULL, 0, NULL);
	}
	vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &texture_barrier);
	if (lowmip || block_copy) {
		VkImageMemoryBarrier full_barrier = texture_barrier;
		VkBufferImageCopy levels[2] = {};
		VkImageCopy copy = {};

		full_barrier.image = full;
		full_barrier.subresourceRange.levelCount = 2;
		vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &full_barrier);
		levels[0].imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		levels[0].imageExtent = { 4, full_height, 1 };
		levels[1].bufferOffset = 4 * full_height * 4;
		levels[1].imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, 1 };
		levels[1].imageExtent = texture_info.extent;
		if (block_copy) {
			levels[0].imageExtent = {2, 2, 1};
			levels[1].bufferOffset = 64;
			levels[1].imageExtent = {1, 1, 1};
		}
		vk.CmdCopyBufferToImage(cmd, texels, full, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2, levels);
		full_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		full_barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		full_barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		full_barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &full_barrier);
		copy.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, 1 };
		copy.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		copy.extent = levels[1].imageExtent;
		if (block_copy) copy.dstSubresource.mipLevel = 1;
		vk.CmdCopyImage(cmd, full, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
	} else if (bc5_fixture || bc_color_fixture) {
		VkBufferImageCopy levels[2] = {texture_copy, texture_copy};
		if (partial_fixture && !discard_mip)
			levels[0].imageExtent.height = 4;
		levels[1].bufferOffset = 64;
		levels[1].imageSubresource.mipLevel = 1;
		levels[1].imageExtent = {4, 4, 1};
		if (mip_order)
			std::swap(levels[0], levels[1]);
		if (khr_instance) {
			auto copy = (PFN_vkCmdCopyBufferToImage2KHR)get_instance(instance, "vkCmdCopyBufferToImage2KHR");
			if (!copy) return 1;
			VkBufferImageCopy2 regions[2]{};
			for (unsigned i = 0; i < 2; ++i) {
				regions[i].sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
				regions[i].bufferOffset = levels[i].bufferOffset;
				regions[i].imageSubresource = levels[i].imageSubresource;
				regions[i].imageExtent = levels[i].imageExtent;
			}
			VkCopyBufferToImageInfo2 info{VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2};
			info.srcBuffer = texels;
			info.dstImage = texture;
			info.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			info.regionCount = 2;
			info.pRegions = regions;
			copy(cmd, &info);
		} else {
			vk.CmdCopyBufferToImage(cmd, texels, texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2, levels);
		}
		if (discard_mip) {
			auto discard = texture_barrier;
			discard.subresourceRange.levelCount = 1;
			discard.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				0, 0, nullptr, 0, nullptr, 1, &discard);
		}
		if (tiled_fixture || discard_mip) {
			auto bottom = levels[0];
			bottom.bufferOffset = 32;
			bottom.imageOffset.y = 4;
			bottom.imageExtent.height = 4;
			vk.CmdCopyBufferToImage(cmd, texels, texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bottom);
		}
	} else {
		vk.CmdCopyBufferToImage(cmd, texels, texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &texture_copy);
	}
	texture_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	texture_barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	texture_barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	texture_barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &texture_barrier);
	CHECK(vk.EndCommandBuffer(cmd));
	CHECK(vk.QueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
	CHECK(vk.QueueWaitIdle(queue));

	VkDescriptorImageInfo texture_image = { VK_NULL_HANDLE, texture_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	VkDescriptorImageInfo texture_sampler = { sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
	VkWriteDescriptorSet texture_writes[3] = { { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET }, { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET } };
	texture_writes[0].dstSet = descriptor_sets[1];
	texture_writes[0].dstBinding = 2;
	texture_writes[0].descriptorCount = 1;
	texture_writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	texture_writes[0].pImageInfo = &texture_image;
	texture_writes[1].dstSet = descriptor_sets[1];
	texture_writes[1].dstBinding = 4;
	texture_writes[1].descriptorCount = 1;
	texture_writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
	texture_writes[1].pImageInfo = &texture_sampler;
	VkDescriptorImageInfo array_image = texture_image;
	if (material_array || material_srgb) {
		auto array_view = texture_view_info;
		if (material_srgb)
			array_view.format = VK_FORMAT_R8G8B8A8_SRGB;
		else
			array_view.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
		CHECK(vk.CreateImageView(device, &array_view, NULL, &array_image.imageView));
	}
	if (material_array || material_pair) {
		texture_writes[2] = texture_writes[0];
		texture_writes[2].dstBinding = 5;
		if (material_array || material_srgb)
			texture_writes[2].pImageInfo = &array_image;
	}
	vk.UpdateDescriptorSets(device, texture_count, texture_writes, 0, NULL);

	CHECK(vk.MapMemory(device, pool_memory, 0, VK_WHOLE_SIZE, 0, &pool_mapped));
	memset(pool_mapped, 0xcd, 65536);
	if (lod_chain) {
		static const uint16_t chain_indices[]{0, 1, 2, 0, 2, 1, 0, 2, 3};
		memcpy((char*)pool_mapped + pool_ib, chain_indices, sizeof(chain_indices));
	} else
		memcpy((char*)pool_mapped + pool_ib, indices, sizeof(indices));
	if (lod_reversed) {
		static const uint16_t reversed[]{0, 2, 1};
		memcpy((char*)pool_mapped + pool_ib - sizeof(reversed), reversed, sizeof(reversed));
	}
	memcpy((char*)pool_mapped + pool_vb, vertices, sizeof(vertices));

	// The constants are at 2048 + 4096: where the descriptor says and the
	// offset it is bound with. Floats 12 to 14 and 16 to 18 are the same
	// place, 20 to 22 another.
	VkDescriptorBufferInfo constants_info = { pool_buffer, 2048, 128 };
	VkWriteDescriptorSet constants_write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	uint32_t constants_offset = 4096;
	float constants[32] = {};
	constants[0] = constants[5] = constants[10] = constants[15] = 1;
	constants[12] = constants[16] = 1;
	constants[13] = constants[17] = 2;
	constants[14] = constants[18] = 3;
	constants[20] = 7;
	constants[21] = 8;
	constants[22] = 9;
	// tint[2], which the colour of a vertex is multiplied by
	constants[24] = constants[25] = constants[26] = constants[27] = 1;
	if (transfer)
		constants[12] = constants[13] = constants[14] = 0;
	memcpy((char*)pool_mapped + 2048 + 4096, constants, sizeof(constants));

	// Four bones at 16384. The shader adds the second to the colour, which
	// is nothing here.
	float bones[16] = { 0.25f, 0.5f, 0.75f, 1 };
	VkDescriptorBufferInfo bones_info = { pool_buffer, 16384, 8 << 20 };
	VkWriteDescriptorSet bones_write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
	memcpy((char*)pool_mapped + 16384, bones, sizeof(bones));
	float *range_bone = (float*)((char*)pool_mapped + 16384 + 4096);
	range_bone[0] = 0;
	range_bone[1] = 0.75f;
	range_bone[2] = 0;
	range_bone[3] = 1;
	if (unmap_pool)
		vk.UnmapMemory(device, pool_memory);
	bones_write.dstSet = descriptor_set;
	bones_write.dstBinding = 2;
	bones_write.descriptorCount = 1;
	bones_write.descriptorType = set_bindings[1].descriptorType;
	if (transfer)
		bones_info = { pool_buffer, constants_info.offset + constants_offset, 64 };
	bones_write.pBufferInfo = &bones_info;
	vk.UpdateDescriptorSets(device, 1, &bones_write, 0, NULL);

	VkDeviceMemory shot_memory;
	VkDeviceSize shot_bytes = (VkDeviceSize)capabilities.currentExtent.width * capabilities.currentExtent.height * 4;
	VkBuffer shot = make_buffer(shot_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &shot_memory);
	constants_write.dstSet = descriptor_set;
	constants_write.dstBinding = 1;
	constants_write.descriptorCount = 1;
	constants_write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
	constants_write.pBufferInfo = &constants_info;
	vk.UpdateDescriptorSets(device, 1, &constants_write, 0, NULL);

	struct EfmiPart { uint32_t first, count; int group; };
	std::vector<EfmiPart> efmi_parts;
	const VkDeviceSize EFMI_CBS = 8 << 20, EFMI_IB = 16 << 20, EFMI_VB = 12 << 20, EFMI_SMALL = 15 << 20, EFMI_SIZE = 64 << 20;
	VkPipeline efmi_pipeline = VK_NULL_HANDLE;
	VkDescriptorSetLayout efmi_set_layouts[3];
	VkDescriptorPool efmi_pool;
	VkDeviceMemory efmi_memory;
	VkPipelineLayout efmi_layout = VK_NULL_HANDLE;
	VkDescriptorSet efmi_sets[3] = {};
	VkBuffer efmi_buffer = VK_NULL_HANDLE;
	char *efmi_mapped = NULL;
	if (efmi) {
		// CRC32C, to give a part indices with the hash a mod looks for:
		// all but the last two are what they are, and those two are what
		// makes the hash of all of them the one wanted
		static uint32_t table[256];
		static uint8_t reverse[256];
		for (uint32_t n = 0; n < 256; n++) {
			uint32_t c = n;
			for (int k = 0; k < 8; k++)
				c = (c & 1) ? (c >> 1) ^ 0x82F63B78 : c >> 1;
			table[n] = c;
			reverse[c >> 24] = (uint8_t)n;
		}
		auto crc = [&](const uint8_t *data, size_t bytes) {
			uint32_t c = ~0u;
			for (size_t n = 0; n < bytes; n++)
				c = table[(c ^ data[n]) & 0xff] ^ (c >> 8);
			return ~c;
		};

		efmi_buffer = make_buffer(EFMI_SIZE, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT
			| VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &efmi_memory);
		CHECK(vk.MapMemory(device, efmi_memory, 0, VK_WHOLE_SIZE, 0, (void**)&efmi_mapped));
		memset(efmi_mapped, 0, EFMI_SIZE);

		FILE *list = fopen(efmi, "r");
		uint32_t hash, count, at = 0;
		if (!list) { printf("FAILED no %s\n", efmi); return 1; }
		char list_line[256];
		int group;
		while (fgets(list_line, sizeof(list_line), list)) {
			group = 0;
			if (sscanf(list_line, "%x %u %d", &hash, &count, &group) < 2)
				continue;
			groups = max(groups, group + 1);
			if (count < 3) { printf("FAILED a part of %u indices in %s\n", count, efmi); return 1; }
			if (EFMI_IB + ((VkDeviceSize)at + count) * 2 > EFMI_SIZE) {
				printf("FAILED the indices of %s do not fit in the %llu MB from %llu MB on\n", efmi,
					(unsigned long long)(EFMI_SIZE - EFMI_IB) >> 20, (unsigned long long)EFMI_IB >> 20);
				return 1;
			}
			uint16_t *indices16 = (uint16_t*)(efmi_mapped + EFMI_IB) + at;
			uint8_t *bytes = (uint8_t*)indices16;
			for (uint32_t n = 0; n + 2 < count; n++)
				indices16[n] = (uint16_t)(n % 3 + (hash & 0xff));
			uint32_t state = ~crc(bytes, (count - 2) * 2), wanted = ~hash;
			uint8_t picked[4];
			for (int n = 3; n >= 0; n--) {
				picked[n] = reverse[wanted >> 24];
				wanted = (wanted ^ table[picked[n]]) << 8;
			}
			for (int n = 0; n < 4; n++) {
				bytes[(count - 2) * 2 + n] = (uint8_t)(state ^ picked[n]);
				state = table[picked[n]] ^ (state >> 8);
			}
			if (crc(bytes, count * 2) != hash) { printf("FAILED to give indices the hash %08x\n", hash); return 1; }
			efmi_parts.push_back({ at, count, group });
			at += count;
		}
		fclose(list);
		printf("efmi: %zu parts, %u indices, %d characters, %d passes: %zu draws a frame\n", efmi_parts.size(), at,
			efmi_characters, efmi_passes, efmi_parts.size() * efmi_characters * efmi_passes);

		// Each character somewhere else, which is what tells them apart
		for (int c = 0; c < efmi_characters; c++) {
			float *instance = (float*)(efmi_mapped + EFMI_CBS + c * 65536);
			instance[0] = instance[5] = instance[10] = instance[15] = 1;
			instance[12] = c * 10.0f + 1;
			instance[13] = 2;
			instance[14] = 3;
		}
		for (size_t n = 0; n < (8 << 20) / 4; n++)
			((float*)efmi_mapped)[n] = (float)(n & 1023);

		std::vector<uint32_t> efmi_vs_code = load("efmi_vs.spv");
		std::vector<uint32_t> efmi_ps_code = load("efmi_ps.spv");
		VkShaderModule efmi_vs, efmi_ps;
		module_info.codeSize = efmi_vs_code.size() * 4;
		module_info.pCode = efmi_vs_code.data();
		CHECK(vk.CreateShaderModule(device, &module_info, NULL, &efmi_vs));
		module_info.codeSize = efmi_ps_code.size() * 4;
		module_info.pCode = efmi_ps_code.data();
		CHECK(vk.CreateShaderModule(device, &module_info, NULL, &efmi_ps));

		VkDescriptorSetLayoutBinding frame_bindings[2] = {}, material_bindings[24] = {}, instance_binding = {};
		VkDescriptorSetLayoutCreateInfo efmi_set_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
		frame_bindings[0] = { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT };
		frame_bindings[1] = { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT };
		for (uint32_t n = 0; n < 22; n++)
			material_bindings[n] = { n, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT };
		material_bindings[22] = { 22, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT };
		material_bindings[23] = { 23, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT };
		instance_binding = { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT };
		efmi_set_info.bindingCount = 2;
		efmi_set_info.pBindings = frame_bindings;
		CHECK(vk.CreateDescriptorSetLayout(device, &efmi_set_info, NULL, &efmi_set_layouts[0]));
		efmi_set_info.bindingCount = 24;
		efmi_set_info.pBindings = material_bindings;
		CHECK(vk.CreateDescriptorSetLayout(device, &efmi_set_info, NULL, &efmi_set_layouts[1]));
		efmi_set_info.bindingCount = 1;
		efmi_set_info.pBindings = &instance_binding;
		CHECK(vk.CreateDescriptorSetLayout(device, &efmi_set_info, NULL, &efmi_set_layouts[2]));

		VkDescriptorPoolSize efmi_pool_size[5] = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 }, { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1 },
			{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 }, { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 22 }, { VK_DESCRIPTOR_TYPE_SAMPLER, 1 } };
		VkDescriptorPoolCreateInfo efmi_pool_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
		efmi_pool_info.maxSets = 3;
		efmi_pool_info.poolSizeCount = 5;
		efmi_pool_info.pPoolSizes = efmi_pool_size;
		CHECK(vk.CreateDescriptorPool(device, &efmi_pool_info, NULL, &efmi_pool));
		VkDescriptorSetAllocateInfo efmi_allocate = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
		efmi_allocate.descriptorPool = efmi_pool;
		efmi_allocate.descriptorSetCount = 3;
		efmi_allocate.pSetLayouts = efmi_set_layouts;
		CHECK(vk.AllocateDescriptorSets(device, &efmi_allocate, efmi_sets));

		VkDescriptorBufferInfo frame_info = { efmi_buffer, EFMI_SMALL, 128 }, efmi_bones_info = { efmi_buffer, 0, 8 << 20 };
		VkDescriptorBufferInfo material_info = { efmi_buffer, EFMI_SMALL + 4096, 64 }, instance_info = { efmi_buffer, EFMI_CBS, 65536 };
		std::vector<VkWriteDescriptorSet> efmi_writes;
		auto write_buffer = [&](VkDescriptorSet set, uint32_t at, VkDescriptorType type, const VkDescriptorBufferInfo *info) {
			VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
			write.dstSet = set;
			write.dstBinding = at;
			write.descriptorCount = 1;
			write.descriptorType = type;
			write.pBufferInfo = info;
			efmi_writes.push_back(write);
		};
		write_buffer(efmi_sets[0], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &frame_info);
		write_buffer(efmi_sets[0], 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &efmi_bones_info);
		write_buffer(efmi_sets[1], 23, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &material_info);
		write_buffer(efmi_sets[2], 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, &instance_info);
		for (uint32_t n = 0; n < 23; n++) {
			VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
			write.dstSet = efmi_sets[1];
			write.dstBinding = n;
			write.descriptorCount = 1;
			write.descriptorType = n < 22 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER;
			write.pImageInfo = n < 22 ? &texture_image : &texture_sampler;
			efmi_writes.push_back(write);
		}
		vk.UpdateDescriptorSets(device, (uint32_t)efmi_writes.size(), efmi_writes.data(), 0, NULL);

		VkPipelineLayoutCreateInfo efmi_layout_info = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
		efmi_layout_info.setLayoutCount = 3;
		efmi_layout_info.pSetLayouts = efmi_set_layouts;
		CHECK(vk.CreatePipelineLayout(device, &efmi_layout_info, NULL, &efmi_layout));

		// The streams of a character: position, texture coordinates, bone
		// indices and weights, the position of the frame before, and one
		// every vertex reads the same of
		VkVertexInputBindingDescription efmi_bindings[5] = { { 0, 16, VK_VERTEX_INPUT_RATE_VERTEX }, { 1, 12, VK_VERTEX_INPUT_RATE_VERTEX },
			{ 2, 12, VK_VERTEX_INPUT_RATE_VERTEX }, { 3, 16, VK_VERTEX_INPUT_RATE_VERTEX }, { 4, 0, VK_VERTEX_INPUT_RATE_VERTEX } };
		VkVertexInputAttributeDescription efmi_attributes[6] = {
			{ 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 },
			{ 1, 1, VK_FORMAT_R16G16B16A16_SFLOAT, 0 },
			{ 2, 2, VK_FORMAT_R8G8B8A8_UINT, 0 },
			{ 3, 2, VK_FORMAT_R16G16B16A16_UNORM, 4 },
			{ 4, 3, VK_FORMAT_R32G32B32_SFLOAT, 0 },
			{ 5, 4, VK_FORMAT_R8G8B8A8_UNORM, 0 },
		};
		VkPipelineVertexInputStateCreateInfo efmi_input = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
		VkPipelineShaderStageCreateInfo efmi_stages[2] = { stages[0], stages[1] };
		VkGraphicsPipelineCreateInfo efmi_pipeline_info = pipeline_info;
		efmi_input.vertexBindingDescriptionCount = 5;
		efmi_input.pVertexBindingDescriptions = efmi_bindings;
		efmi_input.vertexAttributeDescriptionCount = 6;
		efmi_input.pVertexAttributeDescriptions = efmi_attributes;
		efmi_stages[0].module = efmi_vs;
		efmi_stages[1].module = efmi_ps;
		efmi_pipeline_info.pStages = efmi_stages;
		efmi_pipeline_info.pVertexInputState = &efmi_input;
		efmi_pipeline_info.layout = efmi_layout;
		CHECK(vk.CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &efmi_pipeline_info, NULL, &efmi_pipeline));
		vk.DestroyShaderModule(device, efmi_vs, NULL);
		vk.DestroyShaderModule(device, efmi_ps, NULL);
	}

	VkSemaphoreCreateInfo semaphore_info = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
	VkSemaphore acquired, rendered, spare;
	CHECK(vk.CreateSemaphore(device, &semaphore_info, NULL, &acquired));
	CHECK(vk.CreateSemaphore(device, &semaphore_info, NULL, &rendered));
	CHECK(vk.CreateSemaphore(device, &semaphore_info, NULL, &spare));
	// --rotate: the image kept for the next frame, whose acquisition signalled spare
	const uint32_t no_image = UINT32_MAX;
	uint32_t held = no_image, presented = no_image;
	uint32_t previous_image = no_image;
	std::binary_semaphore previous_presented{0};
	bool present_stalled = false;
	// The command buffers of the submissions of a frame, the first being cmd,
	// and the semaphores between them: chain[i] is signalled by submission i
	// and waited for by i + 1
	std::vector<VkCommandBuffer> frame_cmds(submits, cmd);
	std::vector<VkSemaphore> chain(submits - 1);
	if (submits > 1) {
		cmd_info.commandBufferCount = submits - 1;
		CHECK(vk.AllocateCommandBuffers(device, &cmd_info, &frame_cmds[1]));
	}
	for (VkSemaphore &semaphore : chain)
		CHECK(vk.CreateSemaphore(device, &semaphore_info, NULL, &semaphore));

	if (profile)
		start_profile();

	ULONGLONG start = GetTickCount64();
	unsigned frames = 0;
	LARGE_INTEGER frequency, before, after;
	std::vector<double> recording_ms, queue_submit_ms;
	// The CPU time of the thread, which leaves out its waits for the GPU
	ULONG64 cycles_before, cycles_after;
	std::vector<ULONG64> cycles;
	QueryPerformanceFrequency(&frequency);
	HANDLE pacer_go = CreateEvent(NULL, FALSE, FALSE, NULL), pacer_done = CreateEvent(NULL, FALSE, FALSE, NULL);
	std::function<void()> pacer_job;
	if (overlay) {
		std::thread([&]() {
			for (;;) {
				WaitForSingleObject(pacer_go, INFINITE);
				pacer_job();
				SetEvent(pacer_done);
			}
		}).detach();
	}
	if (lockstep.on()) {
		lockstep.keep_off_core();
		// A member that hangs has to end, so that the others see it end
		start_frame_watchdog(&lockstep.waiting);
	} else {
		isolate_frame_thread();
	}
	MachineLoad timed_load = machine_load_now();
	LARGE_INTEGER frame_start;
	QueryPerformanceCounter(&frame_start);
	for (bool last = false; !last;) {
		if (late_entry && frames == 8) {
			stages[1].pName = "secondary";
			VkPipeline second;
			CHECK(vk.CreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &second));
			vk.DestroyPipeline(device, second, NULL);
			vk.DestroyShaderModule(device, vs, NULL);
			vk.DestroyShaderModule(device, ps, NULL);
		}
		if (switch_ini && frames == 2 && !MoveFileExW(L"next.ini", L"d3dx.ini", MOVEFILE_REPLACE_EXISTING)) {
			printf("Failed to switch d3dx.ini: %lu\n", GetLastError());
			return 1;
		}
		if (resize_frame && frames == resize_frame) {
			CHECK(vk.DeviceWaitIdle(device));
			if (held != no_image) {
				// Its signal would never be waited for
				vk.DestroySemaphore(device, spare, NULL);
				CHECK(vk.CreateSemaphore(device, &semaphore_info, NULL, &spare));
				held = no_image;
			}
			presented = no_image;
			RECT rect = {0, 0, (LONG)(capabilities.currentExtent.width * 3 / 4),
				(LONG)(capabilities.currentExtent.height * 3 / 4)};
			if (!AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE) ||
			    !SetWindowPos(window, nullptr, 180, 160, rect.right - rect.left, rect.bottom - rect.top,
				SWP_NOACTIVATE | SWP_NOZORDER))
				return 1;
			report_origin();
			CHECK(vk.GetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &capabilities));
			swapchain_info.imageExtent = capabilities.currentExtent;
			swapchain_info.preTransform = capabilities.currentTransform;
			swapchain_info.oldSwapchain = swapchain;
			CHECK(vk.CreateSwapchainKHR(device, &swapchain_info, NULL, &swapchain));
			destroy_framebuffers();
			vk.DestroySwapchainKHR(device, swapchain_info.oldSwapchain, NULL);
			image_count = ARRAYSIZE(images);
			CHECK(vk.GetSwapchainImagesKHR(device, swapchain, &image_count, images));
			create_framebuffers();
			printf("resized at %u: %u x %u, %u images\n", frames, capabilities.currentExtent.width,
				capabilities.currentExtent.height, image_count);
		}
		LONGLONG submit_ticks = 0;
		ULONGLONG elapsed = GetTickCount64() - start;
		last = frame_limit ? frames + 1 >= frame_limit && elapsed >= min_seconds * 1000 : elapsed >= seconds * 1000;
		int in_window = appear && frames >= 120 ? (int)((frames - 120) % appear) : -1;
		int visible = appear && frames >= 120 ? (int)((frames - 120) / appear) : -1;
		if (appear)
			last = frames + 1 >= 120 + (unsigned)(groups * appear);
		VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
		VkRenderPassBeginInfo pass_begin = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
		VkPresentInfoKHR present = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
		VkClearValue clear = {};
		VkViewport viewport = { 0, 0, (float)capabilities.currentExtent.width, (float)capabilities.currentExtent.height, 0, 1 };
		VkRect2D scissor = { { 0, 0 }, capabilities.currentExtent };
		VkDeviceSize zero = 0;
		uint32_t image;
		MSG message;

		while (PeekMessage(&message, NULL, 0, 0, PM_REMOVE))
			DispatchMessage(&message);

		if (held != no_image) {
			image = held;
			held = no_image;
			std::swap(acquired, spare);
		} else {
			CHECK(vk.AcquireNextImageKHR(device, swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &image));
			if (rotate && image == presented) {
				held = image;
				CHECK(vk.AcquireNextImageKHR(device, swapchain, UINT64_MAX, spare, VK_NULL_HANDLE, &image));
				std::swap(acquired, spare);
			}
		}
		presented = image;
		present.waitSemaphoreCount = 1;
		present.pWaitSemaphores = &rendered;
		present.swapchainCount = 1;
		present.pSwapchains = &swapchain;
		present.pImageIndices = &image;

		clear.color.float32[2] = 0.3f;
		pass_begin.renderPass = pass;
		pass_begin.framebuffer = framebuffers[image];
		pass_begin.renderArea = scissor;
		pass_begin.clearValueCount = 1;
		pass_begin.pClearValues = &clear;

		auto refresh_texture = [&](VkCommandBuffer target) {
			VkImageMemoryBarrier barrier = texture_barrier;
			barrier.subresourceRange = texture_view_info.subresourceRange;
			barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
			barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			vk.CmdPipelineBarrier(target, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				0, 0, NULL, 0, NULL, 1, &barrier);
			VkBufferImageCopy copy{};
			copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, 1};
			copy.imageExtent = {4, 4, 1};
			vk.CmdCopyBufferToImage(target, texels, texture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
			std::swap(barrier.srcAccessMask, barrier.dstAccessMask);
			std::swap(barrier.oldLayout, barrier.newLayout);
			vk.CmdPipelineBarrier(target, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				0, 0, NULL, 0, NULL, 1, &barrier);
		};
		if (refresh_fixture && !inline_refresh && frames == 20) {
			CHECK(vk.BeginCommandBuffer(cmd, &begin));
			refresh_texture(cmd);
			CHECK(vk.EndCommandBuffer(cmd));
			if (discard_refresh) {
				CHECK(vk.ResetCommandBuffer(cmd, 0));
			} else {
				VkSubmitInfo upload{VK_STRUCTURE_TYPE_SUBMIT_INFO};
				upload.commandBufferCount = 1;
				upload.pCommandBuffers = &cmd;
				CHECK(vk.QueueSubmit(queue, 1, &upload, VK_NULL_HANDLE));
				CHECK(vk.QueueWaitIdle(queue));
			}
		}
		if (rewrite && (frame_limit ? frames >= frame_limit / 2 : GetTickCount64() - start >= seconds * 500)) {
			static const uint16_t other[6] = { 0, 2, 1, 0, 3, 2 };
			memcpy((char*)pool_mapped + pool_ib, other, sizeof(other));
			rewrite = false;
			printf("rewritten at frame %u\n", frames);
		}
		const bool block_auxiliary = aux_queue && !present_on_auxiliary && last;
		const bool present_previous = split_present && previous_image != no_image;
		const bool signal_frame = (extra_signal || relay_signal) && frames + 2 == frame_limit;
		const uint64_t gate_value = frames + 1;
		if (aux_queue) {
			// Only the final draw has the expected colour. Reading a recycled
			// buffer before the mod's compute pass completes gives black.
			memcpy((char*)pool_mapped + 16384, bones, sizeof(bones));
			if (!last)
				memset((char*)pool_mapped + 16384, 0, 3 * sizeof(float));
			if (block_auxiliary || present_previous || signal_frame) {
				VkTimelineSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
				wait.waitSemaphoreValueCount = 1;
				wait.pWaitSemaphoreValues = &gate_value;
				VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
				VkSubmitInfo block{VK_STRUCTURE_TYPE_SUBMIT_INFO, &wait};
				block.waitSemaphoreCount = 1;
				block.pWaitSemaphores = &gate;
				block.pWaitDstStageMask = &all;
				CHECK(vk.QueueSubmit(present_on_auxiliary ? queue : auxiliary, 1, &block, VK_NULL_HANDLE));
			}
		}
		if (bonetick && pool_path) {
			((float*)((char*)pool_mapped + 16384))[0] = (float)(frames % 200 + 20) / 255.0f;
			range_bone[1] = (float)(235 - frames % 200) / 255.0f;
			memcpy(range_bone + 8, range_bone, 4 * sizeof(float));
		}
		if (cbring) {
			memset((char*)pool_mapped + 2048 + constants_offset, 0, sizeof(constants));
			constants_offset = 4096 + (frames % cbring) * 256;
			memcpy((char*)pool_mapped + 2048 + constants_offset, constants, sizeof(constants));
		}
		// Some of the bones are others every frame
		for (size_t n = 0; efmi && n < 65536; n++)
			((float*)efmi_mapped)[(1 << 18) + n] = (float)(frames + n);
		if (frames == warmup) {
			if (!lockstep.start())
				return 1;
			timed_load = machine_load_now();
		}
		if (frames >= warmup) {
			// Set again for the frame below; the wait for the turn is not part of it
			profiling = false;
			if (!lockstep.before(frames - warmup))
				return 1;
		}
		QueryPerformanceCounter(&before);
		QueryThreadCycleTime(GetCurrentThread(), &cycles_before);
		if (reset_sets >= 0) {
			CHECK(vk.ResetDescriptorPool(device, descriptor_pool, 0));
			CHECK(vk.AllocateDescriptorSets(device, &set_info, descriptor_sets));
			for (uint32_t n = 0; n < texture_count; ++n)
				texture_writes[n].dstSet = descriptor_sets[1];
			bones_write.dstSet = constants_write.dstSet = descriptor_sets[0];
			vk.UpdateDescriptorSets(device, texture_count, texture_writes, 0, NULL);
			vk.UpdateDescriptorSets(device, 1, &bones_write, 0, NULL);
			vk.UpdateDescriptorSets(device, 1, &constants_write, 0, NULL);
			if (extra_sets) {
				std::vector<VkDescriptorSetLayout> extra_layouts(extra_sets, set_layout);
				std::vector<VkDescriptorSet> extra(extra_sets);
				VkDescriptorSetAllocateInfo extra_info = set_info;
				extra_info.descriptorSetCount = extra_sets;
				extra_info.pSetLayouts = extra_layouts.data();
				CHECK(vk.AllocateDescriptorSets(device, &extra_info, extra.data()));
				std::vector<VkWriteDescriptorSet> extra_writes;
				extra_writes.reserve(extra_sets * 2);
				for (VkDescriptorSet set : extra) {
					extra_writes.push_back(bones_write);
					extra_writes.back().dstSet = set;
					extra_writes.push_back(constants_write);
					extra_writes.back().dstSet = set;
				}
				vk.UpdateDescriptorSets(device, (uint32_t)extra_writes.size(), extra_writes.data(), 0, NULL);
			}
		}
		profiling = profile && frames >= 120;
		if (appear)
			profiling = profile && (getenv("STEADY") ? in_window == 5 || in_window == 6 : in_window == 0 || in_window == 1);
		std::jthread release_gate;
		for (int submission = 0; submission < submits; submission++) {
			VkCommandBuffer part_cmd = frame_cmds[submission];
			bool first_part = submission == 0, last_part = submission == submits - 1;
			CHECK(vk.BeginCommandBuffer(part_cmd, &begin));
			if (compute) {
				vk.CmdBindPipeline(part_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, compute_pipeline);
				vk.CmdDispatch(part_cmd, 1, 1, 1);
			}
			if (inline_refresh && first_part && frames >= 20)
				refresh_texture(part_cmd);
			if (first_part && last && !strcmp(upload, "lastfill")) {
				VkBufferMemoryBarrier filled = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
				filled.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				filled.dstAccessMask = VK_ACCESS_INDEX_READ_BIT;
				filled.srcQueueFamilyIndex = filled.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				filled.buffer = ib;
				filled.size = VK_WHOLE_SIZE;
				vk.CmdFillBuffer(part_cmd, ib, 0, VK_WHOLE_SIZE, 0);
				vk.CmdPipelineBarrier(part_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 0, NULL, 1, &filled, 0, NULL);
			}
			pass_begin.renderPass = first_part ? pass : load_pass;
			if (queries)
				vk.CmdResetQueryPool(part_cmd, queries, 0, 1);
			vk.CmdBeginRenderPass(part_cmd, &pass_begin, VK_SUBPASS_CONTENTS_INLINE);
			if (queries)
				vk.CmdBeginQuery(part_cmd, queries, 0, 0);
			if (first_part && efmi) {
				VkBuffer streams[5] = { efmi_buffer, efmi_buffer, efmi_buffer, efmi_buffer, efmi_buffer };
				VkDeviceSize stream_offsets[5] = { EFMI_VB, EFMI_VB, EFMI_VB, EFMI_VB, EFMI_VB };
				bind_graphics(part_cmd, efmi_pipeline);
				vk.CmdSetViewport(part_cmd, 0, 1, &viewport);
				vk.CmdSetScissor(part_cmd, 0, 1, &scissor);
				vk.CmdBindDescriptorSets(part_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, efmi_layout, 0, 2, efmi_sets, 0, NULL);
				vk.CmdBindVertexBuffers(part_cmd, 0, 5, streams, stream_offsets);
				vk.CmdBindIndexBuffer(part_cmd, efmi_buffer, EFMI_IB, VK_INDEX_TYPE_UINT16);
				for (int pass_number = 0; pass_number < efmi_passes; pass_number++) {
					for (int c = 0; c < efmi_characters; c++) {
						uint32_t instance_offset = c * 65536;
						vk.CmdBindDescriptorSets(part_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, efmi_layout, 2, 1, &efmi_sets[2], 1, &instance_offset);
						// A mesh at a time, each from its own place in the buffer
						for (const EfmiPart &part : efmi_parts) {
							if (appear && part.group != visible)
								continue;
							vk.CmdBindIndexBuffer(part_cmd, efmi_buffer, EFMI_IB + part.first * 2, VK_INDEX_TYPE_UINT16);
							vk.CmdDrawIndexed(part_cmd, part.count, 1, 0, 0, 0);
						}
					}
				}
			}
			bind_graphics(part_cmd, pipeline);
			vk.CmdSetViewport(part_cmd, 0, 1, &viewport);
			vk.CmdSetScissor(part_cmd, 0, 1, &scissor);
			vk.CmdBindDescriptorSets(part_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 2, descriptor_sets, 1, &constants_offset);
			const VkBuffer mesh_vb = pool_path ? pool_buffer : vb, mesh_ib = pool_path ? pool_buffer : ib;
			const VkDeviceSize mesh_vb_offset = pool_path ? pool_vb : zero, mesh_ib_offset = pool_path ? pool_ib : zero;
			const VkDeviceSize vb_size = sizeof(vertices);
			const unsigned levels[]{0, 1, 2, 1};
			const unsigned level = lod_chain ? levels[frames / 4 % 4] : 0;
			const bool reduced = lod_chain ? level != 0 : lod_once ? frames >= 12 : transition && (frames / 2) % 2;
			const bool lower = lod_packed && (lod_once || frames >= 3);
			if (lod_packed) {
				if (lower)
					bind_graphics(part_cmd, lower_pipeline);
				const auto buffer = lod_streams[lower];
				const bool split = lower && lod_split;
				const VkBuffer packed[]{split ? lod_streams[2] : buffer, split ? lod_streams[3] : buffer, buffer};
				const VkDeviceSize offsets[]{0, split ? 0u : 640u, lower || lod_uniform ? 960u : 1120u};
				vk.CmdBindVertexBuffers(part_cmd, 0, 3, packed, offsets);
			} else if (lod) {
				const VkDeviceSize offsets[3]{};
				vk.CmdBindVertexBuffers(part_cmd, lod_base, 3, lod_streams + (lod_compact && reduced ? 3 : 0), offsets);
			} else if (vb2)
				bind_vertex_buffers2(part_cmd, 0, 1, &mesh_vb, &mesh_vb_offset, &vb_size, NULL);
			else
				vk.CmdBindVertexBuffers(part_cmd, 0, 1, &mesh_vb, &mesh_vb_offset);
			if (lod_packed)
				vk.CmdBindIndexBuffer(part_cmd, lod_streams[lower], lower || lod_uniform ? 1440 : 1600, VK_INDEX_TYPE_UINT16);
			else if (lod_reversed && reduced)
				vk.CmdBindIndexBuffer(part_cmd, mesh_ib, mesh_ib_offset - 6, VK_INDEX_TYPE_UINT16);
			else if (bind2)
				bind_index_buffer2(part_cmd, mesh_ib, mesh_ib_offset, sizeof(indices), VK_INDEX_TYPE_UINT16);
			else
				vk.CmdBindIndexBuffer(part_cmd, mesh_ib, mesh_ib_offset, VK_INDEX_TYPE_UINT16);
			unsigned saved_control;
			if (round_up_last) {
				saved_control = _mm_getcsr();
				_mm_setcsr((saved_control & ~_MM_ROUND_MASK) | (last ? _MM_ROUND_UP : _MM_ROUND_NEAREST));
			}
			for (int n = 0; n < draws; n++)
				vk.CmdDrawIndexed(part_cmd, lod_packed ? 42 : lod_chain ? 9 - 3 * level : lod_parts || reduced ? 3 : 6, 1, 0, 0, 0);
			if (lod_parts) {
				vk.CmdBindIndexBuffer(part_cmd, mesh_ib, mesh_ib_offset + 6, VK_INDEX_TYPE_UINT16);
				vk.CmdDrawIndexed(part_cmd, 3, 1, 0, 0, 0);
			}
			if (round_up_last)
				_mm_setcsr(saved_control);
			if (tail)
				vk.CmdDrawIndexed(part_cmd, 3, 1, 0, 0, 0);
			if (queries)
				vk.CmdEndQuery(part_cmd, queries, 0);
			vk.CmdEndRenderPass(part_cmd);
			if (last_part && last) {
				VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
				VkBufferImageCopy region = {};
				barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
				barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
				barrier.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
				barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
				barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				barrier.image = images[image];
				barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
				vk.CmdPipelineBarrier(part_cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
					0, NULL, 0, NULL, 1, &barrier);
				region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
				region.imageExtent = { capabilities.currentExtent.width, capabilities.currentExtent.height, 1 };
				vk.CmdCopyImageToBuffer(part_cmd, images[image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot, 1, &region);
				barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
				barrier.dstAccessMask = 0;
				barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
				barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
				vk.CmdPipelineBarrier(part_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
					0, NULL, 0, NULL, 1, &barrier);
			}
			CHECK(vk.EndCommandBuffer(part_cmd));

			if (record_ahead && !last_part)
				continue;
			for (int part = record_ahead ? 0 : submission; part <= submission; part++) {
				VkSubmitInfo part_submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
				part_submit.waitSemaphoreCount = part == 0 || !unsignalled_parts ? 1 : 0;
				part_submit.pWaitSemaphores = part == 0 ? &acquired : &chain[part - 1];
				part_submit.pWaitDstStageMask = &wait_stage;
				part_submit.commandBufferCount = 1;
				part_submit.pCommandBuffers = &frame_cmds[part];
				part_submit.signalSemaphoreCount = part == submits - 1 || !unsignalled_parts ? 1 : 0;
				part_submit.pSignalSemaphores = part == submits - 1 ? &rendered : &chain[part];
				LARGE_INTEGER submit_start, submit_end;
				QueryPerformanceCounter(&submit_start);
				if (!part && (block_auxiliary || present_previous)) {
					auto signal = (PFN_vkSignalSemaphore)vk.GetDeviceProcAddr(device, "vkSignalSemaphore");
					release_gate = std::jthread([=, &previous_presented, &present_stalled] {
						// Bound the cycle if the display queue waits for the next render.
						if (split_present)
							present_stalled |= !previous_presented.try_acquire_for(std::chrono::seconds(2));
						else
							Sleep(150);
						VkSemaphoreSignalInfo go{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
						go.semaphore = gate;
						go.value = gate_value;
						CHECK(signal(device, &go));
					});
				}
				if (!part && block_auxiliary) {
					// An unrelated submit between recording and submitting the game draw
					// must not take its pending GPU work onto the blocked queue.
					if (submit2_fixture) {
						VkSubmitInfo2 empty{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
						CHECK(queue_submit2(auxiliary, 1, &empty, VK_NULL_HANDLE));
					} else {
						VkSubmitInfo empty{VK_STRUCTURE_TYPE_SUBMIT_INFO};
						CHECK(vk.QueueSubmit(auxiliary, 1, &empty, VK_NULL_HANDLE));
					}
				}
				if (submit2_fixture) {
					VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
					wait.semaphore = *part_submit.pWaitSemaphores;
					wait.stageMask = wait_stage;
					VkSemaphoreSubmitInfo signals[2]{};
					signals[0].sType = signals[1].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
					signals[0].semaphore = *part_submit.pSignalSemaphores;
					signals[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
					signals[1].semaphore = early_signal;
					signals[1].stageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
					VkCommandBufferSubmitInfo command{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
					command.commandBuffer = frame_cmds[part];
					VkSubmitInfo2 info{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
					info.commandBufferInfoCount = 1;
					info.pCommandBufferInfos = &command;
					info.waitSemaphoreInfoCount = part_submit.waitSemaphoreCount;
					info.pWaitSemaphoreInfos = &wait;
					info.signalSemaphoreInfoCount = staged_signal ? 2 : part_submit.signalSemaphoreCount;
					info.pSignalSemaphoreInfos = signals;
					CHECK(queue_submit2(queue, 1, &info, VK_NULL_HANDLE));
					if (staged_signal) {
						VkSubmitInfo2 consume{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
						consume.waitSemaphoreInfoCount = 1;
						consume.pWaitSemaphoreInfos = &signals[1];
						CHECK(queue_submit2(queue, 1, &consume, VK_NULL_HANDLE));
					}
				} else {
					CHECK(vk.QueueSubmit(queue, 1, &part_submit, VK_NULL_HANDLE));
				}
				QueryPerformanceCounter(&submit_end);
				submit_ticks += submit_end.QuadPart - submit_start.QuadPart;
				// A binary wait in the next part or present requires the timeline
				// signal it depends on to have already been submitted.
				if (!part && present_previous) {
					VkPresentInfoKHR previous = present;
					previous.pImageIndices = &previous_image;
					previous.pWaitSemaphores = &spare;
					CHECK(vk.QueuePresentKHR(auxiliary, &previous));
					CHECK(vk.QueueWaitIdle(auxiliary));
					previous_presented.release();
					release_gate.join();
					++image_presents[previous_image];
				} else if (!part && signal_frame) {
					VkTimelineSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
					signal.signalSemaphoreValueCount = 1;
					signal.pSignalSemaphoreValues = &gate_value;
					VkSubmitInfo unblock{VK_STRUCTURE_TYPE_SUBMIT_INFO, &signal};
					unblock.signalSemaphoreCount = 1;
					unblock.pSignalSemaphores = &gate;
					CHECK(vk.QueueSubmit(auxiliary, 1, &unblock, VK_NULL_HANDLE));
				}
			}
		}
		// What the presents of frame generation submit
		pass_begin.renderPass = pass;
		submit.waitSemaphoreCount = 1;
		submit.pWaitSemaphores = &acquired;
		submit.pWaitDstStageMask = &wait_stage;
		submit.signalSemaphoreCount = 1;
		submit.pSignalSemaphores = &rendered;
		profiling = false;
		QueryPerformanceCounter(&after);
		QueryThreadCycleTime(GetCurrentThread(), &cycles_after);
		// Not the first frames, which have everything made
		if (frames >= warmup) {
			recording_ms.push_back((double)(after.QuadPart - before.QuadPart) * 1000 / frequency.QuadPart);
			queue_submit_ms.push_back((double)submit_ticks * 1000 / frequency.QuadPart);
			cycles.push_back(cycles_after - cycles_before);
		}

		if (markers) {
			VkSetLatencyMarkerInfoNV marker = { VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV };
			marker.presentID = frames + 1;
			marker.marker = VK_LATENCY_MARKER_PRESENT_START_NV;
			set_latency_marker(device, swapchain, &marker);
		}
		const bool delay_present = split_present && !last && frames + 3 >= frame_limit;
		if (delay_present || signal_frame) {
			VkSubmitInfo display{VK_STRUCTURE_TYPE_SUBMIT_INFO};
			VkPipelineStageFlags all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
			display.waitSemaphoreCount = 1;
			display.pWaitDstStageMask = &all;
			if (relay_signal) {
				display.pWaitSemaphores = &rendered;
				display.signalSemaphoreCount = 1;
				display.pSignalSemaphores = &spare;
				present.pWaitSemaphores = &spare;
			} else {
				// Order any overlay draws on the display queue without replacing
				// the original render signal in the present's wait list.
				VkSubmitInfo extra{VK_STRUCTURE_TYPE_SUBMIT_INFO};
				extra.signalSemaphoreCount = 1;
				extra.pSignalSemaphores = &spare;
				CHECK(vk.QueueSubmit(queue, 1, &extra, VK_NULL_HANDLE));
				display.pWaitSemaphores = &spare;
			}
			CHECK(vk.QueueSubmit(auxiliary, 1, &display, VK_NULL_HANDLE));
			if (delay_present) {
				previous_image = image;
				std::swap(rendered, spare);
			} else {
				CHECK(vk.QueuePresentKHR(auxiliary, &present));
				++image_presents[image];
			}
			CHECK(vk.QueueWaitIdle(auxiliary));
		} else {
			CHECK(vk.QueuePresentKHR(queue, &present));
			++image_presents[image];
		}
		CHECK(vk.QueueWaitIdle(queue));
		if (d3d11_late && frames == 4 &&
		    !probe_d3d11((PFN_D3D11_CREATE_DEVICE)GetProcAddress(GetModuleHandleA("d3d11.dll"), "D3D11CreateDevice")))
			return 1;
		if (wheel && frames >= 10 && !check_wheel(window, frames - 9))
			return 1;
		pacer_job = [&]() {
			for (int n = 0; n < generated; n++) {
				CHECK(vk.AcquireNextImageKHR(device, swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &image));
				pass_begin.framebuffer = framebuffers[image];
				CHECK(vk.BeginCommandBuffer(cmd, &begin));
				vk.CmdBeginRenderPass(cmd, &pass_begin, VK_SUBPASS_CONTENTS_INLINE);
				if (overlay) {
					bind_graphics(cmd, pipeline);
					vk.CmdSetViewport(cmd, 0, 1, &viewport);
					vk.CmdSetScissor(cmd, 0, 1, &scissor);
					vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 2, descriptor_sets, 1, &constants_offset);
					vk.CmdBindVertexBuffers(cmd, 0, 1, &vb, &zero);
					vk.CmdBindIndexBuffer(cmd, ib, 0, VK_INDEX_TYPE_UINT16);
					for (int n = 0; n < overlay_draws; n++)
						vk.CmdDrawIndexed(cmd, 3, 1, 0, 0, 0);
				}
				vk.CmdEndRenderPass(cmd);
				CHECK(vk.EndCommandBuffer(cmd));
				CHECK(vk.QueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
				CHECK(vk.QueuePresentKHR(queue, &present));
				++image_presents[image];
				CHECK(vk.QueueWaitIdle(queue));
			}
		};
		if (overlay) {
			SetEvent(pacer_go);
			WaitForSingleObject(pacer_done, INFINITE);
		} else {
			pacer_job();
		}
		LARGE_INTEGER frame_end;
		QueryPerformanceCounter(&frame_end);
		if (in_window >= 0) {
			if (in_window == 0)
				appearances.push_back({ visible });
			int slot = min(in_window, 3);
			appearances.back().ms[slot] += (double)(frame_end.QuadPart - frame_start.QuadPart) * 1000 / frequency.QuadPart;
			appearances.back().record[slot] += (double)(after.QuadPart - before.QuadPart) * 1000 / frequency.QuadPart;
		}
		frame_start = frame_end;
		// The queue is idle: every frame waits for it
		if (frames >= warmup && lockstep.ends_block(frames - warmup, last)) {
			profiling = false;
			if (!lockstep.pass_turn(last))
				return 1;
		}
		frames++;
		InterlockedIncrement(&frames_done);
	}
	if (appear && !appearances.empty()) {
		std::vector<double> steady, first;
		std::vector<std::pair<double, int>> worst;
		double sum[3] = {}, sum_record = 0;
		int rest = appear - 3;
		for (auto &a : appearances)
			steady.push_back(a.ms[3] / rest);
		std::sort(steady.begin(), steady.end());
		double base = steady[steady.size() / 2];
		for (auto &a : appearances) {
			for (int k = 0; k < 3; k++)
				sum[k] += a.ms[k] - base;
			sum_record += a.record[0] - a.record[3] / rest;
			first.push_back(a.ms[0] - base);
			worst.push_back({ a.ms[0] + a.ms[1] + a.ms[2] - 3 * base, a.group });
		}
		std::sort(first.begin(), first.end());
		std::sort(worst.begin(), worst.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
		printf("appear: %zu mods, steady frame %.3f ms (median, whole frame)\n", appearances.size(), base);
		printf("  first frame over steady: total %.1f ms, mean %.2f, p50 %.2f, p90 %.2f, max %.2f\n", sum[0], sum[0] / appearances.size(),
			first[first.size() / 2], first[(first.size() - 1) * 9 / 10], first.back());
		printf("  of that recording+submitting: total %.1f ms\n", sum_record);
		printf("  second frame over steady: total %.1f ms; third %.1f ms\n", sum[1], sum[2]);
		for (size_t n = 0; n < worst.size() && n < 8; n++)
			printf("  %8.2f ms  mod %d\n", worst[n].first, worst[n].second);
		printf("APPEAR total %.1f ms over %zu mods (first three frames over steady)\n", sum[0] + sum[1] + sum[2], appearances.size());
	}

	stop_profile();
	if (profile) {
		report_profile();
	}
	printf("frames: %u\n", frames);
	if (frames > warmup && lockstep.on())
		lockstep.print_other_processes_busy();
	else if (frames > warmup)
		print_other_processes_busy(timed_load);
	if (times_path) {
		std::vector<double> million_cycles;
		for (ULONG64 n : cycles)
			million_cycles.push_back(n / 1e6);
		if (!lockstep.write_times(times_path, recording_ms, &million_cycles))
			return 1;
	}
	if (bonetick)
		printf("last bone: %u\n", (frames - 1) % 200 + 20);
	if (!recording_ms.empty()) {
		std::sort(recording_ms.begin(), recording_ms.end());
		std::sort(queue_submit_ms.begin(), queue_submit_ms.end());
		std::sort(cycles.begin(), cycles.end());
		printf("recording and submitting: %.3f ms a frame (median)\n", recording_ms[recording_ms.size() / 2]);
		printf("vkQueueSubmit: %.3f ms a frame (median)\n", queue_submit_ms[queue_submit_ms.size() / 2]);
		printf("recording and submitting: %.3f million cycles of the thread a frame (median)\n", cycles[cycles.size() / 2] / 1e6);
	}

	// The middle is within the game's square and the triangle of the test
	// mods, the other only within the triangle
	const unsigned char *pixels;
	uint32_t width = capabilities.currentExtent.width, height = capabilities.currentExtent.height;
	CHECK(vk.MapMemory(device, shot_memory, 0, VK_WHOLE_SIZE, 0, (void**)&pixels));
	const unsigned char *middle = pixels + ((size_t)(height / 2) * width + width / 2) * 4;
	const unsigned char *corner = pixels + ((size_t)(height / 10) * width + width * 3 / 20) * 4;
	printf("middle: %u %u %u %u\n", middle[0], middle[1], middle[2], middle[3]);
	printf("corner: %u %u %u %u\n", corner[0], corner[1], corner[2], corner[3]);
	{
		unsigned long long sum = 1469598103934665603ull;
		for (size_t n = 0; n < (size_t)width * height * 4; n++)
			sum = (sum ^ pixels[n]) * 1099511628211ull;
		printf("picture checksum %016llx\n", sum);
	}

	vk.DeviceWaitIdle(device);
	if (queries) {
		uint64_t samples = 0;
		CHECK(vk.GetQueryPoolResults(device, queries, 0, 1, sizeof(samples), &samples, sizeof(samples), VK_QUERY_RESULT_64_BIT));
		printf("occlusion samples %llu\n", (unsigned long long)samples);
	}
	if (efmi_pipeline) {
		vk.DestroyPipeline(device, efmi_pipeline, NULL);
		vk.DestroyPipelineLayout(device, efmi_layout, NULL);
		vk.DestroyDescriptorPool(device, efmi_pool, NULL);
		for (auto efmi_set_layout : efmi_set_layouts)
			vk.DestroyDescriptorSetLayout(device, efmi_set_layout, NULL);
		vk.DestroyBuffer(device, efmi_buffer, NULL);
		vk.FreeMemory(device, efmi_memory, NULL);
	}
	vk.DestroyBuffer(device, shot, NULL);
	vk.FreeMemory(device, shot_memory, NULL);
	vk.DestroyBuffer(device, pool_buffer, NULL);
	vk.FreeMemory(device, pool_memory, NULL);
	vk.DestroySampler(device, sampler, NULL);
	if (material_array || material_srgb)
		vk.DestroyImageView(device, array_image.imageView, NULL);
	vk.DestroyImageView(device, texture_view, NULL);
	vk.DestroyImage(device, texture, NULL);
	vk.FreeMemory(device, texture_memory, NULL);
	vk.DestroyBuffer(device, texels, NULL);
	vk.FreeMemory(device, texels_memory, NULL);
	if (texels_source) {
		vk.DestroyBuffer(device, texels_source, NULL);
		vk.FreeMemory(device, texels_source_memory, NULL);
	}
	if (full) {
		vk.DestroyImage(device, full, NULL);
		vk.FreeMemory(device, full_memory, NULL);
	}
	vk.DestroyBuffer(device, staging, NULL);
	if (lod) {
		for (unsigned i = 0; i < stream_count; ++i) {
			vk.UnmapMemory(device, lod_memory[i]);
			vk.DestroyBuffer(device, lod_streams[i], NULL);
			vk.FreeMemory(device, lod_memory[i], NULL);
		}
	}
	vk.DestroyBuffer(device, vb, NULL);
	vk.DestroyBuffer(device, ib, NULL);
	if (staging_mapped)
		vk.UnmapMemory(device, staging_memory);
	vk.FreeMemory(device, staging_memory, NULL);
	vk.FreeMemory(device, vb_memory, NULL);
	vk.FreeMemory(device, ib_memory, NULL);
	vk.DestroyPipeline(device, pipeline, NULL);
	if (lower_pipeline)
		vk.DestroyPipeline(device, lower_pipeline, NULL);
	if (compute_pipeline)
		vk.DestroyPipeline(device, compute_pipeline, NULL);
	vk.DestroyPipelineLayout(device, layout, NULL);
	vk.DestroyDescriptorPool(device, descriptor_pool, NULL);
	vk.DestroyDescriptorSetLayout(device, set_layout, NULL);
	vk.DestroyDescriptorSetLayout(device, set_layouts[1], NULL);
	vk.DestroySemaphore(device, acquired, NULL);
	vk.DestroySemaphore(device, rendered, NULL);
	vk.DestroySemaphore(device, spare, NULL);
	if (early_signal)
		vk.DestroySemaphore(device, early_signal, nullptr);
	if (gate)
		vk.DestroySemaphore(device, gate, nullptr);
	for (VkSemaphore semaphore : chain)
		vk.DestroySemaphore(device, semaphore, NULL);
	destroy_framebuffers();
	if (queries)
		vk.DestroyQueryPool(device, queries, nullptr);
	vk.DestroyRenderPass(device, pass, NULL);
	vk.DestroyRenderPass(device, load_pass, NULL);
	vk.DestroyCommandPool(device, pool, NULL);
	vk.DestroySwapchainKHR(device, swapchain, NULL);
	puts("destroying device");
	vk.DestroyDevice(device, NULL);
	puts(present_stalled ? "FAILED previous present blocked behind next render" : "done");
	fflush(stdout);
	// The rest goes with the process
	TerminateProcess(GetCurrentProcess(), present_stalled ? 1 : 0);
	return present_stalled ? 1 : 0;
}
