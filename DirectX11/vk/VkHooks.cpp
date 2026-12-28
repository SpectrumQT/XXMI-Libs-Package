#include "VkHooks.h"
#include "shim/VkShimBridge.h"
#include "VkObjectLifetime.h"

#include <algorithm>
#include <map>
#include <vector>

#include "VkCommon.h"
#include "VkDrawPath.h"
#include "VkTextureDHash.h"
#include "VkDump.h"
#include "VkGpuTiming.h"

#include "util.h"
#include "../D3D11Wrapper.h"
#include "../HookSupport.h"
#include "../Globals.h"
#include "../profiling.h"
#include "../RenderTrace.h"
#include "../dx12/Bridge.h"
#include "../dx12/Dxc.h"
#include "../dx12/DrawPath.h"

// The functions of a device we step into. All of them take a device, queue or
// command buffer first, which is what the continuation is found by.
#define VK_DEVICE_FUNCS(X) \
	X(DestroyDevice) \
	X(GetDeviceQueue) \
	X(GetDeviceQueue2) \
	X(CreateShaderModule) \
	X(DestroyShaderModule) \
	X(CreateGraphicsPipelines) \
	X(CreateComputePipelines) \
	X(DestroyPipeline) \
	X(CreatePipelineLayout) \
	X(DestroyPipelineLayout) \
	X(CreateFramebuffer) \
	X(DestroyFramebuffer) \
	X(CreateRenderPass) \
	X(DestroyRenderPass) \
	X(CmdBeginRenderPass) \
	X(CmdEndRenderPass) \
	X(CmdEndRenderPass2) \
	X(CmdBeginQuery) \
	X(CmdBeginQueryIndexedEXT) \
	X(CmdBeginTransformFeedbackEXT) \
	X(CmdBeginConditionalRenderingEXT) \
	X(CreateBuffer) \
	X(DestroyBuffer) \
	X(BindBufferMemory) \
	X(BindBufferMemory2) \
	X(AllocateMemory) \
	X(MapMemory) \
	X(UnmapMemory) \
	X(MapMemory2KHR) \
	X(UnmapMemory2KHR) \
	X(FreeMemory) \
	X(BeginCommandBuffer) 	X(CmdExecuteCommands) \
	X(FlushMappedMemoryRanges) \
	X(CmdCopyBuffer) \
	X(CmdCopyBuffer2) \
	X(CreateImage) \
	X(DestroyImage) \
	X(CreateImageView) \
	X(DestroyImageView) \
	X(CmdCopyBufferToImage) \
	X(CmdCopyImage) \
	X(CmdCopyImage2) \
	X(AllocateCommandBuffers) \
	X(FreeCommandBuffers) \
	X(ResetCommandBuffer) \
	X(ResetCommandPool) \
	X(DestroyCommandPool) \
	X(CmdBlitImage) \
	X(CmdBlitImage2) \
	X(CmdResolveImage) \
	X(CmdResolveImage2) \
	X(CmdClearColorImage) \
	X(CmdPipelineBarrier) \
	X(CmdPipelineBarrier2) \
	X(CmdCopyBufferToImage2) \
	X(CmdWaitEvents) \
	X(CmdWaitEvents2) \
	X(CmdUpdateBuffer) \
	X(CmdFillBuffer) \
	X(CmdBindPipeline) \
	X(CmdSetBlendConstants) \
	X(CmdBindVertexBuffers) \
	X(CmdBindVertexBuffers2) \
	X(CmdBindIndexBuffer) \
	X(CmdBindIndexBuffer2KHR) \
	X(CreateDescriptorSetLayout) \
	X(DestroyDescriptorSetLayout) \
	X(AllocateDescriptorSets) \
	X(FreeDescriptorSets) \
	X(ResetDescriptorPool) \
	X(DestroyDescriptorPool) \
	X(UpdateDescriptorSets) \
	X(CreateDescriptorUpdateTemplate) \
	X(DestroyDescriptorUpdateTemplate) \
	X(UpdateDescriptorSetWithTemplate) \
	X(CmdBindDescriptorSets) \
	X(CmdBindDescriptorSets2KHR) \
	X(CmdPushDescriptorSetKHR) \
	X(CmdPushDescriptorSetWithTemplateKHR) \
	X(CmdPushDescriptorSet2KHR) \
	X(CmdPushDescriptorSetWithTemplate2KHR) \
	X(CmdBindShadersEXT) \
	X(QueueSubmit) \
	X(QueueSubmit2) \
	X(QueueWaitIdle) \
	X(DeviceWaitIdle) \
	X(CmdDraw) \
	X(CmdDrawIndexed) \
	X(CmdDrawIndirect) \
	X(CmdDrawIndexedIndirect) \
	X(CmdDrawIndirectCount) \
	X(CmdDrawIndexedIndirectCount) \
	X(CmdDispatch) \
	X(CmdDispatchBase) \
	X(CmdDispatchIndirect) \
	X(CreateSwapchainKHR) \
	X(GetSwapchainImagesKHR) \
	X(DestroySwapchainKHR) \
	X(QueuePresentKHR)

struct VkFuncs {
#define X(name) PFN_vk##name name;
	VK_DEVICE_FUNCS(X)
#undef X
};

// What vkGetDeviceProcAddr says of a device, which is where a call to it
// continues. key is what the loader has put at the start of the device and of
// everything that belongs to it, NULL for a slot that is free.
struct VkDispatch {
	void *volatile key;
	VkDevice device;
	VkFuncs next;
	bool native;
	// VK_NV_low_latency2, which no export of the loader has: kept out of
	// VK_DEVICE_FUNCS, whose functions are hooked at the exports as well
	PFN_vkSetLatencyMarkerNV next_set_latency_marker;
};

static VkDispatch dispatch_tables[8];
static SRWLOCK dispatch_lock = SRWLOCK_INIT;

// The originals of the exports, which find the device's functions like the
// loader does for whoever calls an export: where a call goes for a device we
// have no table of
static VkFuncs exports;

volatile UINT vk_frame;

static PFN_vkCreateInstance fnOrigCreateInstance;
static PFN_vkDestroyInstance fnOrigDestroyInstance;
static PFN_vkCreateWin32SurfaceKHR fnOrigCreateWin32SurfaceKHR;
static PFN_vkDestroySurfaceKHR fnOrigDestroySurfaceKHR;
static std::map<VkPhysicalDevice, std::pair<VkInstance, uint32_t>> native_versions;
static PFN_vkCreateDevice fnOrigCreateDevice;
static PFN_vkGetDeviceProcAddr fnOrigGetDeviceProcAddr;
static PFN_vkGetInstanceProcAddr fnOrigGetInstanceProcAddr;
// The instance has a messenger of ours for VkModsAddressBinding
static bool binding_messenger;

static bool mods_enabled()
{
	return G->bIntendedTargetExe && G->extended_rendering && !Dx12IsD3D11Game();
}

static inline const VkDispatch* find_dispatch(void *handle)
{
	void *key = *(void**)handle;
	unsigned i;

	for (i = 0; i < ARRAYSIZE(dispatch_tables); i++) {
		if (dispatch_tables[i].key == key)
			return &dispatch_tables[i];
	}
	return NULL;
}

#define X(name) \
	static inline PFN_vk##name next_##name(void *handle) \
	{ \
		const VkDispatch *dispatch = find_dispatch(handle); \
		return dispatch && dispatch->next.name ? dispatch->next.name : exports.name; \
	}
VK_DEVICE_FUNCS(X)
#undef X

// -----------------------------------------------------------------------------

static bool native_dispatch(void *handle)
{
	if (!VkShimDeviceActive())
		return false;
	auto *dispatch = find_dispatch(handle);
	return dispatch && dispatch->native;
}

static bool draw_path(void *handle)
{
	return vk_mods_active;
}

static void VKAPI_CALL Hooked_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks *allocator)
{
	PFN_vkDestroyDevice next = next_DestroyDevice(device);
	unsigned i;

	if (device) {
		bool native = native_dispatch(device);
		AcquireSRWLockExclusive(&dispatch_lock);
		for (i = 0; i < ARRAYSIZE(dispatch_tables); i++) {
			if (dispatch_tables[i].device == device) {
				dispatch_tables[i].key = NULL;
				dispatch_tables[i].device = NULL;
			}
		}
		ReleaseSRWLockExclusive(&dispatch_lock);
		VkDHashForgetDevice(device);
		VkModsForgetDevice(device);
		VkGpuTimingForgetDevice(device);
		if (native)
			VkShimForgetDevice(device);
		AcquireSRWLockExclusive(&vk_variant_build_lock);
		Dx12ShimLock();
		AcquireSRWLockExclusive(&retained_lock);
		release_retained(device);
		ReleaseSRWLockExclusive(&retained_lock);
		Dx12ShimUnlock();
		ReleaseSRWLockExclusive(&vk_variant_build_lock);
		VkLogInfo("vkDestroyDevice(%p)\n", device);
	}

	next(device, allocator);
}

static VkResult VKAPI_CALL Hooked_vkQueueWaitIdle(VkQueue queue)
{
	VkResult result = next_QueueWaitIdle(queue)(queue);
	if (draw_path(queue) && result == VK_SUCCESS && G->track_texture_subresources)
		VkDHashIdle(VK_NULL_HANDLE, queue);
	return result;
}

static VkResult VKAPI_CALL Hooked_vkDeviceWaitIdle(VkDevice device)
{
	VkResult result = next_DeviceWaitIdle(device)(device);
	if (draw_path(device) && result == VK_SUCCESS && G->track_texture_subresources)
		VkDHashIdle(device, VK_NULL_HANDLE);
	return result;
}

static void VKAPI_CALL Hooked_vkGetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue *queue)
{
	next_GetDeviceQueue(device)(device, family, index, queue);
	if (VkShimDeviceActive() && queue && *queue)
		VkShimQueue(device, *queue, family);
	if (draw_path(device) && queue && *queue) {
		VkModsQueue(device, *queue, family);
		VkGpuTimingQueue(device, *queue, family);
		VkDHashQueue(device, *queue, family);
	}
}

static void VKAPI_CALL Hooked_vkGetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2 *info, VkQueue *queue)
{
	next_GetDeviceQueue2(device)(device, info, queue);
	if (VkShimDeviceActive() && info && !info->flags && queue && *queue)
		VkShimQueue(device, *queue, info->queueFamilyIndex);
	if (draw_path(device) && info && queue && *queue) {
		VkModsQueue(device, *queue, info->queueFamilyIndex);
		VkGpuTimingQueue(device, *queue, info->queueFamilyIndex);
		if (!info->flags)
			VkDHashQueue(device, *queue, info->queueFamilyIndex);
	}
}

static VkResult VKAPI_CALL Hooked_vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkShaderModule *module)
{
	VkResult result = next_CreateShaderModule(device)(device, info, allocator, module);

	if (result == VK_SUCCESS && module && *module) {
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);

		if (vk_dump_active)
			VkDumpShaderModule(*module, info);
		if (draw_path(device))
			VkModsShaderModule(*module, info);
	}
	return result;
}

static void VKAPI_CALL Hooked_vkDestroyShaderModule(VkDevice device, VkShaderModule module, const VkAllocationCallbacks *allocator)
{
	Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);

	// Building a variant for mod vertices can require the module after the game releases it.
	if (retain_object(&RetainedObjects::shaders, device, module, allocator, next_DestroyShaderModule(device)))
		return;
	if (allocator)
		VkModsRetirePipelineObject(VK_OBJECT_TYPE_SHADER_MODULE, (uint64_t)module);
	if (module && vk_dump_active)
		VkDumpForgetShaderModule(module);
	if (module)
		VkModsForgetShaderModule(module);
	Profiling::Spike::Scope::Paused driver(spike);
	next_DestroyShaderModule(device)(device, module, allocator);
}

static VkResult VKAPI_CALL Hooked_vkCreateGraphicsPipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
		const VkGraphicsPipelineCreateInfo *infos, const VkAllocationCallbacks *allocator, VkPipeline *pipelines)
{
	VkResult result = next_CreateGraphicsPipelines(device)(device, cache, count, infos, allocator, pipelines);
	Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);
	uint32_t i;

	// Vulkan returns any successful handles even when the batch fails.
	for (i = 0; pipelines && i < count; i++) {
		if (!pipelines[i])
			continue;
		if (vk_dump_active)
			VkDumpGraphicsPipeline(pipelines[i], &infos[i]);
		if (draw_path(device))
			VkModsGraphicsPipeline(pipelines[i], &infos[i]);
	}
	return result;
}

static VkResult VKAPI_CALL Hooked_vkCreateComputePipelines(VkDevice device, VkPipelineCache cache, uint32_t count,
		const VkComputePipelineCreateInfo *infos, const VkAllocationCallbacks *allocator, VkPipeline *pipelines)
{
	VkResult result = next_CreateComputePipelines(device)(device, cache, count, infos, allocator, pipelines);
	uint32_t i;

	for (i = 0; pipelines && i < count; i++) {
		if (!pipelines[i])
			continue;
		if (vk_dump_active)
			VkDumpComputePipeline(pipelines[i], &infos[i]);
		if (draw_path(device))
			VkModsComputePipeline(pipelines[i], &infos[i]);
	}
	return result;
}

static void VKAPI_CALL Hooked_vkDestroyPipeline(VkDevice device, VkPipeline pipeline, const VkAllocationCallbacks *allocator)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);

		if (pipeline && vk_dump_active)
			VkDumpForgetPipeline(pipeline);
		if (pipeline && draw_path(device))
			VkModsForgetPipeline(pipeline);
	}
	next_DestroyPipeline(device)(device, pipeline, allocator);
}

static VkResult VKAPI_CALL Hooked_vkCreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkPipelineLayout *layout)
{
	VkResult result = next_CreatePipelineLayout(device)(device, info, allocator, layout);

	if (result == VK_SUCCESS && layout && *layout && draw_path(device)) {
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);
		VkModsPipelineLayout(*layout, info);
	}
	return result;
}

static void VKAPI_CALL Hooked_vkDestroyPipelineLayout(VkDevice device, VkPipelineLayout layout, const VkAllocationCallbacks *allocator)
{
	if (!retain_object(&RetainedObjects::pipeline_layouts, device, layout, allocator, next_DestroyPipelineLayout(device))) {
		if (allocator)
			VkModsRetirePipelineObject(VK_OBJECT_TYPE_PIPELINE_LAYOUT, (uint64_t)layout);
		if (layout)
			VkModsForgetPipelineLayout(layout);
		next_DestroyPipelineLayout(device)(device, layout, allocator);
	}
}

static VkResult VKAPI_CALL Hooked_vkCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkFramebuffer *framebuffer)
{
	auto result = next_CreateFramebuffer(device)(device, info, allocator, framebuffer);
	if (result == VK_SUCCESS && draw_path(device) && !(info->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT))
		VkModsFramebuffer(device, *framebuffer, info);
	return result;
}

static void VKAPI_CALL Hooked_vkDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer, const VkAllocationCallbacks *allocator)
{
	if (draw_path(device))
		VkModsFramebuffer(device, framebuffer, nullptr);
	next_DestroyFramebuffer(device)(device, framebuffer, allocator);
}

static VkResult VKAPI_CALL Hooked_vkCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkRenderPass *pass)
{
	auto result = next_CreateRenderPass(device)(device, info, allocator, pass);
	if (result == VK_SUCCESS && draw_path(device))
		VkModsRenderPass(device, *pass, *info);
	return result;
}

static void VKAPI_CALL Hooked_vkCmdBeginRenderPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo *info, VkSubpassContents contents)
{
	if (draw_path(cmd))
		VkModsBeginPass(cmd, *info, contents);
	next_CmdBeginRenderPass(cmd)(cmd, info, contents);
}

static void VKAPI_CALL Hooked_vkCmdEndRenderPass(VkCommandBuffer cmd)
{
	if (draw_path(cmd))
		VkModsEndPass(cmd);
	next_CmdEndRenderPass(cmd)(cmd);
}

static void VKAPI_CALL Hooked_vkCmdEndRenderPass2(VkCommandBuffer cmd, const VkSubpassEndInfo *info)
{
	if (draw_path(cmd))
		VkModsEndPass(cmd);
	next_CmdEndRenderPass2(cmd)(cmd, info);
}

static void VKAPI_CALL Hooked_vkCmdBeginQuery(VkCommandBuffer cmd, VkQueryPool pool, uint32_t query, VkQueryControlFlags flags)
{
	if (draw_path(cmd))
		VkModsDisablePassRestart(cmd);
	next_CmdBeginQuery(cmd)(cmd, pool, query, flags);
}

static void VKAPI_CALL Hooked_vkCmdBeginQueryIndexedEXT(VkCommandBuffer cmd, VkQueryPool pool, uint32_t query,
		VkQueryControlFlags flags, uint32_t index)
{
	if (draw_path(cmd))
		VkModsDisablePassRestart(cmd);
	next_CmdBeginQueryIndexedEXT(cmd)(cmd, pool, query, flags, index);
}

static void VKAPI_CALL Hooked_vkCmdBeginTransformFeedbackEXT(VkCommandBuffer cmd, uint32_t first, uint32_t count,
		const VkBuffer *buffers, const VkDeviceSize *offsets)
{
	if (draw_path(cmd))
		VkModsDisablePassRestart(cmd);
	next_CmdBeginTransformFeedbackEXT(cmd)(cmd, first, count, buffers, offsets);
}

static void VKAPI_CALL Hooked_vkCmdBeginConditionalRenderingEXT(VkCommandBuffer cmd, const VkConditionalRenderingBeginInfoEXT *info)
{
	if (draw_path(cmd))
		VkModsDisablePassRestart(cmd);
	next_CmdBeginConditionalRenderingEXT(cmd)(cmd, info);
}

static void VKAPI_CALL Hooked_vkDestroyRenderPass(VkDevice device, VkRenderPass pass, const VkAllocationCallbacks *allocator)
{
	if (draw_path(device))
		VkModsForgetRenderPass(device, pass);
	if (!retain_object(&RetainedObjects::render_passes, device, pass, allocator, next_DestroyRenderPass(device))) {
		if (allocator)
			VkModsRetirePipelineObject(VK_OBJECT_TYPE_RENDER_PASS, (uint64_t)pass);
		next_DestroyRenderPass(device)(device, pass, allocator);
	}
}

static VkResult VKAPI_CALL Hooked_vkCreateBuffer(VkDevice device, const VkBufferCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkBuffer *buffer)
{
	auto create = next_CreateBuffer(device);
	VkBufferCreateInfo readable;
	VkResult result;
	if (draw_path(device) && G->hunting && !info->flags && !info->pNext && !(info->usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT)
			&& (info->usage & (VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
			VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT))) {
		readable = *info;
		readable.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
		result = create(device, &readable, allocator, buffer);
		if (result == VK_SUCCESS)
			info = &readable;
		else
			result = create(device, info, allocator, buffer);
	} else
		result = create(device, info, allocator, buffer);

	if (result == VK_SUCCESS && buffer && *buffer) {
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);

		if (vk_dump_active)
			VkDumpBufferCreated(*buffer, info);
		if (draw_path(device))
			VkModsBufferCreated(*buffer, info);
	}
	return result;
}

static void VKAPI_CALL Hooked_vkDestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks *allocator)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);

		if (buffer && vk_dump_active)
			VkDumpForgetBuffer(buffer);
		if (buffer && draw_path(device))
			VkModsForgetBuffer(buffer);
	}
	next_DestroyBuffer(device)(device, buffer, allocator);
}

static void buffer_bound(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
	Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);

	if (vk_dump_active)
		VkDumpBufferBound(buffer, memory, offset);
	if (draw_path(device))
		VkModsBufferBound(buffer, memory, offset);
}

static VkResult VKAPI_CALL Hooked_vkBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
	VkResult result = next_BindBufferMemory(device)(device, buffer, memory, offset);

	if (result == VK_SUCCESS)
		buffer_bound(device, buffer, memory, offset);
	return result;
}

static VkResult VKAPI_CALL Hooked_vkBindBufferMemory2(VkDevice device, uint32_t count, const VkBindBufferMemoryInfo *infos)
{
	VkResult result = next_BindBufferMemory2(device)(device, count, infos);
	uint32_t i;

	for (i = 0; result == VK_SUCCESS && i < count; i++)
		buffer_bound(device, infos[i].buffer, infos[i].memory, infos[i].memoryOffset);
	return result;
}

static VkResult VKAPI_CALL Hooked_vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info,
		const VkAllocationCallbacks *allocator, VkDeviceMemory *memory)
{
	VkResult result = next_AllocateMemory(device)(device, info, allocator, memory);

	if (result == VK_SUCCESS && draw_path(device) && info && memory && *memory) {
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);
		VkModsMemoryAllocated(device, *memory, info);
	}
	return result;
}

// What the draw path reads through a mapping of its own must not have the
// game map, unmap or free the same memory meanwhile
static SRWLOCK* lock_memory(VkDevice device, VkDeviceMemory memory)
{
	SRWLOCK *lock = memory && draw_path(device) ? VkModsMapLock(memory) : NULL;

	if (lock) {
		Profiling::Spike::Scope spike(Profiling::Spike::LOCK_WAIT, L"memory the draw path reads (Vulkan)");
		AcquireSRWLockExclusive(lock);
	}
	return lock;
}

static void unlock_memory(SRWLOCK *lock)
{
	if (lock)
		ReleaseSRWLockExclusive(lock);
}

static VkResult VKAPI_CALL Hooked_vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset,
		VkDeviceSize size, VkMemoryMapFlags flags, void **data)
{
	Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_MEMORY);
	SRWLOCK *lock = lock_memory(device, memory);
	VkResult result;

	{
		Profiling::Spike::Scope::Paused driver(spike);
		result = next_MapMemory(device)(device, memory, offset, size, flags, data);
	}

	if (result == VK_SUCCESS && data && *data) {
		if (vk_dump_active)
			VkDumpMemoryMapped(memory, offset, size, *data);
		if (draw_path(device))
			VkModsMemoryMapped(memory, offset, size, *data);
	}
	unlock_memory(lock);
	return result;
}

static void VKAPI_CALL Hooked_vkUnmapMemory(VkDevice device, VkDeviceMemory memory)
{
	Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_MEMORY);
	SRWLOCK *lock = lock_memory(device, memory);

	if (vk_dump_active)
		VkDumpMemoryUnmapped(memory);
	if (draw_path(device))
		VkModsMemoryUnmapped(memory);
	{
		Profiling::Spike::Scope::Paused driver(spike);
		next_UnmapMemory(device)(device, memory);
	}
	unlock_memory(lock);
}

// Also what Vulkan 1.4 has as vkMapMemory2 and vkUnmapMemory2, see
// Hooked_vkGetDeviceProcAddr
static VkResult VKAPI_CALL Hooked_vkMapMemory2KHR(VkDevice device, const VkMemoryMapInfoKHR *info, void **data)
{
	Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_MEMORY);
	SRWLOCK *lock = lock_memory(device, info ? info->memory : VK_NULL_HANDLE);
	VkResult result;

	{
		Profiling::Spike::Scope::Paused driver(spike);
		result = next_MapMemory2KHR(device)(device, info, data);
	}

	if (result == VK_SUCCESS && info && data && *data) {
		if (vk_dump_active)
			VkDumpMemoryMapped(info->memory, info->offset, info->size, *data);
		if (draw_path(device))
			VkModsMemoryMapped(info->memory, info->offset, info->size, *data);
	}
	unlock_memory(lock);
	return result;
}

static VkResult VKAPI_CALL Hooked_vkUnmapMemory2KHR(VkDevice device, const VkMemoryUnmapInfoKHR *info)
{
	Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_MEMORY);
	SRWLOCK *lock = lock_memory(device, info ? info->memory : VK_NULL_HANDLE);
	VkResult result;

	if (info && vk_dump_active)
		VkDumpMemoryUnmapped(info->memory);
	if (info && draw_path(device))
		VkModsMemoryUnmapped(info->memory);
	{
		Profiling::Spike::Scope::Paused driver(spike);
		result = next_UnmapMemory2KHR(device)(device, info);
	}
	// Still mapped, where is not known: nothing reads it, and it is not
	// mapped again here
	if (result != VK_SUCCESS && info && draw_path(device))
		VkModsMemoryMapped(info->memory, 0, VK_WHOLE_SIZE, NULL);
	unlock_memory(lock);
	return result;
}

static void VKAPI_CALL Hooked_vkFreeMemory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *allocator)
{
	Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_MEMORY);
	SRWLOCK *lock = lock_memory(device, memory);

	if (memory && vk_dump_active)
		VkDumpMemoryUnmapped(memory);
	if (memory && draw_path(device))
		VkModsMemoryFreed(memory);
	{
		Profiling::Spike::Scope::Paused driver(spike);
		next_FreeMemory(device)(device, memory, allocator);
	}
	unlock_memory(lock);
}

static VkResult VKAPI_CALL Hooked_vkBeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo *info)
{
	Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);
	VkResult result;

	if (vk_dump_active)
		VkDumpBeginCommands(cmd);
	if (draw_path(cmd))
		VkModsBeginCommands(cmd);
	{
		Profiling::Spike::Scope::Paused driver(spike);
		result = next_BeginCommandBuffer(cmd)(cmd, info);
	}
	if (draw_path(cmd) && result == VK_SUCCESS) {
		VkDHashBegin(cmd);
		VkModsCommandsBegun(cmd);
	}
	return result;
}

static void VKAPI_CALL Hooked_vkCmdExecuteCommands(VkCommandBuffer cmd, uint32_t count, const VkCommandBuffer *cmds)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (draw_path(cmd)) {
			VkDHashExecute(cmd, count, cmds);
			VkModsExecuteCommands(cmd, count, cmds);
		}
	}
	next_CmdExecuteCommands(cmd)(cmd, count, cmds);
}

static VkResult VKAPI_CALL Hooked_vkCreateImage(VkDevice device, const VkImageCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkImage *image)
{
	auto create = next_CreateImage(device);
	VkImageCreateInfo readable;
	VkResult result;
	if (draw_path(device) && G->hunting && !info->flags && !info->pNext && !(info->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
			&& info->samples == VK_SAMPLE_COUNT_1_BIT && info->imageType == VK_IMAGE_TYPE_2D
			&& !(info->usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT)) {
		readable = *info;
		readable.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
		result = create(device, &readable, allocator, image);
		if (result == VK_SUCCESS)
			info = &readable;
		else
			result = create(device, info, allocator, image);
	} else
		result = create(device, info, allocator, image);

	if (result == VK_SUCCESS && image && *image && draw_path(device)) {
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);
		VkDHashImage(device, *image, *info);
		VkModsImageCreated(*image, info);
	}
	return result;
}

static VkResult VKAPI_CALL Hooked_vkCreateImageView(VkDevice device, const VkImageViewCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkImageView *view)
{
	VkResult result = next_CreateImageView(device)(device, info, allocator, view);

	if (result == VK_SUCCESS && view && *view && draw_path(device)) {
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);
		VkModsImageView(*view, info);
	}
	return result;
}

static void VKAPI_CALL Hooked_vkDestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks *allocator)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);

		if (view && draw_path(device)) {
			VkDHashForgetView(view);
			VkModsForgetImageView(view);
		}
	}
	next_DestroyImageView(device)(device, view, allocator);
}

static void VKAPI_CALL Hooked_vkDestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks *allocator)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);

		if (image && draw_path(device)) {
			VkDHashForgetImage(image);
			VkModsForgetImage(image);
		}
	}
	next_DestroyImage(device)(device, image, allocator);
}

static VkResult VKAPI_CALL Hooked_vkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *cmds)
{
	VkResult result = next_AllocateCommandBuffers(device)(device, info, cmds);
	if (draw_path(device) && result == VK_SUCCESS)
		VkDHashAllocated(info->commandPool, info->commandBufferCount, cmds);
	return result;
}

static void VKAPI_CALL Hooked_vkFreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t count, const VkCommandBuffer *cmds)
{
	if (draw_path(device) && count)
		VkDHashFree(pool, count, cmds);
	next_FreeCommandBuffers(device)(device, pool, count, cmds);
}

static VkResult VKAPI_CALL Hooked_vkResetCommandBuffer(VkCommandBuffer cmd, VkCommandBufferResetFlags flags)
{
	VkResult result = next_ResetCommandBuffer(cmd)(cmd, flags);
	if (draw_path(cmd) && result == VK_SUCCESS)
		VkDHashBegin(cmd);
	return result;
}

static VkResult VKAPI_CALL Hooked_vkResetCommandPool(VkDevice device, VkCommandPool pool, VkCommandPoolResetFlags flags)
{
	VkResult result = next_ResetCommandPool(device)(device, pool, flags);
	if (draw_path(device) && result == VK_SUCCESS)
		VkDHashResetPool(pool, false);
	return result;
}

static void VKAPI_CALL Hooked_vkDestroyCommandPool(VkDevice device, VkCommandPool pool, const VkAllocationCallbacks *allocator)
{
	if (draw_path(device))
		VkDHashResetPool(pool, true);
	next_DestroyCommandPool(device)(device, pool, allocator);
}

static void VKAPI_CALL Hooked_vkCmdClearColorImage(VkCommandBuffer cmd, VkImage image, VkImageLayout layout,
	const VkClearColorValue *color, uint32_t count, const VkImageSubresourceRange *ranges)
{
	if (draw_path(cmd) && G->track_texture_subresources)
		for (uint32_t i = 0; i < count; ++i) {
			const auto &range = ranges[i];
			for (uint32_t mip = range.baseMipLevel; mip < 16 && mip - range.baseMipLevel < range.levelCount; ++mip)
				VkDHashChange(cmd, image, mip);
		}
	next_CmdClearColorImage(cmd)(cmd, image, layout, color, count, ranges);
}

static DHashRect transfer_rect(VkOffset3D offset, VkExtent3D extent)
{
	return {uint32_t(offset.x), uint32_t(offset.y), uint32_t(offset.x) + extent.width, uint32_t(offset.y) + extent.height};
}

static DHashRect blit_rect(const VkOffset3D (&offsets)[2])
{
	return {uint32_t((std::min)(offsets[0].x, offsets[1].x)), uint32_t((std::min)(offsets[0].y, offsets[1].y)),
		uint32_t((std::max)(offsets[0].x, offsets[1].x)), uint32_t((std::max)(offsets[0].y, offsets[1].y))};
}

static void VKAPI_CALL Hooked_vkCmdBlitImage(VkCommandBuffer cmd, VkImage src, VkImageLayout src_layout, VkImage dst,
	VkImageLayout dst_layout, uint32_t count, const VkImageBlit *regions, VkFilter filter)
{
	if (draw_path(cmd) && G->track_texture_subresources)
		for (uint32_t i = 0; i < count; ++i)
			VkDHashChange(cmd, dst, regions[i].dstSubresource.mipLevel,
				blit_rect(regions[i].dstOffsets), src, regions[i].srcSubresource.mipLevel);
	next_CmdBlitImage(cmd)(cmd, src, src_layout, dst, dst_layout, count, regions, filter);
}

static void VKAPI_CALL Hooked_vkCmdBlitImage2(VkCommandBuffer cmd, const VkBlitImageInfo2 *info)
{
	if (draw_path(cmd) && G->track_texture_subresources)
		for (uint32_t i = 0; i < info->regionCount; ++i)
			VkDHashChange(cmd, info->dstImage, info->pRegions[i].dstSubresource.mipLevel,
				blit_rect(info->pRegions[i].dstOffsets), info->srcImage, info->pRegions[i].srcSubresource.mipLevel);
	next_CmdBlitImage2(cmd)(cmd, info);
}

static void VKAPI_CALL Hooked_vkCmdResolveImage(VkCommandBuffer cmd, VkImage src, VkImageLayout src_layout, VkImage dst,
	VkImageLayout dst_layout, uint32_t count, const VkImageResolve *regions)
{
	if (draw_path(cmd) && G->track_texture_subresources)
		for (uint32_t i = 0; i < count; ++i)
			VkDHashChange(cmd, dst, regions[i].dstSubresource.mipLevel,
				transfer_rect(regions[i].dstOffset, regions[i].extent));
	next_CmdResolveImage(cmd)(cmd, src, src_layout, dst, dst_layout, count, regions);
}

static void VKAPI_CALL Hooked_vkCmdResolveImage2(VkCommandBuffer cmd, const VkResolveImageInfo2 *info)
{
	if (draw_path(cmd) && G->track_texture_subresources)
		for (uint32_t i = 0; i < info->regionCount; ++i)
			VkDHashChange(cmd, info->dstImage, info->pRegions[i].dstSubresource.mipLevel,
				transfer_rect(info->pRegions[i].dstOffset, info->pRegions[i].extent));
	next_CmdResolveImage2(cmd)(cmd, info);
}

static void dhash_barriers(VkCommandBuffer cmd, const VkDependencyInfo &info)
{
	for (uint32_t i = 0; i < info.imageMemoryBarrierCount; ++i) {
		const auto &b = info.pImageMemoryBarriers[i];
		VkDHashBarrier(cmd, b.image, b.subresourceRange, b.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED && b.oldLayout != b.newLayout);
	}
}

static void VKAPI_CALL Hooked_vkCmdPipelineBarrier(VkCommandBuffer cmd, VkPipelineStageFlags src, VkPipelineStageFlags dst,
	VkDependencyFlags flags, uint32_t n, const VkMemoryBarrier *memory, uint32_t b, const VkBufferMemoryBarrier *buffers,
	uint32_t count, const VkImageMemoryBarrier *images)
{
	if (draw_path(cmd) && G->track_texture_subresources)
		for (uint32_t i = 0; i < count; ++i)
			VkDHashBarrier(cmd, images[i].image, images[i].subresourceRange, images[i].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
	next_CmdPipelineBarrier(cmd)(cmd, src, dst, flags, n, memory, b, buffers, count, images);
}

static void VKAPI_CALL Hooked_vkCmdPipelineBarrier2(VkCommandBuffer cmd, const VkDependencyInfo *info)
{
	if (draw_path(cmd) && G->track_texture_subresources)
		dhash_barriers(cmd, *info);
	next_CmdPipelineBarrier2(cmd)(cmd, info);
}

static void VKAPI_CALL Hooked_vkCmdWaitEvents(VkCommandBuffer cmd, uint32_t events, const VkEvent *list,
	VkPipelineStageFlags src, VkPipelineStageFlags dst, uint32_t n, const VkMemoryBarrier *memory,
	uint32_t b, const VkBufferMemoryBarrier *buffers, uint32_t count, const VkImageMemoryBarrier *images)
{
	if (draw_path(cmd) && G->track_texture_subresources)
		for (uint32_t i = 0; i < count; ++i)
			VkDHashBarrier(cmd, images[i].image, images[i].subresourceRange, images[i].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
	next_CmdWaitEvents(cmd)(cmd, events, list, src, dst, n, memory, b, buffers, count, images);
}

static void VKAPI_CALL Hooked_vkCmdWaitEvents2(VkCommandBuffer cmd, uint32_t count, const VkEvent *events, const VkDependencyInfo *infos)
{
	if (draw_path(cmd) && G->track_texture_subresources)
		for (uint32_t i = 0; i < count; ++i)
			dhash_barriers(cmd, infos[i]);
	next_CmdWaitEvents2(cmd)(cmd, count, events, infos);
}

static void VKAPI_CALL Hooked_vkCmdCopyBufferToImage2(VkCommandBuffer cmd, const VkCopyBufferToImageInfo2 *info)
{
	if (draw_path(cmd) && G->track_texture_subresources)
		for (uint32_t i = 0; i < info->regionCount; ++i)
			VkDHashChange(cmd, info->dstImage, info->pRegions[i].imageSubresource.mipLevel,
				transfer_rect(info->pRegions[i].imageOffset, info->pRegions[i].imageExtent));
	next_CmdCopyBufferToImage2(cmd)(cmd, info);
}

static void VKAPI_CALL Hooked_vkCmdCopyBufferToImage(VkCommandBuffer cmd, VkBuffer src, VkImage dst, VkImageLayout layout,
		uint32_t count, const VkBufferImageCopy *regions)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (draw_path(cmd)) {
			if (G->track_texture_subresources)
				for (uint32_t i = 0; i < count; ++i)
					VkDHashChange(cmd, dst, regions[i].imageSubresource.mipLevel,
						transfer_rect(regions[i].imageOffset, regions[i].imageExtent));
			VkModsCopyBufferToImage(src, dst, count, regions);
		}
	}
	next_CmdCopyBufferToImage(cmd)(cmd, src, dst, layout, count, regions);
}

static void VKAPI_CALL Hooked_vkCmdCopyImage(VkCommandBuffer cmd, VkImage src, VkImageLayout src_layout, VkImage dst,
		VkImageLayout dst_layout, uint32_t count, const VkImageCopy *regions)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (draw_path(cmd)) {
			if (G->track_texture_subresources)
				for (uint32_t i = 0; i < count; ++i)
					VkDHashChange(cmd, dst, regions[i].dstSubresource.mipLevel,
						transfer_rect(regions[i].dstOffset, regions[i].extent), src, regions[i].srcSubresource.mipLevel,
						transfer_rect(regions[i].srcOffset, regions[i].extent));
			VkModsCopyImage(src, dst, count, regions);
		}
	}
	next_CmdCopyImage(cmd)(cmd, src, src_layout, dst, dst_layout, count, regions);
}

static void VKAPI_CALL Hooked_vkCmdCopyImage2(VkCommandBuffer cmd, const VkCopyImageInfo2 *info)
{
	uint32_t i;

	if (draw_path(cmd)) {
		std::vector<VkImageCopy> regions(info->regionCount);

		for (i = 0; i < info->regionCount; i++) {
			const VkImageCopy2 &region = info->pRegions[i];
			regions[i] = { region.srcSubresource, region.srcOffset, region.dstSubresource, region.dstOffset, region.extent };
		}
		if (G->track_texture_subresources)
			for (const auto &region : regions)
				VkDHashChange(cmd, info->dstImage, region.dstSubresource.mipLevel,
					transfer_rect(region.dstOffset, region.extent), info->srcImage, region.srcSubresource.mipLevel,
					transfer_rect(region.srcOffset, region.extent));
		VkModsCopyImage(info->srcImage, info->dstImage, info->regionCount, regions.data());
	}
	next_CmdCopyImage2(cmd)(cmd, info);
}

static void VKAPI_CALL Hooked_vkCmdCopyBuffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst, uint32_t count, const VkBufferCopy *regions)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (vk_dump_active)
			VkDumpCopyBuffer(src, dst, count, regions);
		if (draw_path(cmd))
			VkModsCopyBuffer(cmd, src, dst, count, regions);
	}
	next_CmdCopyBuffer(cmd)(cmd, src, dst, count, regions);
}

static void VKAPI_CALL Hooked_vkCmdCopyBuffer2(VkCommandBuffer cmd, const VkCopyBufferInfo2 *info)
{
	uint32_t i;

	if (vk_dump_active || draw_path(cmd)) {
		std::vector<VkBufferCopy> regions(info->regionCount);

		for (i = 0; i < info->regionCount; i++)
			regions[i] = { info->pRegions[i].srcOffset, info->pRegions[i].dstOffset, info->pRegions[i].size };
		if (vk_dump_active)
			VkDumpCopyBuffer(info->srcBuffer, info->dstBuffer, info->regionCount, regions.data());
		if (draw_path(cmd))
			VkModsCopyBuffer(cmd, info->srcBuffer, info->dstBuffer, info->regionCount, regions.data());
	}
	next_CmdCopyBuffer2(cmd)(cmd, info);
}

static void VKAPI_CALL Hooked_vkCmdUpdateBuffer(VkCommandBuffer cmd, VkBuffer dst, VkDeviceSize offset, VkDeviceSize bytes, const void *data)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (vk_dump_active)
			VkDumpUpdateBuffer(dst, bytes);
		if (draw_path(cmd))
			VkModsUpdateBuffer(cmd, dst, offset, bytes, data);
	}
	next_CmdUpdateBuffer(cmd)(cmd, dst, offset, bytes, data);
}

static void VKAPI_CALL Hooked_vkCmdFillBuffer(VkCommandBuffer cmd, VkBuffer dst, VkDeviceSize offset, VkDeviceSize bytes, uint32_t data)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (draw_path(cmd))
			VkModsFillBuffer(cmd, dst, offset, bytes);
	}
	next_CmdFillBuffer(cmd)(cmd, dst, offset, bytes, data);
}

static VkResult VKAPI_CALL Hooked_vkFlushMappedMemoryRanges(VkDevice device, uint32_t count, const VkMappedMemoryRange *ranges)
{
	if (vk_dump_active)
		VkDumpFlush(count, ranges);
	return next_FlushMappedMemoryRanges(device)(device, count, ranges);
}

static void VKAPI_CALL Hooked_vkCmdBindPipeline(VkCommandBuffer cmd, VkPipelineBindPoint bind_point, VkPipeline pipeline)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (vk_dump_active)
			VkDumpBindPipeline(cmd, bind_point, pipeline);
		if (draw_path(cmd))
			VkModsBindPipeline(cmd, bind_point, pipeline);
	}
	next_CmdBindPipeline(cmd)(cmd, bind_point, pipeline);
}

static void VKAPI_CALL Hooked_vkCmdSetBlendConstants(VkCommandBuffer cmd, const float constants[4])
{
	if (draw_path(cmd))
		VkModsSetBlendConstants(cmd, constants);
	next_CmdSetBlendConstants(cmd)(cmd, constants);
}

static void VKAPI_CALL Hooked_vkCmdBindVertexBuffers(VkCommandBuffer cmd, uint32_t first, uint32_t count,
		const VkBuffer *buffers, const VkDeviceSize *offsets)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (vk_dump_active)
			VkDumpBindVertexBuffers(cmd, first, count, buffers, offsets);
		if (draw_path(cmd))
			VkModsBindVertexBuffers(cmd, first, count, buffers, offsets);
	}
	next_CmdBindVertexBuffers(cmd)(cmd, first, count, buffers, offsets);
}

static void VKAPI_CALL Hooked_vkCmdBindIndexBuffer(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset, VkIndexType type)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (vk_dump_active)
			VkDumpBindIndexBuffer(cmd, buffer, offset, type);
		if (draw_path(cmd))
			VkModsBindIndexBuffer(cmd, buffer, offset, type);
	}
	next_CmdBindIndexBuffer(cmd)(cmd, buffer, offset, type);
}

static void VKAPI_CALL Hooked_vkCmdBindVertexBuffers2(VkCommandBuffer cmd, uint32_t first, uint32_t count,
		const VkBuffer *buffers, const VkDeviceSize *offsets, const VkDeviceSize *sizes, const VkDeviceSize *strides)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (vk_dump_active)
			VkDumpBindVertexBuffers(cmd, first, count, buffers, offsets);
		// Bound again with vkCmdBindVertexBuffers after the draws of mods,
		// which leaves the strides as they are and binds the rest of each
		// buffer from the offset on
		if (draw_path(cmd))
			VkModsBindVertexBuffers(cmd, first, count, buffers, offsets);
	}
	next_CmdBindVertexBuffers2(cmd)(cmd, first, count, buffers, offsets, sizes, strides);
}

static void VKAPI_CALL Hooked_vkCmdBindIndexBuffer2KHR(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size,
		VkIndexType type)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (vk_dump_active)
			VkDumpBindIndexBuffer(cmd, buffer, offset, type);
		if (draw_path(cmd))
			VkModsBindIndexBuffer(cmd, buffer, offset, type);
	}
	next_CmdBindIndexBuffer2KHR(cmd)(cmd, buffer, offset, size, type);
}

static VkResult VKAPI_CALL Hooked_vkCreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkDescriptorSetLayout *layout)
{
	VkResult result = next_CreateDescriptorSetLayout(device)(device, info, allocator, layout);

	if (result == VK_SUCCESS && layout && *layout && draw_path(device)) {
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);
		VkModsSetLayout(*layout, info);
	}
	return result;
}

// Kept while mods draw: a set the game still draws with may have been made of
// it, and a set of ours like it is then written, which Vulkan only allows
// while the layout lives. Its handle is not given out again either.
static void VKAPI_CALL Hooked_vkDestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout layout, const VkAllocationCallbacks *allocator)
{
	if (!retain_object(&RetainedObjects::set_layouts, device, layout, allocator, next_DestroyDescriptorSetLayout(device))) {
		VkModsForgetSetLayout(layout);
		next_DestroyDescriptorSetLayout(device)(device, layout, allocator);
		return;
	}
	if (layout)
		VkModsSetLayoutKept();
}

static VkResult VKAPI_CALL Hooked_vkAllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo *info, VkDescriptorSet *sets)
{
	VkResult result = next_AllocateDescriptorSets(device)(device, info, sets);

	if (result == VK_SUCCESS && draw_path(device)) {
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);
		VkModsSetsAllocated(device, info, sets);
	}
	return result;
}

static VkResult VKAPI_CALL Hooked_vkFreeDescriptorSets(VkDevice device, VkDescriptorPool pool,
		uint32_t count, const VkDescriptorSet *sets)
{
	VkResult result = next_FreeDescriptorSets(device)(device, pool, count, sets);
	if (result == VK_SUCCESS)
		VkModsFreeDescriptorSets(device, pool, count, sets);
	return result;
}

static VkResult VKAPI_CALL Hooked_vkResetDescriptorPool(VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags)
{
	VkResult result = next_ResetDescriptorPool(device)(device, pool, flags);
	if (result == VK_SUCCESS)
		VkModsDescriptorPoolReset(device, pool);
	return result;
}

static void VKAPI_CALL Hooked_vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool pool, const VkAllocationCallbacks *allocator)
{
	VkModsForgetDescriptorPool(device, pool);
	next_DestroyDescriptorPool(device)(device, pool, allocator);
}

static void VKAPI_CALL Hooked_vkUpdateDescriptorSets(VkDevice device, uint32_t write_count, const VkWriteDescriptorSet *writes,
		uint32_t copy_count, const VkCopyDescriptorSet *copies)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);

		if (draw_path(device))
			VkModsSetsUpdated(write_count, writes, copy_count, copies);
	}
	next_UpdateDescriptorSets(device)(device, write_count, writes, copy_count, copies);
}

static VkResult VKAPI_CALL Hooked_vkCreateDescriptorUpdateTemplate(VkDevice device, const VkDescriptorUpdateTemplateCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkDescriptorUpdateTemplate *update_template)
{
	VkResult result = next_CreateDescriptorUpdateTemplate(device)(device, info, allocator, update_template);

	if (result == VK_SUCCESS && update_template && *update_template && draw_path(device)) {
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);
		VkModsUpdateTemplate(device, *update_template, info);
	}
	return result;
}

static void VKAPI_CALL Hooked_vkDestroyDescriptorUpdateTemplate(VkDevice device,
		VkDescriptorUpdateTemplate update_template, const VkAllocationCallbacks *allocator)
{
	VkModsForgetDescriptorTemplate(device, update_template);
	next_DestroyDescriptorUpdateTemplate(device)(device, update_template, allocator);
}

static void VKAPI_CALL Hooked_vkUpdateDescriptorSetWithTemplate(VkDevice device, VkDescriptorSet set,
		VkDescriptorUpdateTemplate update_template, const void *data)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_OBJECT);

		if (draw_path(device))
			VkModsSetUpdatedWithTemplate(set, update_template, data);
	}
	next_UpdateDescriptorSetWithTemplate(device)(device, set, update_template, data);
}

static void VKAPI_CALL Hooked_vkCmdBindDescriptorSets(VkCommandBuffer cmd, VkPipelineBindPoint bind_point, VkPipelineLayout layout,
		uint32_t first, uint32_t count, const VkDescriptorSet *sets, uint32_t dynamic_count, const uint32_t *dynamic_offsets)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (draw_path(cmd))
			VkModsBindDescriptorSets(cmd, bind_point, layout, first, count, sets, dynamic_count, dynamic_offsets);
	}
	next_CmdBindDescriptorSets(cmd)(cmd, bind_point, layout, first, count, sets, dynamic_count, dynamic_offsets);
}

static void VKAPI_CALL Hooked_vkCmdBindDescriptorSets2KHR(VkCommandBuffer cmd, const VkBindDescriptorSetsInfoKHR *info)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (draw_path(cmd) && info && (info->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT))
			VkModsBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, info->layout, info->firstSet,
				info->descriptorSetCount, info->pDescriptorSets, info->dynamicOffsetCount, info->pDynamicOffsets);
		if (draw_path(cmd) && info && (info->stageFlags & VK_MODS_GRAPHICS_STAGES)) {
			VkModsBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, info->layout, info->firstSet,
				info->descriptorSetCount, info->pDescriptorSets, info->dynamicOffsetCount, info->pDynamicOffsets);
		}
	}
	next_CmdBindDescriptorSets2KHR(cmd)(cmd, info);
}

static void VKAPI_CALL Hooked_vkCmdPushDescriptorSetKHR(VkCommandBuffer cmd, VkPipelineBindPoint bind_point, VkPipelineLayout layout,
		uint32_t set, uint32_t write_count, const VkWriteDescriptorSet *writes)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (draw_path(cmd) && bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS)
			VkModsPushDescriptors(cmd, layout, set);
	}
	next_CmdPushDescriptorSetKHR(cmd)(cmd, bind_point, layout, set, write_count, writes);
}

static void VKAPI_CALL Hooked_vkCmdPushDescriptorSetWithTemplateKHR(VkCommandBuffer cmd, VkDescriptorUpdateTemplate update_template,
		VkPipelineLayout layout, uint32_t set, const void *data)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (draw_path(cmd))
			VkModsPushDescriptorsWithTemplate(cmd, update_template, layout, set);
	}
	next_CmdPushDescriptorSetWithTemplateKHR(cmd)(cmd, update_template, layout, set, data);
}

static void VKAPI_CALL Hooked_vkCmdPushDescriptorSet2KHR(VkCommandBuffer cmd, const VkPushDescriptorSetInfoKHR *info)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (draw_path(cmd) && info && (info->stageFlags & VK_MODS_GRAPHICS_STAGES))
			VkModsPushDescriptors(cmd, info->layout, info->set);
	}
	next_CmdPushDescriptorSet2KHR(cmd)(cmd, info);
}

static void VKAPI_CALL Hooked_vkCmdPushDescriptorSetWithTemplate2KHR(VkCommandBuffer cmd,
		const VkPushDescriptorSetWithTemplateInfoKHR *info)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (draw_path(cmd) && info)
			VkModsPushDescriptorsWithTemplate(cmd, info->descriptorUpdateTemplate, info->layout, info->set);
	}
	next_CmdPushDescriptorSetWithTemplate2KHR(cmd)(cmd, info);
}

static void VKAPI_CALL Hooked_vkCmdBindShadersEXT(VkCommandBuffer cmd, uint32_t count, const VkShaderStageFlagBits *stages,
		const VkShaderEXT *shaders)
{
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_RECORD);

		if (draw_path(cmd))
			VkModsBindShaders(cmd, count, stages);
	}
	next_CmdBindShadersEXT(cmd)(cmd, count, stages, shaders);
}

static void VKAPI_CALL Hooked_vkCmdDraw(VkCommandBuffer cmd, uint32_t vertices, uint32_t instances, uint32_t first_vertex, uint32_t first_instance)
{
	PFN_vkCmdDraw next = next_CmdDraw(cmd);

	if (vk_dump_active)
		VkDumpDraw(cmd, "draw", vertices, instances, first_vertex, 0);
	if (draw_path(cmd) && VkModsDraw(cmd, false, vertices, instances, first_vertex, 0, first_instance, next, NULL))
		return;
	next(cmd, vertices, instances, first_vertex, first_instance);
}

static void VKAPI_CALL Hooked_vkCmdDrawIndexed(VkCommandBuffer cmd, uint32_t indices, uint32_t instances, uint32_t first_index,
		int32_t vertex_offset, uint32_t first_instance)
{
	PFN_vkCmdDrawIndexed next = next_CmdDrawIndexed(cmd);

	if (vk_dump_active)
		VkDumpDraw(cmd, "indexed", indices, instances, first_index, vertex_offset);
	if (draw_path(cmd) && VkModsDraw(cmd, true, indices, instances, first_index, vertex_offset, first_instance, NULL, next))
		return;
	next(cmd, indices, instances, first_index, vertex_offset, first_instance);
}

static void VKAPI_CALL Hooked_vkCmdDrawIndirect(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride)
{
	if (draw_path(cmd) && draws)
		VkModsRecordDraws(cmd, draws, false);
	if (vk_dump_active)
		VkDumpDraw(cmd, "indirect", 0, draws, 0, 0);
	next_CmdDrawIndirect(cmd)(cmd, buffer, offset, draws, stride);
}

static void VKAPI_CALL Hooked_vkCmdDrawIndexedIndirect(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset, uint32_t draws, uint32_t stride)
{
	if (draw_path(cmd) && draws)
		VkModsRecordDraws(cmd, draws, true);
	if (vk_dump_active)
		VkDumpDraw(cmd, "indexed_indirect", 0, draws, 0, 0);
	next_CmdDrawIndexedIndirect(cmd)(cmd, buffer, offset, draws, stride);
}

// The GPU decides how many of max_draws are drawn
static void VKAPI_CALL Hooked_vkCmdDrawIndirectCount(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset,
		VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride)
{
	if (draw_path(cmd) && max_draws)
		VkModsRecordDraws(cmd, max_draws, false);
	next_CmdDrawIndirectCount(cmd)(cmd, buffer, offset, count_buffer, count_offset, max_draws, stride);
}

static void VKAPI_CALL Hooked_vkCmdDrawIndexedIndirectCount(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset,
		VkBuffer count_buffer, VkDeviceSize count_offset, uint32_t max_draws, uint32_t stride)
{
	if (draw_path(cmd) && max_draws)
		VkModsRecordDraws(cmd, max_draws, true);
	next_CmdDrawIndexedIndirectCount(cmd)(cmd, buffer, offset, count_buffer, count_offset, max_draws, stride);
}

static void VKAPI_CALL Hooked_vkCmdDispatch(VkCommandBuffer cmd, uint32_t x, uint32_t y, uint32_t z)
{
	if (vk_dump_active)
		VkDumpDraw(cmd, "dispatch", x, y, z, 0);
	bool active = draw_path(cmd);
	auto issue = [&] { next_CmdDispatch(cmd)(cmd, x, y, z); };
	if (active && VkDispatchWanted() && VkModsDispatch(cmd, x, y, z, false, std::ref(issue)))
		return;
	issue();
	if (active && G->analyse_frame)
		VkCaptureDispatch(cmd, x, y, z, false);
}

static void VKAPI_CALL Hooked_vkCmdDispatchBase(VkCommandBuffer cmd, uint32_t bx, uint32_t by, uint32_t bz,
		uint32_t x, uint32_t y, uint32_t z)
{
	bool active = draw_path(cmd);
	auto issue = [&] { next_CmdDispatchBase(cmd)(cmd, bx, by, bz, x, y, z); };
	if (active && VkDispatchWanted() && VkModsDispatch(cmd, x, y, z, false, std::ref(issue)))
		return;
	issue();
	if (active && G->analyse_frame)
		VkCaptureDispatch(cmd, x, y, z, false);
}

static void VKAPI_CALL Hooked_vkCmdDispatchIndirect(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset)
{
	bool active = draw_path(cmd);
	auto issue = [&] { next_CmdDispatchIndirect(cmd)(cmd, buffer, offset); };
	if (active && VkDispatchWanted() && VkModsDispatch(cmd, 0, 0, 0, true, std::ref(issue)))
		return;
	issue();
	if (active && G->analyse_frame)
		VkCaptureDispatch(cmd, 0, 0, 0, true);
}

// Whether a submission can be given a fence of the D3D12 device to wait for:
// one batch, the command buffers of which are then all that waits, and no
// values for its semaphores yet, which would have to be put together with ours
static bool can_wait_for_fence(uint32_t count, const VkSubmitInfo *submits)
{
	const VkBaseInStructure *next;

	if (count != 1)
		return false;
	for (next = (const VkBaseInStructure*)submits->pNext; next; next = next->pNext) {
		if (next->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO
		    || next->sType == VK_STRUCTURE_TYPE_D3D12_FENCE_SUBMIT_INFO_KHR)
			return false;
	}
	return true;
}

static void dump_submit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence, unsigned shown, bool counted)
{
	VkFrameEvent event = { "submit", queue, shown, fence != VK_NULL_HANDLE, false, counted, count };
	const VkBaseInStructure *next;
	uint32_t i;

	for (i = 0; i < count; i++) {
		if (submits[i].waitSemaphoreCount && !event.first_wait)
			event.first_wait = submits[i].pWaitSemaphores[0];
		if (submits[i].signalSemaphoreCount && !event.first_signal)
			event.first_signal = submits[i].pSignalSemaphores[0];
		event.cbs += submits[i].commandBufferCount;
		event.waits += submits[i].waitSemaphoreCount;
		event.signals += submits[i].signalSemaphoreCount;
		for (next = (const VkBaseInStructure*)submits[i].pNext; next; next = next->pNext)
			event.timeline |= next->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
	}
	event.frame_no = G->frame_no;
	VkDumpFrameEvent(&event);
}

static inline VkResult check_lost(VkQueue queue, VkResult result)
{
	if (result == VK_ERROR_DEVICE_LOST && draw_path(queue))
		VkModsDeviceLost(queue);
	return result;
}

static thread_local VkQueue overlay_queue;
static thread_local VkFramebuffer overlay_framebuffer;

// What the submission had of draws the engine was shown, once the queue took it
static VkResult submitted(VkQueue queue, VkResult result, const std::vector<VkCommandBuffer> &shown_cmds, VkCommandBuffer overlay)
{
	overlay_queue = queue;
	overlay_framebuffer = result == VK_SUCCESS && overlay ? VkModsLastFramebuffer(overlay) : VK_NULL_HANDLE;
	if (draw_path(queue)) {
		VkDHashSubmitted(queue, result);
		VkModsIndexWritesSubmitted(result == VK_SUCCESS);
	}
	if (result == VK_SUCCESS && !shown_cmds.empty())
		VkModsSubmitted(queue, shown_cmds.data(), shown_cmds.size());
	return check_lost(queue, result);
}

static VkResult VKAPI_CALL Hooked_vkQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits, VkFence fence)
{
	static thread_local std::vector<VkSemaphore> semaphores;
	static thread_local std::vector<VkPipelineStageFlags> stages;
	static thread_local std::vector<uint64_t> values, signals;
	static thread_local std::vector<VkCommandBuffer> shown_cmds;
	VkD3D12FenceSubmitInfoKHR fences = { VK_STRUCTURE_TYPE_D3D12_FENCE_SUBMIT_INFO_KHR };
	VkSemaphore semaphore = VK_NULL_HANDLE;
	VkSubmitInfo waiting;
	UINT64 value = 0, needed = 0;
	unsigned shown = 0, render_draws = 0, draws;
	bool signals_present = false;
	uint32_t i, j;
	VkResult result;
	Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_SUBMIT);

	shown_cmds.clear();
	if (draw_path(queue)) {
		for (i = 0; i < count; i++) {
			signals_present |= submits[i].signalSemaphoreCount != 0;
			for (j = 0; j < submits[i].commandBufferCount; j++) {
				VkModsIndexWritesSubmitting(submits[i].pCommandBuffers[j]);
				draws = VkModsCommandsShown(submits[i].pCommandBuffers[j], render_draws, needed);
				if (draws)
					shown_cmds.push_back(submits[i].pCommandBuffers[j]);
				shown += draws;
			}
		}
	}
	if (draw_path(queue))
		semaphore = VkModsBeforeSubmit(queue, can_wait_for_fence(count, submits) ? &value : NULL, !!shown, needed);
	const VkSubmitInfo *driver_submits = submits;
	if (semaphore) {
		waiting = *submits;
		semaphores.assign(submits->pWaitSemaphores, submits->pWaitSemaphores + submits->waitSemaphoreCount);
		stages.assign(submits->pWaitDstStageMask, submits->pWaitDstStageMask + submits->waitSemaphoreCount);
		values.assign(submits->waitSemaphoreCount, 0);
		signals.assign(submits->signalSemaphoreCount, 0);
		semaphores.push_back(semaphore);
		stages.push_back(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
		values.push_back(value);

		fences.pNext = submits->pNext;
		fences.waitSemaphoreValuesCount = (uint32_t)values.size();
		fences.pWaitSemaphoreValues = values.data();
		fences.signalSemaphoreValuesCount = (uint32_t)signals.size();
		fences.pSignalSemaphoreValues = signals.data();
		waiting.pNext = &fences;
		waiting.waitSemaphoreCount = (uint32_t)semaphores.size();
		waiting.pWaitSemaphores = semaphores.data();
		waiting.pWaitDstStageMask = stages.data();
		driver_submits = &waiting;
	}
	if (draw_path(queue) && G->track_texture_subresources)
		driver_submits = VkDHashSubmit(queue, count, driver_submits);
	driver_submits = VkGpuTimingSubmit(queue, count, driver_submits, semaphore != VK_NULL_HANDLE,
		semaphore && !Dx12ShimFenceReached(value), false);
	{
		Profiling::Spike::Scope::Paused driver(spike);
		RenderTrace::Span submit("Vulkan.Submit", UINT64(queue), count);
		result = next_QueueSubmit(queue)(queue, count, driver_submits, fence);
	}
	bool counted = false;
	if (result == VK_SUCCESS && native_dispatch(queue)) {
		if (signals_present)
			VkShimTrackSignals(queue, count, submits);
		VkShimSubmitDraws(render_draws, signals_present || shown != 0);
	} else {
		counted = result == VK_SUCCESS && render_draws && VkModsFrameSubmitted(queue, render_draws, signals_present, shown != 0);
	}
	if (vk_dump_active)
		dump_submit(queue, count, submits, fence, shown, counted);
	auto overlay = render_draws && !signals_present && count == 1 &&
		!submits->waitSemaphoreCount && submits->commandBufferCount == 1 ?
		*submits->pCommandBuffers : VK_NULL_HANDLE;
	return submitted(queue, result, shown_cmds, overlay);
}

static VkResult VKAPI_CALL Hooked_vkQueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *submits, VkFence fence)
{
	static thread_local std::vector<VkCommandBuffer> shown_cmds;
	VkFrameEvent event = { "submit2", queue, 0, fence != VK_NULL_HANDLE, true, false, count };
	unsigned draws, render_draws = 0;
	UINT64 needed = 0;
	bool signals_present = false;
	uint32_t i, j;
	VkResult result;
	Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_SUBMIT);

	shown_cmds.clear();
	if (draw_path(queue)) {
		for (i = 0; i < count; i++) {
			signals_present |= submits[i].signalSemaphoreInfoCount != 0;
			for (j = 0; j < submits[i].commandBufferInfoCount; j++) {
				VkModsIndexWritesSubmitting(submits[i].pCommandBufferInfos[j].commandBuffer);
				draws = VkModsCommandsShown(submits[i].pCommandBufferInfos[j].commandBuffer, render_draws, needed);
				if (draws)
					shown_cmds.push_back(submits[i].pCommandBufferInfos[j].commandBuffer);
				event.shown += draws;
			}
		}
	}
	if (vk_dump_active) {
		for (i = 0; i < count; i++) {
			if (submits[i].waitSemaphoreInfoCount && !event.first_wait)
				event.first_wait = submits[i].pWaitSemaphoreInfos[0].semaphore;
			if (submits[i].signalSemaphoreInfoCount && !event.first_signal)
				event.first_signal = submits[i].pSignalSemaphoreInfos[0].semaphore;
			event.cbs += submits[i].commandBufferInfoCount;
			event.waits += submits[i].waitSemaphoreInfoCount;
			event.signals += submits[i].signalSemaphoreInfoCount;
		}
	}
	if (draw_path(queue))
		VkModsBeforeSubmit(queue, NULL, !!event.shown, needed);
	if (draw_path(queue) && G->track_texture_subresources)
		submits = VkDHashSubmit2(queue, count, submits);
	submits = VkGpuTimingSubmit2(queue, count, submits);
	{
		Profiling::Spike::Scope::Paused driver(spike);
		RenderTrace::Span submit("Vulkan.Submit2", UINT64(queue), count);
		result = next_QueueSubmit2(queue)(queue, count, submits, fence);
	}
	if (result == VK_SUCCESS && native_dispatch(queue)) {
		if (signals_present)
			VkShimTrackSignals(queue, count, submits);
		VkShimSubmitDraws(render_draws, signals_present || event.shown != 0);
	} else {
		event.counted = result == VK_SUCCESS && render_draws && VkModsFrameSubmitted(queue, render_draws, signals_present, event.shown != 0);
	}
	if (vk_dump_active) {
		event.frame_no = G->frame_no;
		VkDumpFrameEvent(&event);
	}
	auto overlay = render_draws && !signals_present && count == 1 &&
		!submits->waitSemaphoreInfoCount && submits->commandBufferInfoCount == 1 ?
		submits->pCommandBufferInfos->commandBuffer : VK_NULL_HANDLE;
	return submitted(queue, result, shown_cmds, overlay);
}

static VkResult VKAPI_CALL Hooked_vkCreateWin32SurfaceKHR(VkInstance instance, const VkWin32SurfaceCreateInfoKHR *info,
		const VkAllocationCallbacks *allocator, VkSurfaceKHR *out)
{
	VkResult result = fnOrigCreateWin32SurfaceKHR(instance, info, allocator, out);
	if (result == VK_SUCCESS && mods_enabled() && G->vk_native_backend)
		VkShimSurfaceWindow(*out, info->hwnd);
	return result;
}

static void VKAPI_CALL Hooked_vkDestroySurfaceKHR(VkInstance instance, VkSurfaceKHR surface, const VkAllocationCallbacks *allocator)
{
	VkShimSurfaceWindow(surface, nullptr);
	fnOrigDestroySurfaceKHR(instance, surface, allocator);
}

static VkResult VKAPI_CALL Hooked_vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *info,
		const VkAllocationCallbacks *allocator, VkSwapchainKHR *out)
{
	auto next = next_CreateSwapchainKHR(device);
	if (draw_path(device))
		return VkShimCreateSwapchain(device, info, allocator, out, next);
	return next(device, info, allocator, out);
}

static VkResult VKAPI_CALL Hooked_vkGetSwapchainImagesKHR(VkDevice device, VkSwapchainKHR chain, uint32_t *count, VkImage *images)
{
	VkResult result = next_GetSwapchainImagesKHR(device)(device, chain, count, images);
	if (draw_path(device) && images && (result == VK_SUCCESS || result == VK_INCOMPLETE))
		VkShimSwapchainImages(device, chain, *count, images);
	return result;
}

static void VKAPI_CALL Hooked_vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR chain, const VkAllocationCallbacks *allocator)
{
	VkShimDestroySwapchain(device, chain);
	next_DestroySwapchainKHR(device)(device, chain, allocator);
}

static VkResult VKAPI_CALL Hooked_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *info)
{
	InterlockedIncrement((volatile LONG*)&vk_frame);
	// The native backend leaves the driver's D3D12 device for presenting
	// through DXGI unwrapped, so its swap chain does not end the spike log's frames
	const bool native = native_dispatch(queue);
	if (native)
		Profiling::Spike::frame(dx12_mods_disabled);
	if (vk_dump_active) {
		VkFrameEvent event = { "present", queue, 0, false, false, false, info->swapchainCount, 0, info->waitSemaphoreCount };
		const VkBaseInStructure *next;

		if (info->waitSemaphoreCount)
			event.first_wait = info->pWaitSemaphores[0];
		for (next = (const VkBaseInStructure*)info->pNext; next; next = next->pNext) {
			if (next->sType == VK_STRUCTURE_TYPE_PRESENT_ID_KHR && ((const VkPresentIdKHR*)next)->pPresentIds)
				event.present_id = ((const VkPresentIdKHR*)next)->pPresentIds[0];
		}
		event.frame_no = G->frame_no;
		VkDumpFrameEvent(&event);
		VkDumpPresent();
	}
	if (draw_path(queue)) {
		Profiling::Spike::Scope spike(Profiling::Spike::VK_GAME_PRESENT);
		VkModsPresent(queue);
		VkGpuTimingPresent(queue, G->frame_no);
	}
	auto next = next_QueuePresentKHR(queue);
	VkPresentInfoKHR present;
	auto framebuffer = std::exchange(overlay_framebuffer, VK_NULL_HANDLE);
	if (framebuffer && overlay_queue == queue && info->swapchainCount == 1 && info->waitSemaphoreCount && draw_path(queue)) {
		VkSemaphore signal{};
		auto result = VkModsSignalOverlay(queue, framebuffer, *info, &signal);
		if (result != VK_SUCCESS)
			return check_lost(queue, result);
		if (signal) {
			static thread_local std::vector<VkSemaphore> waits;
			waits.resize(info->waitSemaphoreCount + 1);
			std::copy_n(info->pWaitSemaphores, info->waitSemaphoreCount, waits.begin());
			waits.back() = signal;
			present = *info;
			present.waitSemaphoreCount = (uint32_t)waits.size();
			present.pWaitSemaphores = waits.data();
			info = &present;
		}
	}
	return check_lost(queue, native ? VkShimPresent(queue, info, next) : next(queue, info));
}

// -----------------------------------------------------------------------------

// A hook on an export of vulkan-1.dll. The loader is pinned once hooked, so
// the exports stay where they are, but whatever restores code that was
// changed can undo the hooks.
struct ExportHook {
	FunctionHook function;
	// An export whose hook could not be installed is left alone.
	bool refused;
};

static ExportHook device_export_hooks[] = {
#define X(name) { { "vk" #name, (void**)&exports.name, (void*)Hooked_vk##name } },
	VK_DEVICE_FUNCS(X)
#undef X
	// The Vulkan 1.4 names, which a loader that new exports
	{ { "vkMapMemory2", (void**)&exports.MapMemory2KHR, (void*)Hooked_vkMapMemory2KHR } },
	{ { "vkUnmapMemory2", (void**)&exports.UnmapMemory2KHR, (void*)Hooked_vkUnmapMemory2KHR } },
	{ { "vkCmdBindIndexBuffer2", (void**)&exports.CmdBindIndexBuffer2KHR, (void*)Hooked_vkCmdBindIndexBuffer2KHR } },
	{ { "vkCmdBindDescriptorSets2", (void**)&exports.CmdBindDescriptorSets2KHR, (void*)Hooked_vkCmdBindDescriptorSets2KHR } },
	{ { "vkCmdPushDescriptorSet", (void**)&exports.CmdPushDescriptorSetKHR, (void*)Hooked_vkCmdPushDescriptorSetKHR } },
	{ { "vkCmdPushDescriptorSetWithTemplate", (void**)&exports.CmdPushDescriptorSetWithTemplateKHR,
		(void*)Hooked_vkCmdPushDescriptorSetWithTemplateKHR } },
	{ { "vkCmdPushDescriptorSet2", (void**)&exports.CmdPushDescriptorSet2KHR, (void*)Hooked_vkCmdPushDescriptorSet2KHR } },
	{ { "vkCmdPushDescriptorSetWithTemplate2", (void**)&exports.CmdPushDescriptorSetWithTemplate2KHR,
		(void*)Hooked_vkCmdPushDescriptorSetWithTemplate2KHR } },
};
static bool device_exports_wanted;

const int MAX_JUMPS = 8;

// The places a call to an export goes through: the export, and where the
// jumps it starts with lead within the module. Every export of the loader is
// a jump to its code. The hook goes at the last of these, the code itself, so
// it also sees calls that reach the code without the export.
static int jump_chain(HINSTANCE module, BYTE *at, BYTE **chain)
{
	IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER*)module;
	IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS*)((BYTE*)module + dos->e_lfanew);
	BYTE *start = (BYTE*)module, *end = start + nt->OptionalHeader.SizeOfImage;
	BYTE *next;
	int count = 0;

	chain[count++] = at;
	while (count < MAX_JUMPS) {
		if (at[0] == 0xE9)
			next = at + 5 + *(INT32*)(at + 1);
		else if (at[0] == 0xEB)
			next = at + 2 + *(INT8*)(at + 1);
		else
			break;
		if (next < start || next > end - (1 + sizeof(INT32)))
			break;
		chain[count++] = at = next;
	}
	return count;
}

// With the hook lock held. The exports not hooked yet,
// or no longer, are hooked.
static void refresh_export_hooks(HINSTANCE vulkan, ExportHook *hooks, size_t count, const char *what)
{
	unsigned hooked = 0, restored = 0, failed = 0;
	BYTE *chain[MAX_JUMPS];
	size_t i;
	int jumps;

	for (i = 0; i < count; i++) {
		ExportHook *hook = &hooks[i];
		FunctionHook *function = &hook->function;

		if (function->enabled) {
			auto refresh = ReenableFunctionHook(function);
			restored += refresh == HookRefresh::Restored;
			failed += refresh == HookRefresh::Failed;
			continue;
		}
		if (hook->refused)
			continue;

		auto entry = ResolvePinnedExport(vulkan, function->name);
		if (!entry.address)
			continue;
		jumps = jump_chain(entry.owner, static_cast<BYTE*>(entry.address), chain);
		if (!CreateFunctionHook(function, chain[jumps - 1])) {
			hook->refused = true;
			failed++;
			VkDumpNote("*** Failed to hook the export %s\n", function->name);
		}
	}

	for (i = 0; i < count; i++) {
		ExportHook *hook = &hooks[i];
		FunctionHook *function = &hook->function;
		if (!function->target || function->enabled || hook->refused)
			continue;
		if (EnableFunctionHook(function)) {
			hooked++;
		} else {
			hook->refused = true;
			failed++;
			VkDumpNote("*** Failed to enable the hook of %s\n", function->name);
		}
	}

	if (hooked || failed || restored)
		VkLogInfo("Hooked %u exports of vulkan-1.dll at %p for %s, %u failed, %u restored\n",
			hooked, vulkan, what, failed, restored);
}

static void hook_exports(HMODULE vulkan);
static std::atomic<HMODULE> pinned_vulkan;

static void hook_device_exports()
{
	HookLockGuard lock;
	device_exports_wanted = true;
	hook_exports(pinned_vulkan);
}

static void *vulkan_export(HMODULE module, const char *name)
{
	return ResolvePinnedExport(module, name).address;
}

// What the device has by the name, or the hooked export where that is what
// it answers with, as calling that would lead back to the hook
static PFN_vkVoidFunction by_core_name(PFN_vkGetDeviceProcAddr get, VkDevice device, HINSTANCE vulkan, const char *name, void *exported)
{
	PFN_vkVoidFunction found = get(device, name);

	if (exported && (void*)found == vulkan_export(vulkan, name))
		return (PFN_vkVoidFunction)exported;
	return found;
}

static void register_device(VkDevice device, VkPhysicalDevice physical_device, bool external_memory, bool external_semaphore,
		const char *calibrated, bool native, const VkShimFeatures &features)
{
	HINSTANCE vulkan = GetModuleHandleW(L"vulkan-1.dll");
	PFN_vkGetDeviceProcAddr get = fnOrigGetDeviceProcAddr;
	VkDispatch *slot = NULL;
	VkFuncs next;
	unsigned i;

	if (!get)
		get = (PFN_vkGetDeviceProcAddr)vulkan_export(vulkan, "vkGetDeviceProcAddr");
	if (!get)
		return;

	// For a few functions the loader has work of its own to do and answers
	// with its export, which is hooked: going there would lead back here.
#define X(name) \
	next.name = (PFN_vk##name)get(device, "vk" #name); \
	if (exports.name && (void*)next.name == vulkan_export(vulkan, "vk" #name)) \
		next.name = exports.name;
	VK_DEVICE_FUNCS(X)
#undef X
	// A Vulkan 1.4 device may have them by these names only
	if (!next.MapMemory2KHR) {
		next.MapMemory2KHR = (PFN_vkMapMemory2KHR)get(device, "vkMapMemory2");
		if (exports.MapMemory2KHR && (void*)next.MapMemory2KHR == vulkan_export(vulkan, "vkMapMemory2"))
			next.MapMemory2KHR = exports.MapMemory2KHR;
	}
	if (!next.UnmapMemory2KHR) {
		next.UnmapMemory2KHR = (PFN_vkUnmapMemory2KHR)get(device, "vkUnmapMemory2");
		if (exports.UnmapMemory2KHR && (void*)next.UnmapMemory2KHR == vulkan_export(vulkan, "vkUnmapMemory2"))
			next.UnmapMemory2KHR = exports.UnmapMemory2KHR;
	}
	// And a device from before Vulkan 1.3 by the name of their extension only
	if (!next.QueueSubmit2)
		next.QueueSubmit2 = (PFN_vkQueueSubmit2)get(device, "vkQueueSubmit2KHR");
	if (!next.CmdCopyBuffer2)
		next.CmdCopyBuffer2 = (PFN_vkCmdCopyBuffer2)get(device, "vkCmdCopyBuffer2KHR");
	if (!next.CmdPipelineBarrier2)
		next.CmdPipelineBarrier2 = (PFN_vkCmdPipelineBarrier2)get(device, "vkCmdPipelineBarrier2KHR");
	if (!next.CmdEndRenderPass2)
		next.CmdEndRenderPass2 = (PFN_vkCmdEndRenderPass2)get(device, "vkCmdEndRenderPass2KHR");
	if (!next.CmdWaitEvents2)
		next.CmdWaitEvents2 = (PFN_vkCmdWaitEvents2)get(device, "vkCmdWaitEvents2KHR");
	if (!next.CmdCopyBufferToImage2)
		next.CmdCopyBufferToImage2 = (PFN_vkCmdCopyBufferToImage2)get(device, "vkCmdCopyBufferToImage2KHR");
	if (!next.CmdBlitImage2)
		next.CmdBlitImage2 = (PFN_vkCmdBlitImage2)get(device, "vkCmdBlitImage2KHR");
	if (!next.CmdResolveImage2)
		next.CmdResolveImage2 = (PFN_vkCmdResolveImage2)get(device, "vkCmdResolveImage2KHR");
	if (!next.CmdCopyImage2)
		next.CmdCopyImage2 = (PFN_vkCmdCopyImage2)get(device, "vkCmdCopyImage2KHR");
	if (!next.CmdBindVertexBuffers2)
		next.CmdBindVertexBuffers2 = (PFN_vkCmdBindVertexBuffers2)get(device, "vkCmdBindVertexBuffers2EXT");
	if (!next.BindBufferMemory2)
		next.BindBufferMemory2 = (PFN_vkBindBufferMemory2)get(device, "vkBindBufferMemory2KHR");
	if (!next.CreateDescriptorUpdateTemplate)
		next.CreateDescriptorUpdateTemplate = (PFN_vkCreateDescriptorUpdateTemplate)get(device, "vkCreateDescriptorUpdateTemplateKHR");
	if (!next.DestroyDescriptorUpdateTemplate)
		next.DestroyDescriptorUpdateTemplate = (PFN_vkDestroyDescriptorUpdateTemplate)get(device, "vkDestroyDescriptorUpdateTemplateKHR");
	if (!next.UpdateDescriptorSetWithTemplate)
		next.UpdateDescriptorSetWithTemplate = (PFN_vkUpdateDescriptorSetWithTemplate)get(device, "vkUpdateDescriptorSetWithTemplateKHR");
	// And these by their Vulkan 1.4 names
	if (!next.CmdBindIndexBuffer2KHR)
		next.CmdBindIndexBuffer2KHR = (PFN_vkCmdBindIndexBuffer2KHR)by_core_name(get, device, vulkan,
			"vkCmdBindIndexBuffer2", (void*)exports.CmdBindIndexBuffer2KHR);
	if (!next.CmdBindDescriptorSets2KHR)
		next.CmdBindDescriptorSets2KHR = (PFN_vkCmdBindDescriptorSets2KHR)by_core_name(get, device, vulkan,
			"vkCmdBindDescriptorSets2", (void*)exports.CmdBindDescriptorSets2KHR);
	if (!next.CmdPushDescriptorSetKHR)
		next.CmdPushDescriptorSetKHR = (PFN_vkCmdPushDescriptorSetKHR)by_core_name(get, device, vulkan,
			"vkCmdPushDescriptorSet", (void*)exports.CmdPushDescriptorSetKHR);
	if (!next.CmdPushDescriptorSetWithTemplateKHR)
		next.CmdPushDescriptorSetWithTemplateKHR = (PFN_vkCmdPushDescriptorSetWithTemplateKHR)by_core_name(get, device, vulkan,
			"vkCmdPushDescriptorSetWithTemplate", (void*)exports.CmdPushDescriptorSetWithTemplateKHR);
	if (!next.CmdPushDescriptorSet2KHR)
		next.CmdPushDescriptorSet2KHR = (PFN_vkCmdPushDescriptorSet2KHR)by_core_name(get, device, vulkan,
			"vkCmdPushDescriptorSet2", (void*)exports.CmdPushDescriptorSet2KHR);
	if (!next.CmdPushDescriptorSetWithTemplate2KHR)
		next.CmdPushDescriptorSetWithTemplate2KHR = (PFN_vkCmdPushDescriptorSetWithTemplate2KHR)by_core_name(get, device, vulkan,
			"vkCmdPushDescriptorSetWithTemplate2", (void*)exports.CmdPushDescriptorSetWithTemplate2KHR);
	if (!next.CmdDispatchBase)
		next.CmdDispatchBase = (PFN_vkCmdDispatchBase)get(device, "vkCmdDispatchBaseKHR");
	// Before Vulkan 1.2
	if (!next.CmdDrawIndirectCount)
		next.CmdDrawIndirectCount = (PFN_vkCmdDrawIndirectCount)get(device, "vkCmdDrawIndirectCountKHR");
	if (!next.CmdDrawIndirectCount)
		next.CmdDrawIndirectCount = (PFN_vkCmdDrawIndirectCount)get(device, "vkCmdDrawIndirectCountAMD");
	if (!next.CmdDrawIndexedIndirectCount)
		next.CmdDrawIndexedIndirectCount = (PFN_vkCmdDrawIndexedIndirectCount)get(device, "vkCmdDrawIndexedIndirectCountKHR");
	if (!next.CmdDrawIndexedIndirectCount)
		next.CmdDrawIndexedIndirectCount = (PFN_vkCmdDrawIndexedIndirectCount)get(device, "vkCmdDrawIndexedIndirectCountAMD");
	PFN_vkSetLatencyMarkerNV set_latency_marker = (PFN_vkSetLatencyMarkerNV)get(device, "vkSetLatencyMarkerNV");

	AcquireSRWLockExclusive(&dispatch_lock);

	for (i = 0; i < ARRAYSIZE(dispatch_tables) && !slot; i++) {
		if (!dispatch_tables[i].key)
			slot = &dispatch_tables[i];
	}
	if (slot) {
		slot->device = device;
		slot->native = native;
		slot->next = next;
		slot->next_set_latency_marker = set_latency_marker;
		MemoryBarrier();
		// Whoever looks for it finds it complete
		slot->key = *(void**)device;
	}

	ReleaseSRWLockExclusive(&dispatch_lock);

	if (!slot)
		VkDumpNote("*** Too many Vulkan devices, calls of %p are only seen where they go through the exports\n", device);

	if (native) {
		VkShimApi api = {};
		api.GetSwapchainImagesKHR = next.GetSwapchainImagesKHR;
		api.CreateSemaphore = (PFN_vkCreateSemaphore)get(device, "vkCreateSemaphore");
		api.DestroySemaphore = (PFN_vkDestroySemaphore)get(device, "vkDestroySemaphore");
		api.GetPhysicalDeviceSurfaceCapabilitiesKHR = (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)vulkan_export(vulkan, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
		api.AllocateMemory = next.AllocateMemory;
		api.FreeMemory = next.FreeMemory;
		api.MapMemory = next.MapMemory;
		api.UnmapMemory = next.UnmapMemory;
		api.FlushMappedMemoryRanges = next.FlushMappedMemoryRanges;
		api.InvalidateMappedMemoryRanges = (PFN_vkInvalidateMappedMemoryRanges)get(device, "vkInvalidateMappedMemoryRanges");
		api.CreateBuffer = next.CreateBuffer;
		api.DestroyBuffer = next.DestroyBuffer;
		api.GetBufferMemoryRequirements = (PFN_vkGetBufferMemoryRequirements)get(device, "vkGetBufferMemoryRequirements");
		api.BindBufferMemory = next.BindBufferMemory;
		api.CreateImage = next.CreateImage;
		api.DestroyImage = next.DestroyImage;
		api.GetImageMemoryRequirements = (PFN_vkGetImageMemoryRequirements)get(device, "vkGetImageMemoryRequirements");
		api.BindImageMemory = (PFN_vkBindImageMemory)get(device, "vkBindImageMemory");
		api.CreateImageView = next.CreateImageView;
		api.DestroyImageView = next.DestroyImageView;
		api.CreateBufferView = (PFN_vkCreateBufferView)get(device, "vkCreateBufferView");
		api.DestroyBufferView = (PFN_vkDestroyBufferView)get(device, "vkDestroyBufferView");
		api.CreateSampler = (PFN_vkCreateSampler)get(device, "vkCreateSampler");
		api.DestroySampler = (PFN_vkDestroySampler)get(device, "vkDestroySampler");
		api.CreateCommandPool = (PFN_vkCreateCommandPool)get(device, "vkCreateCommandPool");
		api.DestroyCommandPool = next.DestroyCommandPool;
		api.AllocateCommandBuffers = next.AllocateCommandBuffers;
		api.FreeCommandBuffers = next.FreeCommandBuffers;
		api.BeginCommandBuffer = next.BeginCommandBuffer;
		api.EndCommandBuffer = (PFN_vkEndCommandBuffer)get(device, "vkEndCommandBuffer");
		api.ResetCommandBuffer = next.ResetCommandBuffer;
		api.CmdCopyBuffer = next.CmdCopyBuffer;
		api.CmdCopyImage = next.CmdCopyImage;
		api.CmdCopyBufferToImage = next.CmdCopyBufferToImage;
		api.CmdCopyImageToBuffer = (PFN_vkCmdCopyImageToBuffer)get(device, "vkCmdCopyImageToBuffer");
		api.CmdFillBuffer = next.CmdFillBuffer;
		api.CmdUpdateBuffer = next.CmdUpdateBuffer;
		api.CmdClearColorImage = next.CmdClearColorImage;
		api.CmdClearDepthStencilImage = (PFN_vkCmdClearDepthStencilImage)get(device, "vkCmdClearDepthStencilImage");
		api.CmdPipelineBarrier = next.CmdPipelineBarrier;
		api.CreateFence = (PFN_vkCreateFence)get(device, "vkCreateFence");
		api.DestroyFence = (PFN_vkDestroyFence)get(device, "vkDestroyFence");
		api.GetFenceStatus = (PFN_vkGetFenceStatus)get(device, "vkGetFenceStatus");
		api.ResetFences = (PFN_vkResetFences)get(device, "vkResetFences");
		api.WaitForFences = (PFN_vkWaitForFences)get(device, "vkWaitForFences");
		api.QueueSubmit = next.QueueSubmit;
		api.DeviceWaitIdle = next.DeviceWaitIdle;
		api.CreateShaderModule = next.CreateShaderModule;
		api.DestroyShaderModule = next.DestroyShaderModule;
		api.CreateGraphicsPipelines = next.CreateGraphicsPipelines;
		api.CreateRenderPass = next.CreateRenderPass;
		api.DestroyRenderPass = next.DestroyRenderPass;
		api.CreateFramebuffer = next.CreateFramebuffer;
		api.DestroyFramebuffer = next.DestroyFramebuffer;
		api.CmdBeginRenderPass = next.CmdBeginRenderPass;
		api.CmdEndRenderPass = next.CmdEndRenderPass;
		api.CmdSetViewport = (PFN_vkCmdSetViewport)get(device, "vkCmdSetViewport");
		api.CmdSetScissor = (PFN_vkCmdSetScissor)get(device, "vkCmdSetScissor");
		api.CmdSetBlendConstants = next.CmdSetBlendConstants;
		api.CmdSetStencilReference = (PFN_vkCmdSetStencilReference)get(device, "vkCmdSetStencilReference");
		api.CmdBindIndexBuffer = next.CmdBindIndexBuffer;
		api.CmdBindVertexBuffers = next.CmdBindVertexBuffers;
		api.CmdDraw = next.CmdDraw;
		api.CmdDrawIndexed = next.CmdDrawIndexed;
		api.CreateComputePipelines = next.CreateComputePipelines;
		api.DestroyPipeline = next.DestroyPipeline;
		api.CreateDescriptorSetLayout = next.CreateDescriptorSetLayout;
		api.DestroyDescriptorSetLayout = next.DestroyDescriptorSetLayout;
		api.CreatePipelineLayout = next.CreatePipelineLayout;
		api.DestroyPipelineLayout = next.DestroyPipelineLayout;
		api.CreateDescriptorPool = (PFN_vkCreateDescriptorPool)get(device, "vkCreateDescriptorPool");
		api.DestroyDescriptorPool = (PFN_vkDestroyDescriptorPool)get(device, "vkDestroyDescriptorPool");
		api.ResetDescriptorPool = (PFN_vkResetDescriptorPool)get(device, "vkResetDescriptorPool");
		api.AllocateDescriptorSets = next.AllocateDescriptorSets;
		api.UpdateDescriptorSets = next.UpdateDescriptorSets;
		api.CmdBindPipeline = next.CmdBindPipeline;
		api.CmdBindDescriptorSets = next.CmdBindDescriptorSets;
		api.CmdDispatch = next.CmdDispatch;
		api.GetPhysicalDeviceQueueFamilyProperties = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)vulkan_export(vulkan, "vkGetPhysicalDeviceQueueFamilyProperties");
		api.GetPhysicalDeviceMemoryProperties = (PFN_vkGetPhysicalDeviceMemoryProperties)vulkan_export(vulkan, "vkGetPhysicalDeviceMemoryProperties");
		api.GetPhysicalDeviceImageFormatProperties = (PFN_vkGetPhysicalDeviceImageFormatProperties)vulkan_export(vulkan, "vkGetPhysicalDeviceImageFormatProperties");
		api.GetPhysicalDeviceFormatProperties = (PFN_vkGetPhysicalDeviceFormatProperties)vulkan_export(vulkan, "vkGetPhysicalDeviceFormatProperties");
		api.GetPhysicalDeviceProperties = (PFN_vkGetPhysicalDeviceProperties)vulkan_export(vulkan, "vkGetPhysicalDeviceProperties");
		api.GetPhysicalDeviceFeatures = (PFN_vkGetPhysicalDeviceFeatures)vulkan_export(vulkan, "vkGetPhysicalDeviceFeatures");
		api.GetPhysicalDeviceProperties2 = (PFN_vkGetPhysicalDeviceProperties2)vulkan_export(vulkan, "vkGetPhysicalDeviceProperties2");
		VkShimDevice(device, physical_device, &api, features);
	}

	if (slot && vk_mods_active) {
		VkModsApi api = {};
		api.GetDeviceProcAddr = get;

		api.GetPhysicalDeviceMemoryProperties = (PFN_vkGetPhysicalDeviceMemoryProperties)
			vulkan_export(vulkan, "vkGetPhysicalDeviceMemoryProperties");
		api.GetBufferMemoryRequirements = (PFN_vkGetBufferMemoryRequirements)get(device, "vkGetBufferMemoryRequirements");
		api.AllocateMemory = next.AllocateMemory;
		api.CreateBuffer = next.CreateBuffer;
		api.DestroyBuffer = next.DestroyBuffer;
		api.BindBufferMemory = next.BindBufferMemory;
		api.MapMemory = next.MapMemory;
		api.UnmapMemory = next.UnmapMemory;
		api.FreeMemory = next.FreeMemory;
		api.CreateGraphicsPipelines = next.CreateGraphicsPipelines;
		api.CreateComputePipelines = next.CreateComputePipelines;
		api.DestroyPipeline = next.DestroyPipeline;
		api.CmdBindPipeline = next.CmdBindPipeline;
		api.CmdSetBlendConstants = next.CmdSetBlendConstants;
		api.GetPhysicalDeviceFormatProperties = (PFN_vkGetPhysicalDeviceFormatProperties)vulkan_export(vulkan, "vkGetPhysicalDeviceFormatProperties");
		api.CmdBindVertexBuffers = next.CmdBindVertexBuffers;
		api.CmdBindIndexBuffer = next.CmdBindIndexBuffer;
		api.CreateDescriptorPool = (PFN_vkCreateDescriptorPool)get(device, "vkCreateDescriptorPool");
		api.DestroyDescriptorPool = next.DestroyDescriptorPool;
		api.AllocateDescriptorSets = next.AllocateDescriptorSets;
		api.UpdateDescriptorSets = next.UpdateDescriptorSets;
		api.CmdBindDescriptorSets = next.CmdBindDescriptorSets;
		api.CreateImage = (PFN_vkCreateImage)get(device, "vkCreateImage");
		api.DestroyImage = (PFN_vkDestroyImage)get(device, "vkDestroyImage");
		api.GetImageMemoryRequirements = (PFN_vkGetImageMemoryRequirements)get(device, "vkGetImageMemoryRequirements");
		api.BindImageMemory = (PFN_vkBindImageMemory)get(device, "vkBindImageMemory");
		api.CreateImageView = (PFN_vkCreateImageView)get(device, "vkCreateImageView");
		api.DestroyImageView = (PFN_vkDestroyImageView)get(device, "vkDestroyImageView");
		api.CreateBufferView = (PFN_vkCreateBufferView)get(device, "vkCreateBufferView");
		api.DestroyBufferView = (PFN_vkDestroyBufferView)get(device, "vkDestroyBufferView");
		api.CreateCommandPool = (PFN_vkCreateCommandPool)get(device, "vkCreateCommandPool");
		api.DestroyCommandPool = next.DestroyCommandPool;
		api.AllocateCommandBuffers = next.AllocateCommandBuffers;
		api.FreeCommandBuffers = next.FreeCommandBuffers;
		api.BeginCommandBuffer = next.BeginCommandBuffer;
		api.EndCommandBuffer = (PFN_vkEndCommandBuffer)get(device, "vkEndCommandBuffer");
		api.CmdPipelineBarrier = next.CmdPipelineBarrier;
		api.CreateRenderPass = next.CreateRenderPass;
		api.DestroyRenderPass = next.DestroyRenderPass;
		api.CmdBeginRenderPass = next.CmdBeginRenderPass;
		api.CmdEndRenderPass = next.CmdEndRenderPass;
		api.CmdCopyBufferToImage = next.CmdCopyBufferToImage;
		api.CmdCopyBuffer = next.CmdCopyBuffer;
		api.CmdCopyImageToBuffer = (PFN_vkCmdCopyImageToBuffer)get(device, "vkCmdCopyImageToBuffer");
		api.WaitForFences = (PFN_vkWaitForFences)get(device, "vkWaitForFences");
		api.CmdFillBuffer = (PFN_vkCmdFillBuffer)get(device, "vkCmdFillBuffer");
		api.QueueSubmit = next.QueueSubmit;
		api.CreateSemaphore = (PFN_vkCreateSemaphore)get(device, "vkCreateSemaphore");
		api.DestroySemaphore = (PFN_vkDestroySemaphore)get(device, "vkDestroySemaphore");
		api.CmdDraw = next.CmdDraw;
		api.CmdDrawIndexed = next.CmdDrawIndexed;
		api.CreateFence = (PFN_vkCreateFence)get(device, "vkCreateFence");
		api.DestroyFence = (PFN_vkDestroyFence)get(device, "vkDestroyFence");
		api.GetFenceStatus = (PFN_vkGetFenceStatus)get(device, "vkGetFenceStatus");
		api.ResetFences = (PFN_vkResetFences)get(device, "vkResetFences");
		api.GetPhysicalDeviceProperties = (PFN_vkGetPhysicalDeviceProperties)
			vulkan_export(vulkan, "vkGetPhysicalDeviceProperties");
		api.CreateShaderModule = next.CreateShaderModule;
		api.DestroyShaderModule = next.DestroyShaderModule;
		api.CreatePipelineLayout = next.CreatePipelineLayout;
		api.DestroyPipelineLayout = next.DestroyPipelineLayout;
		api.CreateDescriptorSetLayout = next.CreateDescriptorSetLayout;
		api.DestroyDescriptorSetLayout = next.DestroyDescriptorSetLayout;
		api.CreateSampler = (PFN_vkCreateSampler)get(device, "vkCreateSampler");
		api.DestroySampler = (PFN_vkDestroySampler)get(device, "vkDestroySampler");
		VkModsDevice(device, physical_device, &api, features.fragment_stores, features.independent_blend, !external_memory ? NULL
			: (PFN_vkGetMemoryWin32HandlePropertiesKHR)get(device, "vkGetMemoryWin32HandlePropertiesKHR"),
			!external_semaphore ? NULL
			: (PFN_vkImportSemaphoreWin32HandleKHR)get(device, "vkImportSemaphoreWin32HandleKHR"));

		VkGpuTimingApi timing = {};
		timing.GetPhysicalDeviceProperties = api.GetPhysicalDeviceProperties;
		timing.GetPhysicalDeviceQueueFamilyProperties = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)
			vulkan_export(vulkan, "vkGetPhysicalDeviceQueueFamilyProperties");
		VkDHashDevice(device, physical_device, api, timing.GetPhysicalDeviceQueueFamilyProperties,
			(PFN_vkGetPhysicalDeviceFormatProperties)vulkan_export(vulkan, "vkGetPhysicalDeviceFormatProperties"),
			next.CreateComputePipelines,
			next.CmdDispatch, (PFN_vkCmdPushConstants)get(device, "vkCmdPushConstants"));
		timing.CreateQueryPool = (PFN_vkCreateQueryPool)get(device, "vkCreateQueryPool");
		timing.DestroyQueryPool = (PFN_vkDestroyQueryPool)get(device, "vkDestroyQueryPool");
		timing.GetQueryPoolResults = (PFN_vkGetQueryPoolResults)get(device, "vkGetQueryPoolResults");
		timing.CreateCommandPool = api.CreateCommandPool;
		timing.DestroyCommandPool = api.DestroyCommandPool;
		timing.AllocateCommandBuffers = api.AllocateCommandBuffers;
		timing.BeginCommandBuffer = api.BeginCommandBuffer;
		timing.EndCommandBuffer = api.EndCommandBuffer;
		timing.CmdResetQueryPool = (PFN_vkCmdResetQueryPool)get(device, "vkCmdResetQueryPool");
		timing.CmdWriteTimestamp = (PFN_vkCmdWriteTimestamp)get(device, "vkCmdWriteTimestamp");
		if (calibrated) {
			timing.GetCalibratedTimestamps = (PFN_vkGetCalibratedTimestampsKHR)get(device,
				!strcmp(calibrated, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)
				? "vkGetCalibratedTimestampsKHR" : "vkGetCalibratedTimestampsEXT");
		}
		VkGpuTimingDevice(device, physical_device, &timing);
	}
}

static VkBool32 VKAPI_CALL address_bound(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT types,
		const VkDebugUtilsMessengerCallbackDataEXT *data, void *user)
{
	const VkBaseInStructure *next;

	if (!(types & VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT) || !data)
		return VK_FALSE;
	for (next = (const VkBaseInStructure*)data->pNext; next; next = next->pNext) {
		if (next->sType != VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT)
			continue;
		const VkDeviceAddressBindingCallbackDataEXT *binding = (const VkDeviceAddressBindingCallbackDataEXT*)next;
		VkModsAddressBinding(binding->bindingType == VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT, binding->baseAddress,
			binding->size, data->objectCount ? data->pObjects[0].objectType : VK_OBJECT_TYPE_UNKNOWN,
			data->objectCount ? data->pObjects[0].objectHandle : 0);
		break;
	}
	return VK_FALSE;
}

static void remember_native_versions(VkInstance instance, uint32_t app_version)
{
	auto get = fnOrigGetInstanceProcAddr;
	if (!get)
		return;
	auto enumerate = (PFN_vkEnumeratePhysicalDevices)get(instance, "vkEnumeratePhysicalDevices");
	auto properties = (PFN_vkGetPhysicalDeviceProperties)get(instance, "vkGetPhysicalDeviceProperties");
	uint32_t count = 0;
	if (!enumerate || !properties || enumerate(instance, &count, nullptr) != VK_SUCCESS)
		return;
	std::vector<VkPhysicalDevice> physical(count);
	if (enumerate(instance, &count, physical.data()) != VK_SUCCESS)
		return;
	for (uint32_t i = 0; i < count; ++i) {
		VkPhysicalDeviceProperties props;
		properties(physical[i], &props);
		AcquireSRWLockExclusive(&dispatch_lock);
		native_versions[physical[i]] = {instance, min(props.apiVersion, app_version ? app_version : VK_API_VERSION_1_0)};
		ReleaseSRWLockExclusive(&dispatch_lock);
	}
}

static void VKAPI_CALL Hooked_vkDestroyInstance(VkInstance instance, const VkAllocationCallbacks *allocator)
{
	AcquireSRWLockExclusive(&dispatch_lock);
	for (auto it = native_versions.begin(); it != native_versions.end();) {
		if (it->second.first == instance)
			it = native_versions.erase(it);
		else
			++it;
	}
	ReleaseSRWLockExclusive(&dispatch_lock);
	fnOrigDestroyInstance(instance, allocator);
}

// Decided at the first call, so that the instance and the device agree. The
// mods' shaders need SPIR-V on the native backend, so without it the D3D12
// backend is used.
static bool native_backend()
{
	static const bool native = [] {
		if (!G->vk_native_backend)
			return false;
		if (Dx12DxcSpirvAvailable())
			return true;
		VkLogInfo("dxcompiler.dll cannot compile to SPIR-V: using vk_backend = d3d12\n");
		return false;
	}();
	return native;
}

// With vulkan and vk_dump_hashes the instance gets VK_EXT_debug_utils and a
// messenger of ours, which is how the device tells what its GPU addresses are
// bound to (VkModsAddressBinding). Failing that it is made as the game asks.
static VkResult VKAPI_CALL Hooked_vkCreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *allocator,
		VkInstance *instance)
{
	HINSTANCE vulkan = GetModuleHandleW(L"vulkan-1.dll");
	PFN_vkEnumerateInstanceExtensionProperties enumerate = (PFN_vkEnumerateInstanceExtensionProperties)
		vulkan_export(vulkan, "vkEnumerateInstanceExtensionProperties");
	PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)vulkan_export(vulkan, "vkGetInstanceProcAddr");
	VkDebugUtilsMessengerCreateInfoEXT messenger_info = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
	PFN_vkCreateDebugUtilsMessengerEXT create_messenger;
	VkDebugUtilsMessengerEXT messenger;
	std::vector<VkExtensionProperties> available;
	std::vector<const char*> names;
	VkInstanceCreateInfo extended;
	bool asked = false, has = false;
	uint32_t count = 0;
	VkResult result;

	if (!InitCommon())
		return fnOrigCreateInstance(info, allocator, instance);
	VkLogInfo("vkCreateInstance, %u extensions\n", info ? info->enabledExtensionCount : 0);
	if (info && mods_enabled() && native_backend()) {
		result = fnOrigCreateInstance(info, allocator, instance);
		if (result == VK_SUCCESS)
			remember_native_versions(*instance, info->pApplicationInfo ? info->pApplicationInfo->apiVersion : 0);
		return result;
	}
	if (!info || !mods_enabled() || !G->vk_dump_hashes || !enumerate || !get)
		return fnOrigCreateInstance(info, allocator, instance);

	names.assign(info->ppEnabledExtensionNames, info->ppEnabledExtensionNames + info->enabledExtensionCount);
	for (const char *name : names)
		asked |= !strcmp(name, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
	if (!asked && enumerate(NULL, &count, NULL) == VK_SUCCESS) {
		available.resize(count);
		if (enumerate(NULL, &count, available.data()) < VK_SUCCESS)
			count = 0;
		available.resize(count);
		for (const VkExtensionProperties &extension : available)
			has |= !strcmp(extension.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
		if (!has)
			return fnOrigCreateInstance(info, allocator, instance);
		names.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
	}
	extended = *info;
	extended.enabledExtensionCount = (uint32_t)names.size();
	extended.ppEnabledExtensionNames = names.data();
	result = fnOrigCreateInstance(&extended, allocator, instance);
	if (result != VK_SUCCESS)
		return fnOrigCreateInstance(info, allocator, instance);

	create_messenger = (PFN_vkCreateDebugUtilsMessengerEXT)get(*instance, "vkCreateDebugUtilsMessengerEXT");
	messenger_info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT
		| VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
	messenger_info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT;
	messenger_info.pfnUserCallback = address_bound;
	// Kept for as long as the instance is
	if (create_messenger && create_messenger(*instance, &messenger_info, NULL, &messenger) == VK_SUCCESS)
		binding_messenger = true;
	return result;
}

static bool writable(const void *at, size_t bytes)
{
	const DWORD writes = PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY;
	MEMORY_BASIC_INFORMATION memory;

	if (!VirtualQuery(at, &memory, sizeof(memory)) || memory.State != MEM_COMMIT
	    || !(memory.Protect & writes) || (memory.Protect & PAGE_GUARD))
		return false;
	return (const BYTE*)at + bytes <= (const BYTE*)memory.BaseAddress + memory.RegionSize;
}

// What makes a device with the game's create info: with what lets
// VkModsDeviceLost say where the GPU was, as far as the driver has that, if
// diagnose is set, and failing that as given
static VkResult create_diagnosed(VkPhysicalDevice physical_device, const VkDeviceCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkDevice *device, bool diagnose, bool *fault, bool *checkpoints, bool *bindings)
{
	HINSTANCE vulkan = GetModuleHandleW(L"vulkan-1.dll");
	PFN_vkEnumerateDeviceExtensionProperties enumerate = (PFN_vkEnumerateDeviceExtensionProperties)
		vulkan_export(vulkan, "vkEnumerateDeviceExtensionProperties");
	PFN_vkGetPhysicalDeviceFeatures2 get_features = (PFN_vkGetPhysicalDeviceFeatures2)
		vulkan_export(vulkan, "vkGetPhysicalDeviceFeatures2");
	VkPhysicalDeviceFaultFeaturesEXT fault_features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT };
	VkPhysicalDeviceAddressBindingReportFeaturesEXT binding_features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT };
	VkPhysicalDeviceFeatures2 features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
	std::vector<VkExtensionProperties> available;
	std::vector<const char*> names;
	VkDeviceCreateInfo diagnosing;
	const VkBaseInStructure *next;
	bool has_fault = false, has_checkpoints = false, has_bindings = false;
	uint32_t count = 0;
	VkResult result;

	*fault = *checkpoints = *bindings = false;
	if (!diagnose || !enumerate || !get_features || enumerate(physical_device, NULL, &count, NULL) != VK_SUCCESS)
		return fnOrigCreateDevice(physical_device, info, allocator, device);

	available.resize(count);
	if (enumerate(physical_device, NULL, &count, available.data()) < VK_SUCCESS)
		count = 0;
	available.resize(count);
	for (const VkExtensionProperties &extension : available) {
		has_fault |= !strcmp(extension.extensionName, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
		has_checkpoints |= !strcmp(extension.extensionName, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
		has_bindings |= !strcmp(extension.extensionName, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
	}
	// Reported to a messenger of the instance, which there has to be
	has_bindings &= binding_messenger;
	// What the game turns on itself is left as it has it
	names.assign(info->ppEnabledExtensionNames, info->ppEnabledExtensionNames + info->enabledExtensionCount);
	for (const char *name : names) {
		if (!strcmp(name, VK_EXT_DEVICE_FAULT_EXTENSION_NAME))
			has_fault = false;
		if (!strcmp(name, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME))
			has_checkpoints = false;
		if (!strcmp(name, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME))
			has_bindings = false;
	}
	for (next = (const VkBaseInStructure*)info->pNext; next; next = next->pNext) {
		has_fault &= next->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT;
		has_bindings &= next->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT;
	}
	if (has_fault || has_bindings) {
		features.pNext = &fault_features;
		fault_features.pNext = &binding_features;
		get_features(physical_device, &features);
		has_fault &= !!fault_features.deviceFault;
		has_bindings &= !!binding_features.reportAddressBinding;
	}
	if (!has_fault && !has_checkpoints && !has_bindings)
		return fnOrigCreateDevice(physical_device, info, allocator, device);

	diagnosing = *info;
	if (has_fault) {
		names.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
		fault_features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT };
		fault_features.deviceFault = VK_TRUE;
		fault_features.pNext = (void*)diagnosing.pNext;
		diagnosing.pNext = &fault_features;
	}
	if (has_bindings) {
		names.push_back(VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME);
		binding_features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT };
		binding_features.reportAddressBinding = VK_TRUE;
		binding_features.pNext = (void*)diagnosing.pNext;
		diagnosing.pNext = &binding_features;
	}
	if (has_checkpoints)
		names.push_back(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
	diagnosing.enabledExtensionCount = (uint32_t)names.size();
	diagnosing.ppEnabledExtensionNames = names.data();

	result = fnOrigCreateDevice(physical_device, &diagnosing, allocator, device);
	if (result == VK_SUCCESS) {
		*fault = has_fault;
		*checkpoints = has_checkpoints;
		*bindings = has_bindings;
		return result;
	}
	VkLogInfo("vkCreateDevice failed with %d once diagnostics were added, made without\n", result);
	return fnOrigCreateDevice(physical_device, info, allocator, device);
}

// Extended rendering needs robustBufferAccess for Vulkan mod buffers.
// D3D11 reads a buffer past its end as zeros, and mods are made for that: a
// bone index past the skeleton a mod put together, constants read further
// than a mod's buffer holds. Vulkan leaves such a read to whatever memory is
// there, and where there is none the device is lost; robustBufferAccess keeps
// it within the buffer. A driver that will not make it so makes it as asked.
// A shader the ShaderRegex sections patch may be given textures the mod has
// not set, which D3D11 reads as zeros and as having no size. The nullDescriptor
// of VK_EXT_robustness2 is how Vulkan has that. Turned on where the driver has
// it for as long as the call takes, and the device is made without it if it
// cannot be made with it.
static VkResult create_with_null_descriptor(VkPhysicalDevice physical_device, const VkDeviceCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkDevice *device, bool diagnose, bool *null_descriptor,
		bool *fault, bool *checkpoints, bool *bindings)
{
	HINSTANCE vulkan = GetModuleHandleW(L"vulkan-1.dll");
	PFN_vkEnumerateDeviceExtensionProperties enumerate = (PFN_vkEnumerateDeviceExtensionProperties)
		vulkan_export(vulkan, "vkEnumerateDeviceExtensionProperties");
	PFN_vkGetPhysicalDeviceFeatures2 get_features = (PFN_vkGetPhysicalDeviceFeatures2)
		vulkan_export(vulkan, "vkGetPhysicalDeviceFeatures2");
	VkPhysicalDeviceRobustness2FeaturesEXT supported = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT };
	VkPhysicalDeviceRobustness2FeaturesEXT ours = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT };
	VkPhysicalDeviceFeatures2 features = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
	VkPhysicalDeviceRobustness2FeaturesEXT *chained = NULL;
	std::vector<VkExtensionProperties> available;
	std::vector<const char*> names;
	VkDeviceCreateInfo null_info = *info;
	bool has_extension = false, enabled = false;
	VkBaseOutStructure *next;
	uint32_t count = 0;
	VkResult result;

	*null_descriptor = false;
	for (next = (VkBaseOutStructure*)info->pNext; next && !chained; next = next->pNext) {
		if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT)
			chained = (VkPhysicalDeviceRobustness2FeaturesEXT*)next;
	}
	names.assign(info->ppEnabledExtensionNames, info->ppEnabledExtensionNames + info->enabledExtensionCount);
	for (const char *name : names)
		enabled |= !strcmp(name, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
	if (enabled && chained && chained->nullDescriptor) {
		*null_descriptor = true;
		return create_diagnosed(physical_device, info, allocator, device, diagnose, fault, checkpoints, bindings);
	}

	if (enumerate && get_features && enumerate(physical_device, NULL, &count, NULL) == VK_SUCCESS) {
		available.resize(count);
		if (enumerate(physical_device, NULL, &count, available.data()) < VK_SUCCESS)
			count = 0;
		available.resize(count);
		for (const VkExtensionProperties &extension : available)
			has_extension |= !strcmp(extension.extensionName, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
	}
	if (has_extension) {
		features.pNext = &supported;
		get_features(physical_device, &features);
	}
	if (!supported.nullDescriptor || (chained && !writable(&chained->nullDescriptor, sizeof(VkBool32))))
		return create_diagnosed(physical_device, info, allocator, device, diagnose, fault, checkpoints, bindings);

	if (!enabled) {
		names.push_back(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME);
		null_info.enabledExtensionCount = (uint32_t)names.size();
		null_info.ppEnabledExtensionNames = names.data();
	}
	if (chained) {
		chained->nullDescriptor = VK_TRUE;
	} else {
		ours.nullDescriptor = VK_TRUE;
		ours.pNext = (void*)null_info.pNext;
		null_info.pNext = &ours;
	}
	result = create_diagnosed(physical_device, &null_info, allocator, device, diagnose, fault, checkpoints, bindings);
	if (chained)
		chained->nullDescriptor = VK_FALSE;
	if (result == VK_SUCCESS) {
		*null_descriptor = true;
		return result;
	}
	VkLogInfo("vkCreateDevice failed with %d with the nullDescriptor of VK_EXT_robustness2, made without\n", result);
	return create_diagnosed(physical_device, info, allocator, device, diagnose, fault, checkpoints, bindings);
}

static VkResult create_device(VkPhysicalDevice physical_device, const VkDeviceCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkDevice *device, bool mods,
		bool *robust, bool *null_descriptor, bool *fault, bool *checkpoints, bool *bindings, VkShimFeatures *features = nullptr)
{
	PFN_vkGetPhysicalDeviceFeatures get_features = (PFN_vkGetPhysicalDeviceFeatures)vulkan_export(
		GetModuleHandleW(L"vulkan-1.dll"), "vkGetPhysicalDeviceFeatures");
	VkPhysicalDeviceFeatures supported = {}, enabled = {};
	VkPhysicalDeviceFeatures2 *chained = NULL;
	VkDeviceCreateInfo robust_info;
	VkBaseOutStructure *next;
	bool diagnose;
	VkResult result;

	*robust = *null_descriptor = *fault = *checkpoints = *bindings = false;
	if (!info || !mods)
		return fnOrigCreateDevice(physical_device, info, allocator, device);
	diagnose = G->vk_dump_hashes && !native_backend();

	if (get_features)
		get_features(physical_device, &supported);
	robust_info = *info;
	if (info->pEnabledFeatures) {
		enabled = *info->pEnabledFeatures;
	} else {
		for (next = (VkBaseOutStructure*)info->pNext; next && !chained; next = next->pNext) {
			if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)
				chained = (VkPhysicalDeviceFeatures2*)next;
		}
		if (chained)
			enabled = chained->features;
	}
	if (features)
		features->independent_blend = !!enabled.independentBlend;
	if (enabled.robustBufferAccess || !supported.robustBufferAccess
	    || (chained && !writable(&chained->features.robustBufferAccess, sizeof(VkBool32))))
		return create_with_null_descriptor(physical_device, info, allocator, device, diagnose, null_descriptor, fault, checkpoints, bindings);

	// The game's own features are only changed for as long as the call takes
	if (chained) {
		chained->features.robustBufferAccess = VK_TRUE;
	} else {
		enabled.robustBufferAccess = VK_TRUE;
		robust_info.pEnabledFeatures = &enabled;
	}
	result = create_with_null_descriptor(physical_device, &robust_info, allocator, device, diagnose, null_descriptor, fault, checkpoints, bindings);
	if (chained)
		chained->features.robustBufferAccess = VK_FALSE;
	if (result == VK_SUCCESS) {
		*robust = true;
		return result;
	}
	VkLogInfo("vkCreateDevice failed with %d with robustBufferAccess, made as the game asked\n", result);
	return create_with_null_descriptor(physical_device, info, allocator, device, diagnose, null_descriptor, fault, checkpoints, bindings);
}

// For the spike log to tell how long a Vulkan queue waited for the CPU: the
// calibrated timestamps extension the game turned on, or one the driver has
// that is to be added, NULL if neither
static const char* calibrated_extension(VkPhysicalDevice physical_device, const VkDeviceCreateInfo *info, bool *add)
{
	PFN_vkEnumerateDeviceExtensionProperties enumerate = (PFN_vkEnumerateDeviceExtensionProperties)
		vulkan_export(GetModuleHandleW(L"vulkan-1.dll"), "vkEnumerateDeviceExtensionProperties");
	std::vector<VkExtensionProperties> available;
	const char *found = NULL;
	uint32_t count = 0, i;

	*add = false;
	for (i = 0; i < info->enabledExtensionCount; i++) {
		if (!strcmp(info->ppEnabledExtensionNames[i], VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
			return VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;
		if (!strcmp(info->ppEnabledExtensionNames[i], VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
			return VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;
	}
	if (!enumerate || enumerate(physical_device, NULL, &count, NULL) != VK_SUCCESS)
		return NULL;
	available.resize(count);
	if (enumerate(physical_device, NULL, &count, available.data()) < VK_SUCCESS)
		return NULL;
	available.resize(count);
	for (const VkExtensionProperties &extension : available) {
		if (!strcmp(extension.extensionName, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
			found = VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;
		else if (!found && !strcmp(extension.extensionName, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
			found = VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME;
	}
	*add = !!found;
	return found;
}

static VkResult create_native_device(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkDevice *device, VkShimFeatures &enabled,
		bool *robust, bool *null_descriptor, bool *fault, bool *checkpoints, bool *bindings)
{
	HINSTANCE vulkan = GetModuleHandleW(L"vulkan-1.dll");
	auto get = (PFN_vkGetPhysicalDeviceFeatures2)vulkan_export(vulkan, "vkGetPhysicalDeviceFeatures2");
	auto extensions = (PFN_vkEnumerateDeviceExtensionProperties)vulkan_export(vulkan, "vkEnumerateDeviceExtensionProperties");
	VkPhysicalDeviceScalarBlockLayoutFeatures scalar = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES};
	VkPhysicalDeviceFeatures2 supported = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
	VkPhysicalDeviceFeatures2 *core = nullptr;
	VkPhysicalDeviceShaderDrawParametersFeatures draw = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES};
	VkBool32 *draw_bit = nullptr;
	VkBool32 *scalar_bit = nullptr;
	AcquireSRWLockShared(&dispatch_lock);
	auto it = native_versions.find(physical);
	uint32_t api_version = it != native_versions.end() ? it->second.second : VK_API_VERSION_1_0;
	bool version12 = api_version >= VK_API_VERSION_1_2;
	ReleaseSRWLockShared(&dispatch_lock);
	bool mirror_clamp = false;
	bool timeline = false;
	for (uint32_t i = 0; i < info->enabledExtensionCount; ++i)
		mirror_clamp |= !strcmp(info->ppEnabledExtensionNames[i], VK_KHR_SAMPLER_MIRROR_CLAMP_TO_EDGE_EXTENSION_NAME);
	for (auto *p = (VkBaseOutStructure*)info->pNext; p; p = p->pNext) {
		if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2)
			core = (VkPhysicalDeviceFeatures2*)p;
		if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES)
			draw_bit = &((VkPhysicalDeviceVulkan11Features*)p)->shaderDrawParameters;
		if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES)
			draw_bit = &((VkPhysicalDeviceShaderDrawParametersFeatures*)p)->shaderDrawParameters;
		if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
			scalar_bit = &((VkPhysicalDeviceVulkan12Features*)p)->scalarBlockLayout;
			timeline = !!((VkPhysicalDeviceVulkan12Features*)p)->timelineSemaphore;
			version12 = true;
			mirror_clamp |= !!((VkPhysicalDeviceVulkan12Features*)p)->samplerMirrorClampToEdge;
		}
		if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES)
			timeline = !!((VkPhysicalDeviceTimelineSemaphoreFeatures*)p)->timelineSemaphore;
		if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES)
			scalar_bit = &((VkPhysicalDeviceScalarBlockLayoutFeatures*)p)->scalarBlockLayout;
	}
	uint32_t count = 0;
	bool extension = false;
	if (extensions && extensions(physical, nullptr, &count, nullptr) == VK_SUCCESS) {
		std::vector<VkExtensionProperties> available(count);
		if (extensions(physical, nullptr, &count, available.data()) == VK_SUCCESS)
			for (const auto &entry : available)
				extension |= !strcmp(entry.extensionName, VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME);
	}
	if (version12 || extension || scalar_bit)
		supported.pNext = &scalar;
	if (api_version >= VK_API_VERSION_1_1) {
		draw.pNext = supported.pNext;
		supported.pNext = &draw;
	}
	if (get)
		get(physical, &supported);
	VkDeviceCreateInfo ci = *info;
	VkPhysicalDeviceFeatures original = core ? core->features : info->pEnabledFeatures ? *info->pEnabledFeatures : VkPhysicalDeviceFeatures{};
	VkPhysicalDeviceFeatures features = original;
	auto original_scalar = scalar_bit ? *scalar_bit : VK_FALSE;
	if (!core || writable(&core->features, sizeof(core->features))) {
		features.geometryShader |= supported.features.geometryShader;
		features.dualSrcBlend |= supported.features.dualSrcBlend;
		features.independentBlend |= supported.features.independentBlend;
		features.depthClamp |= supported.features.depthClamp;
		features.fillModeNonSolid |= supported.features.fillModeNonSolid;
		features.fragmentStoresAndAtomics |= supported.features.fragmentStoresAndAtomics;
		features.depthBiasClamp |= supported.features.depthBiasClamp;
		features.multiViewport |= supported.features.multiViewport;
		features.shaderStorageImageReadWithoutFormat |= supported.features.shaderStorageImageReadWithoutFormat;
		features.shaderStorageImageWriteWithoutFormat |= supported.features.shaderStorageImageWriteWithoutFormat;
		if (core)
			core->features = features;
		else
			ci.pEnabledFeatures = &features;
	}
	std::vector<const char*> names;
	bool scalar_enabled = original_scalar != 0;
	if (scalar.scalarBlockLayout && (!scalar_bit || writable(scalar_bit, sizeof(*scalar_bit)))) {
		if (!version12 && extension) {
			for (uint32_t i = 0; i < ci.enabledExtensionCount; ++i)
				names.push_back(ci.ppEnabledExtensionNames[i]);
			if (std::none_of(names.begin(), names.end(), [](const char *n) { return !strcmp(n, VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME); }))
				names.push_back(VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME);
			ci.enabledExtensionCount = (uint32_t)names.size();
			ci.ppEnabledExtensionNames = names.data();
		}
		if (scalar_bit)
			*scalar_bit = VK_TRUE;
		else {
			scalar.pNext = (void*)ci.pNext;
			ci.pNext = &scalar;
		}
		scalar_enabled = true;
	}
	auto original_draw = draw_bit ? *draw_bit : VK_FALSE;
	bool draw_enabled = original_draw != 0;
	if (draw.shaderDrawParameters && (!draw_bit || writable(draw_bit, sizeof(*draw_bit)))) {
		if (draw_bit)
			*draw_bit = VK_TRUE;
		else {
			draw.pNext = (void*)ci.pNext;
			ci.pNext = &draw;
		}
		draw_enabled = true;
	}
	VkResult result = create_device(physical, &ci, allocator, device, true, robust, null_descriptor, fault, checkpoints, bindings);
	if (core && memcmp(&core->features, &original, sizeof(original)))
		core->features = original;
	if (draw_bit && *draw_bit != original_draw)
		*draw_bit = original_draw;
	if (scalar_bit && *scalar_bit != original_scalar)
		*scalar_bit = original_scalar;
	if (result != VK_SUCCESS) {
		VkLogInfo("Native shim device features rejected (%d), retrying with game features\n", result);
		result = create_device(physical, info, allocator, device, true, robust, null_descriptor, fault, checkpoints, bindings);
		features = original;
		draw_enabled = original_draw != 0;
		scalar_enabled = original_scalar != 0;
	}
	enabled = {api_version, !!features.geometryShader, !!features.independentBlend, !!features.depthClamp,
		!!features.fillModeNonSolid, !!features.fragmentStoresAndAtomics, !!features.depthBiasClamp, !!features.multiViewport, draw_enabled, !!features.dualSrcBlend,
		scalar_enabled, !!features.shaderStorageImageReadWithoutFormat,
		!!features.shaderStorageImageWriteWithoutFormat, *null_descriptor, !!features.samplerAnisotropy,
		!!features.imageCubeArray, mirror_clamp, timeline && (info->queueCreateInfoCount > 1 ||
			(info->queueCreateInfoCount && info->pQueueCreateInfos[0].queueCount > 1))};
	if (result == VK_SUCCESS)
		VkLogInfo("Native shim features: scalarBlockLayout %u, storage image read/write without format %u/%u, nullDescriptor %u, geometryShader %u/%u\n",
			enabled.scalar_layout, enabled.storage_read, enabled.storage_write, enabled.null_descriptor, enabled.geometry, supported.features.geometryShader);
	return result;
}

static VkResult VKAPI_CALL Hooked_vkCreateDevice(VkPhysicalDevice physical_device, const VkDeviceCreateInfo *info,
		const VkAllocationCallbacks *allocator, VkDevice *device)
{
	bool external_memory = false, external_semaphore = false, budget = false, robust, null_descriptor, fault, checkpoints, bindings;
	bool add_calibrated = false;
	const char *calibrated = NULL;
	std::vector<const char*> names;
	VkDeviceCreateInfo calibrated_info;
	VkResult result;
	uint32_t i;

	if (!InitCommon())
		return fnOrigCreateDevice(physical_device, info, allocator, device);
	bool mods = mods_enabled();
	const bool native = info && mods && native_backend();
	VkShimFeatures features{};
	auto create = [&](const VkDeviceCreateInfo *request) {
		return native ? create_native_device(physical_device, request, allocator, device, features, &robust, &null_descriptor, &fault, &checkpoints, &bindings)
			: create_device(physical_device, request, allocator, device, mods, &robust, &null_descriptor, &fault, &checkpoints, &bindings, &features);
	};
	if (info && mods && G->bIntendedTargetExe && Profiling::Spike::threshold)
		calibrated = calibrated_extension(physical_device, info, &add_calibrated);
	if (add_calibrated) {
		if (info->enabledExtensionCount)
			names.assign(info->ppEnabledExtensionNames, info->ppEnabledExtensionNames + info->enabledExtensionCount);
		names.push_back(calibrated);
		calibrated_info = *info;
		calibrated_info.enabledExtensionCount = (uint32_t)names.size();
		calibrated_info.ppEnabledExtensionNames = names.data();
		result = create(&calibrated_info);
		if (result != VK_SUCCESS) {
			VkLogInfo("vkCreateDevice failed with %d with %s for the spike log, made without\n", result, calibrated);
			calibrated = NULL;
			result = create(info);
		}
	} else {
		result = create(info);
	}
	if (result != VK_SUCCESS || !device || !*device)
		return result;

	if (!G->bIntendedTargetExe || (!mods && !G->vk_dump_hashes)) {
		VkLogInfo("vkCreateDevice = %p, left alone without extended rendering or vk_dump_hashes\n", *device);
		return result;
	}

	vk_dump_active = G->vk_dump_hashes;
	AcquireSRWLockExclusive(&retained_lock);
	if (mods && mods_enabled())
		enable_retention(*device);
	ReleaseSRWLockExclusive(&retained_lock);
	hook_device_exports();
	for (i = 0; info && i < info->enabledExtensionCount; i++) {
		external_memory |= !strcmp(info->ppEnabledExtensionNames[i], VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
		external_semaphore |= !strcmp(info->ppEnabledExtensionNames[i], VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME);
		budget |= !strcmp(info->ppEnabledExtensionNames[i], VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
	}
	register_device(*device, physical_device, external_memory, external_semaphore, calibrated, native, features);
	if (budget && vk_mods_active)
		VkModsMemoryBudget(*device);
	if (null_descriptor && vk_mods_active)
		VkModsNullDescriptor(*device);

	VkDumpNote("vkCreateDevice = %p, %u extensions\n", *device, info ? info->enabledExtensionCount : 0);
	for (i = 0; info && i < info->enabledExtensionCount; i++)
		VkDumpNote("  %s\n", info->ppEnabledExtensionNames[i]);
	if (robust)
		VkDumpNote("  with robustBufferAccess, which the game had not asked for: no read of a buffer goes past its end, as in D3D11\n");
	if (null_descriptor)
		VkDumpNote("  with the nullDescriptor of " VK_EXT_ROBUSTNESS_2_EXTENSION_NAME ": a texture a patched shader is given and the mod has not set reads as none\n");
	if (fault || checkpoints || bindings) {
		VkDumpNote("  and for telling where the GPU was if the device is lost:%s%s%s\n",
			fault ? " " VK_EXT_DEVICE_FAULT_EXTENSION_NAME : "",
			checkpoints ? " " VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME : "",
			bindings ? " " VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME : "");
	}
	if (vk_mods_active) {
		PFN_vkGetDeviceProcAddr get = fnOrigGetDeviceProcAddr ? fnOrigGetDeviceProcAddr : (PFN_vkGetDeviceProcAddr)
			vulkan_export(GetModuleHandleW(L"vulkan-1.dll"), "vkGetDeviceProcAddr");

		if (get) {
			VkModsDiagnostics(*device,
				fault ? (PFN_vkGetDeviceFaultInfoEXT)get(*device, "vkGetDeviceFaultInfoEXT") : NULL,
				checkpoints ? (PFN_vkCmdSetCheckpointNV)get(*device, "vkCmdSetCheckpointNV") : NULL,
				checkpoints ? (PFN_vkGetQueueCheckpointDataNV)get(*device, "vkGetQueueCheckpointDataNV") : NULL);
		}
	}

	return result;
}

static void VKAPI_CALL Hooked_vkSetLatencyMarkerNV(VkDevice device, VkSwapchainKHR swapchain, const VkSetLatencyMarkerInfoNV *info)
{
	const VkDispatch *dispatch = find_dispatch(device);

	if (dispatch && dispatch->next_set_latency_marker)
		dispatch->next_set_latency_marker(device, swapchain, info);
	if (!info || info->marker != VK_LATENCY_MARKER_PRESENT_START_NV)
		return;
	if (native_dispatch(device))
		VkShimLatencyMarker(info->presentID);
	else if (draw_path(device))
		VkModsLatencyMarker(device, info->presentID);
}

// Instance lookups may precede device creation. Preserve the loader's original
// route for devices for which no interception table was installed.
template<auto Hook, auto Member, size_t Slot = 0, class Ret, class Handle, class... Args>
static PFN_vkVoidFunction instance_alias(PFN_vkVoidFunction real, Ret (VKAPI_PTR *)(Handle, Args...))
{
	static void *volatile original;
	void *prev = InterlockedCompareExchangePointer(&original, (void*)real, nullptr);
	if (prev && prev != (void*)real) {
		if constexpr (Slot + 1 < ARRAYSIZE(dispatch_tables))
			return instance_alias<Hook, Member, Slot + 1>(real, Hook);
		return real;
	}
	static constexpr auto route = +[](Handle handle, Args... args) -> Ret {
		const auto *table = find_dispatch(handle);
		if (table && table->next.*Member)
			return Hook(handle, args...);
		return reinterpret_cast<decltype(Hook)>(original)(handle, args...);
	};
	return reinterpret_cast<PFN_vkVoidFunction>(route);
}

#define VK_DEVICE_ALIASES(X) \
	X(BindBufferMemory2KHR, BindBufferMemory2) \
	X(CmdCopyBuffer2KHR, CmdCopyBuffer2) \
	X(CmdBlitImage2KHR, CmdBlitImage2) \
	X(CmdResolveImage2KHR, CmdResolveImage2) \
	X(CmdCopyImage2KHR, CmdCopyImage2) \
	X(CmdBindVertexBuffers2EXT, CmdBindVertexBuffers2) \
	X(CreateDescriptorUpdateTemplateKHR, CreateDescriptorUpdateTemplate) \
	X(DestroyDescriptorUpdateTemplateKHR, DestroyDescriptorUpdateTemplate) \
	X(UpdateDescriptorSetWithTemplateKHR, UpdateDescriptorSetWithTemplate) \
	X(QueueSubmit2KHR, QueueSubmit2) \
	X(CmdDispatchBaseKHR, CmdDispatchBase) \
	X(CmdDrawIndirectCountKHR, CmdDrawIndirectCount) \
	X(CmdDrawIndirectCountAMD, CmdDrawIndirectCount) \
	X(CmdDrawIndexedIndirectCountKHR, CmdDrawIndexedIndirectCount) \
	X(CmdDrawIndexedIndirectCountAMD, CmdDrawIndexedIndirectCount) \
	X(MapMemory2, MapMemory2KHR) \
	X(UnmapMemory2, UnmapMemory2KHR) \
	X(CmdPipelineBarrier2KHR, CmdPipelineBarrier2) \
	X(CmdEndRenderPass2KHR, CmdEndRenderPass2) \
	X(CmdWaitEvents2KHR, CmdWaitEvents2) \
	X(CmdCopyBufferToImage2KHR, CmdCopyBufferToImage2) \
	X(CmdBindIndexBuffer2, CmdBindIndexBuffer2KHR) \
	X(CmdBindDescriptorSets2, CmdBindDescriptorSets2KHR) \
	X(CmdPushDescriptorSet, CmdPushDescriptorSetKHR) \
	X(CmdPushDescriptorSetWithTemplate, CmdPushDescriptorSetWithTemplateKHR) \
	X(CmdPushDescriptorSet2, CmdPushDescriptorSet2KHR) \
	X(CmdPushDescriptorSetWithTemplate2, CmdPushDescriptorSetWithTemplate2KHR)

static PFN_vkVoidFunction VKAPI_CALL Hooked_vkGetInstanceProcAddr(VkInstance instance, const char *name)
{
	auto real = fnOrigGetInstanceProcAddr(instance, name);
	if (!real || !instance || !name)
		return real;

	if (fnOrigCreateWin32SurfaceKHR && !strcmp(name, "vkCreateWin32SurfaceKHR"))
		return (PFN_vkVoidFunction)Hooked_vkCreateWin32SurfaceKHR;
	if (fnOrigDestroySurfaceKHR && !strcmp(name, "vkDestroySurfaceKHR"))
		return (PFN_vkVoidFunction)Hooked_vkDestroySurfaceKHR;

#define X(name) INSTANCE_ENTRY(name, name)
#define INSTANCE_ENTRY(entry, func) \
	if (!strcmp(name, "vk" #entry)) \
		return instance_alias<Hooked_vk##func, &VkFuncs::func>(real, Hooked_vk##func);
	VK_DEVICE_FUNCS(X)
	VK_DEVICE_ALIASES(INSTANCE_ENTRY)
#undef INSTANCE_ENTRY
#undef X
	return real;
}

static PFN_vkVoidFunction VKAPI_CALL Hooked_vkGetDeviceProcAddr(VkDevice device, const char *name)
{
	PFN_vkVoidFunction real = fnOrigGetDeviceProcAddr(device, name);
	if (!real || !name || !device)
		return real;

	const VkDispatch *dispatch = find_dispatch(device);
	if (!dispatch)
		return real;

#define X(name) DEVICE_ENTRY(name, name)
#define DEVICE_ENTRY(entry, func) \
	if (!strcmp(name, "vk" #entry)) \
		return dispatch->next.func ? (PFN_vkVoidFunction)Hooked_vk##func : real;
	VK_DEVICE_FUNCS(X)
	VK_DEVICE_ALIASES(DEVICE_ENTRY)
#undef DEVICE_ENTRY
#undef X
	if (!strcmp(name, "vkSetLatencyMarkerNV") && dispatch->next_set_latency_marker)
		return (PFN_vkVoidFunction)Hooked_vkSetLatencyMarkerNV;
	return real;
}

#undef VK_DEVICE_ALIASES

static ExportHook loader_export_hooks[] = {
	{ { "vkCreateInstance", (void**)&fnOrigCreateInstance, (void*)Hooked_vkCreateInstance } },
	{ { "vkDestroyInstance", (void**)&fnOrigDestroyInstance, (void*)Hooked_vkDestroyInstance } },
	{ { "vkCreateWin32SurfaceKHR", (void**)&fnOrigCreateWin32SurfaceKHR, (void*)Hooked_vkCreateWin32SurfaceKHR } },
	{ { "vkDestroySurfaceKHR", (void**)&fnOrigDestroySurfaceKHR, (void*)Hooked_vkDestroySurfaceKHR } },
	{ { "vkCreateDevice", (void**)&fnOrigCreateDevice, (void*)Hooked_vkCreateDevice } },
	{ { "vkGetInstanceProcAddr", (void**)&fnOrigGetInstanceProcAddr, (void*)Hooked_vkGetInstanceProcAddr } },
	{ { "vkGetDeviceProcAddr", (void**)&fnOrigGetDeviceProcAddr, (void*)Hooked_vkGetDeviceProcAddr } },
};

static void hook_exports(HMODULE vulkan)
{
	refresh_export_hooks(vulkan, loader_export_hooks, ARRAYSIZE(loader_export_hooks), "instances and devices");
	if (device_exports_wanted)
		refresh_export_hooks(vulkan, device_export_hooks, ARRAYSIZE(device_export_hooks), "devices");
}

void VkHookExports()
{
	if (dx12_unloading)
		return;
	HMODULE vulkan = pinned_vulkan;
	if (!vulkan) {
		vulkan = PinExecutableModule(L"vulkan-1.dll");
		if (!vulkan)
			return;
		pinned_vulkan = vulkan;
	}

	if (AcquireExportHookLock()) {
		hook_exports(vulkan);
		ReleaseHookLock();
	}
}
