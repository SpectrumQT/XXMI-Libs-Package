#pragma once
#include <stop_token>

#include <atomic>
#include <functional>
#include <string>

#include "VkCommon.h"

// Mods for a Vulkan game detected with extended_rendering enabled.
//
// The engine only knows D3D11, and there is no Vulkan version of what gives
// it a D3D11 device to work with. What there is is the D3D12 one (dx12/): a
// driver that presents Vulkan through a DXGI swap chain creates a D3D12
// device and queue in the process for it, which get the shim like those of a
// D3D12 game do. That engine is the one used here. Its frame is the swap
// chain's, and a draw of the game is shown to it the way dx12/DrawPath shows
// one of a D3D12 game: as a scope in which the shim context answers for what
// the game has bound, here from what was recorded to the Vulkan command
// buffer.
//
// What the engine can do from there so far:
//
//   - ShaderOverride and ShaderRegex sections run for the shaders of the
//     draw. A shader's hash is that of its SPIR-V, and a ShaderRegex section
//     can only match by stage: one without a pattern has all the shaders of
//     the stages of its shader_model.
//   - checktextureoverride = ib finds the sections of a game that keeps its
//     meshes in shared buffers (track_region_hashes): the hash is of the
//     indices drawn, read from the memory behind the buffer, which the game
//     has to have mapped.
//   - handling = skip
//   - A mod draws with vertex and index buffers of its own, as long as their
//     contents came from the CPU (a file, or data in the ini): they are
//     copied to buffers of the game's device, and the draw is recorded to the
//     game's command buffer with everything else as the game has it. The
//     pipeline is the game's, or one made of what that was created from
//     where the vertex buffers of the mod have other strides or another
//     layout (ElementFormat). For that the shader modules, render passes and
//     pipeline layouts the game destroys are kept.
//
//   - The constant buffers of the game's shaders, for a mod to read: cbN of
//     a stage is the Nth uniform block its shader declares, and holds what
//     the draw has there, which the game has to have in mapped memory.
//     vs->cb_size(N) and the like answer by the same numbering. A storage
//     buffer the shader only reads is at a t register the same way, counted
//     along with its textures.
//   - What a mod sets in place of such a buffer for the stages before the
//     pixel shader goes with its draw: constants, or a buffer a compute
//     shader of the mod wrote on the D3D12 device, as a mod that puts a
//     skeleton together does. The contents are brought to a buffer of the
//     game's device, and the draw gets a descriptor set that is the game's
//     but for that buffer.
//
//   - A texture a mod sets for the pixel shader goes with its draw the same
//     way: as an image of the game's device, filled once with what the
//     engine loaded on the D3D12 device.
//
//   - Single-subpass framebuffers expose attachment metadata to command
//     lists. These views have no backing on the shim device and cannot be
//     used to sample or modify game attachments.
//
//   - The ShaderRegex sections that tell shaders apart by their declarations
//     are matched against those of the SPIR-V shader, written out as the
//     D3D11 disassembler would.
//
//   - A texture of the game is shown to the engine by the hash its D3D11
//     texture would have, worked out from what the game fills the image
//     with, so a TextureOverride section finds it. Its contents are not: a
//     mod cannot read it or bind it elsewhere.
//
// Not yet: shaders of its own for a draw to the targets of the game, the
// game's vertex buffers, indirect draws, dispatches. Draws with shader objects
// (VK_EXT_shader_object) or descriptor buffers (VK_EXT_descriptor_buffer)
// are not shown to the engine, nor are sets of push descriptors a mod could
// set a buffer or texture in. A pipeline linked from graphics pipeline
// libraries has the shaders of its libraries, but no variants with other
// vertex bindings.

// Set once a device has been taken on, for the hooks to tell whether to
// report here
extern std::atomic<bool> vk_mods_active;

// The functions of a device as they are past the hooks, for what is made and
// recorded here
struct VkModsApi {
	PFN_vkGetDeviceProcAddr GetDeviceProcAddr;
	PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
	PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
	PFN_vkAllocateMemory AllocateMemory;
	PFN_vkFreeMemory FreeMemory;
	PFN_vkMapMemory MapMemory;
	PFN_vkUnmapMemory UnmapMemory;
	PFN_vkCreateBuffer CreateBuffer;
	PFN_vkDestroyBuffer DestroyBuffer;
	PFN_vkBindBufferMemory BindBufferMemory;
	PFN_vkCreateGraphicsPipelines CreateGraphicsPipelines;
	PFN_vkCreateComputePipelines CreateComputePipelines;
	PFN_vkDestroyPipeline DestroyPipeline;
	PFN_vkCmdBindPipeline CmdBindPipeline;
	PFN_vkCmdSetBlendConstants CmdSetBlendConstants;
	PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties;
	PFN_vkCmdBindVertexBuffers CmdBindVertexBuffers;
	PFN_vkCmdBindIndexBuffer CmdBindIndexBuffer;
	PFN_vkCreateDescriptorPool CreateDescriptorPool;
	PFN_vkDestroyDescriptorPool DestroyDescriptorPool;
	PFN_vkAllocateDescriptorSets AllocateDescriptorSets;
	PFN_vkUpdateDescriptorSets UpdateDescriptorSets;
	PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets;
	PFN_vkCreateImage CreateImage;
	PFN_vkDestroyImage DestroyImage;
	PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
	PFN_vkBindImageMemory BindImageMemory;
	PFN_vkCreateImageView CreateImageView;
	PFN_vkDestroyImageView DestroyImageView;
	PFN_vkCreateBufferView CreateBufferView;
	PFN_vkDestroyBufferView DestroyBufferView;
	PFN_vkCreateCommandPool CreateCommandPool;
	PFN_vkDestroyCommandPool DestroyCommandPool;
	PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
	PFN_vkFreeCommandBuffers FreeCommandBuffers;
	PFN_vkBeginCommandBuffer BeginCommandBuffer;
	PFN_vkEndCommandBuffer EndCommandBuffer;
	PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
	PFN_vkCreateRenderPass CreateRenderPass;
	PFN_vkDestroyRenderPass DestroyRenderPass;
	PFN_vkCmdBeginRenderPass CmdBeginRenderPass;
	PFN_vkCmdEndRenderPass CmdEndRenderPass;
	PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage;
	PFN_vkCmdCopyBuffer CmdCopyBuffer;
	PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer;
	PFN_vkWaitForFences WaitForFences;
	PFN_vkCmdFillBuffer CmdFillBuffer;
	PFN_vkQueueSubmit QueueSubmit;
	PFN_vkCreateSemaphore CreateSemaphore;
	PFN_vkDestroySemaphore DestroySemaphore;
	PFN_vkCmdDraw CmdDraw;
	PFN_vkCmdDrawIndexed CmdDrawIndexed;
	PFN_vkCreateFence CreateFence;
	PFN_vkDestroyFence DestroyFence;
	PFN_vkGetFenceStatus GetFenceStatus;
	PFN_vkResetFences ResetFences;
	PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
	PFN_vkCreateShaderModule CreateShaderModule;
	PFN_vkDestroyShaderModule DestroyShaderModule;
	PFN_vkCreatePipelineLayout CreatePipelineLayout;
	PFN_vkDestroyPipelineLayout DestroyPipelineLayout;
	PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout;
	PFN_vkDestroyDescriptorSetLayout DestroyDescriptorSetLayout;
	PFN_vkCreateSampler CreateSampler;
	PFN_vkDestroySampler DestroySampler;
};

// handle_properties is NULL for a device without VK_KHR_external_memory_win32,
// which then shares no memory with the D3D12 device, and import_semaphore for
// one without VK_KHR_external_semaphore_win32, which cannot wait for it
void VkModsDevice(VkDevice device, VkPhysicalDevice physical_device, const VkModsApi *api, bool fragment_stores, bool independent_blend,
		PFN_vkGetMemoryWin32HandlePropertiesKHR handle_properties, PFN_vkImportSemaphoreWin32HandleKHR import_semaphore);
void VkModsForgetDevice(VkDevice device);
// Held shared by the thread that makes the pipelines of patched shaders while
// it makes one of a recipe, for the game not to destroy what that has
inline SRWLOCK vk_variant_build_lock = SRWLOCK_INIT;
// The device was made with the nullDescriptor of VK_EXT_robustness2: a texture
// a patched shader is given and the mod has not set can be none
void VkModsNullDescriptor(VkDevice device);
// A queue the game got, and the family it is of
void VkModsImageCreated(VkImage image, const VkImageCreateInfo *info);
void VkModsForgetImage(VkImage image);
void VkModsImageView(VkImageView view, const VkImageViewCreateInfo *info);
void VkModsForgetImageView(VkImageView view);
void VkModsCopyBufferToImage(VkBuffer src, VkImage dst, uint32_t count, const VkBufferImageCopy *regions);
void VkModsCopyImage(VkImage src, VkImage dst, uint32_t count, const VkImageCopy *regions);
void VkModsQueue(VkDevice device, VkQueue queue, uint32_t family);

void VkModsShaderModule(VkShaderModule module, const VkShaderModuleCreateInfo *info);
void VkModsForgetShaderModule(VkShaderModule module);
// What a shader would declare were it a D3D11 one, as the Pattern subsections
// of ShaderRegex sections see it
std::string VkShaderDeclarations(const uint32_t *code, size_t bytes);
void VkModsGraphicsPipeline(VkPipeline pipeline, const VkGraphicsPipelineCreateInfo *info);
uint32_t VkObserveExistingShaders(std::stop_token stop);
void VkModsComputePipeline(VkPipeline pipeline, const VkComputePipelineCreateInfo *info);
void VkModsForgetPipeline(VkPipeline pipeline);
// What a pipeline layout is made of, for one with a set of ours after the
// game's for the shaders the ShaderRegex sections patch
void VkModsPipelineLayout(VkPipelineLayout layout, const VkPipelineLayoutCreateInfo *info);
void VkModsForgetPipelineLayout(VkPipelineLayout layout);
// Stops modifying pipelines whose custom-allocated creation inputs are gone.
void VkModsRetirePipelineObject(VkObjectType type, uint64_t handle);

void VkModsBufferCreated(VkBuffer buffer, const VkBufferCreateInfo *info);
void VkModsBufferBound(VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset);
void VkModsForgetBuffer(VkBuffer buffer);
// The game writing a buffer on the GPU, which is how it fills its meshes when
// it does not have their memory mapped. Noted with the command buffer, and
// known once it is submitted: VkModsIndexWritesSubmitting for each command
// buffer of a submission before it is handed to the queue, then
// VkModsIndexWritesSubmitted with whether the queue took it.
void VkModsCopyBuffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst, uint32_t count, const VkBufferCopy *regions);
void VkModsUpdateBuffer(VkCommandBuffer cmd, VkBuffer dst, VkDeviceSize offset, VkDeviceSize bytes, const void *data);
void VkModsFillBuffer(VkCommandBuffer cmd, VkBuffer dst, VkDeviceSize offset, VkDeviceSize bytes);
void VkModsIndexWritesSubmitting(VkCommandBuffer cmd);
void VkModsIndexWritesSubmitted(bool taken);
void VkModsMemoryAllocated(VkDevice device, VkDeviceMemory memory, const VkMemoryAllocateInfo *info);
void VkModsMemoryMapped(VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, void *data);
void VkModsMemoryUnmapped(VkDeviceMemory memory);
void VkModsMemoryFreed(VkDeviceMemory memory);
// Held exclusively by the hooks around the game's map, unmap and free of the
// memory, and here while it is mapped to read what the game let go of
SRWLOCK* VkModsMapLock(VkDeviceMemory memory);

void VkModsBeginCommands(VkCommandBuffer cmd);
void VkModsFramebuffer(VkDevice device, VkFramebuffer framebuffer, const VkFramebufferCreateInfo *info);
void VkModsRenderPass(VkDevice device, VkRenderPass pass, const VkRenderPassCreateInfo &info);
void VkModsForgetRenderPass(VkDevice device, VkRenderPass pass);
void VkModsBeginPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo &info, VkSubpassContents contents);
void VkModsEndPass(VkCommandBuffer cmd);
void VkModsDisablePassRestart(VkCommandBuffer cmd);
void VkModsExecuteCommands(VkCommandBuffer cmd, uint32_t count, const VkCommandBuffer *cmds);
void VkModsBindPipeline(VkCommandBuffer cmd, VkPipelineBindPoint bind_point, VkPipeline pipeline);
void VkModsSetBlendConstants(VkCommandBuffer cmd, const float constants[4]);
bool VkDispatchWanted();
bool VkModsDispatch(VkCommandBuffer cmd, UINT x, UINT y, UINT z, bool indirect, const std::function<void()> &issue);
void VkCaptureDispatch(VkCommandBuffer cmd, UINT x, UINT y, UINT z, bool indirect);
void VkModsBindVertexBuffers(VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkBuffer *buffers, const VkDeviceSize *offsets);
void VkModsBindIndexBuffer(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset, VkIndexType type);
void VkModsSetLayout(VkDescriptorSetLayout layout, const VkDescriptorSetLayoutCreateInfo *info);
// The game destroyed a layout, which is kept: see Hooked_vkDestroyDescriptorSetLayout
void VkModsSetLayoutKept();
void VkModsForgetSetLayout(VkDescriptorSetLayout layout);
void VkModsSetsAllocated(VkDevice device, const VkDescriptorSetAllocateInfo *info, const VkDescriptorSet *sets);
void VkModsFreeDescriptorSets(VkDevice device, VkDescriptorPool pool, uint32_t count, const VkDescriptorSet *sets);
void VkModsDescriptorPoolReset(VkDevice device, VkDescriptorPool pool);
void VkModsForgetDescriptorPool(VkDevice device, VkDescriptorPool pool);
void VkModsSetsUpdated(uint32_t write_count, const VkWriteDescriptorSet *writes, uint32_t copy_count, const VkCopyDescriptorSet *copies);
void VkModsUpdateTemplate(VkDevice device, VkDescriptorUpdateTemplate update_template, const VkDescriptorUpdateTemplateCreateInfo *info);
void VkModsForgetDescriptorTemplate(VkDevice device, VkDescriptorUpdateTemplate update_template);
void VkModsSetUpdatedWithTemplate(VkDescriptorSet set, VkDescriptorUpdateTemplate update_template, const void *data);
void VkModsBindDescriptorSets(VkCommandBuffer cmd, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first,
		uint32_t count, const VkDescriptorSet *sets, uint32_t dynamic_count, const uint32_t *dynamic_offsets);
// The stages whose bindings by stage flags (VK_KHR_maintenance6) are those of
// the graphics bind point
const VkShaderStageFlags VK_MODS_GRAPHICS_STAGES = VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_TASK_BIT_EXT
	| VK_SHADER_STAGE_MESH_BIT_EXT;
// Push descriptors for the graphics bind point at the set number
void VkModsPushDescriptors(VkCommandBuffer cmd, VkPipelineLayout layout, uint32_t set);
void VkModsPushDescriptorsWithTemplate(VkCommandBuffer cmd, VkDescriptorUpdateTemplate update_template, VkPipelineLayout layout,
		uint32_t set);
void VkModsBindShaders(VkCommandBuffer cmd, uint32_t count, const VkShaderStageFlagBits *stages);

// Before command buffers are handed to a queue: what their draws read of the
// mods has to be where they read it by then. The caller is the one using the
// queue, as the game is by calling.
//
// One who can have the command buffers wait for a fence of the D3D12 device
// asks with a value: what is returned then is a semaphore that is such a
// fence, if what the draws read is there once the fence has reached the value
// and not before. Nothing is waited for here in that case.
//
// shown is whether any of the command buffers has draws the engine was shown,
// see VkModsCommandsShown: no other submission is one to wait. needed is the
// highest shim_fence VkModsCommandsShown gave for them.
VkSemaphore VkModsBeforeSubmit(VkQueue queue, UINT64 *value, bool shown, UINT64 needed);

// Draws recorded to the command buffer that VkModsDraw does not see: the
// indirect ones, at most as many as the call may make
void VkModsRecordDraws(VkCommandBuffer cmd, unsigned draws, bool indexed);
// How many draws of the command buffer the engine was shown. render_draws is
// given all draws recorded to it, shim_fence the highest required native
// submission or D3D12 copy fence.
unsigned VkModsCommandsShown(VkCommandBuffer cmd, unsigned &render_draws, UINT64 &shim_fence);
// After a submission with draws was handed to the queue: draws is all of
// them, signals whether it signals a semaphore, shown whether the engine was
// shown any. The game's frames, which the engine counts by, are told from
// these. True if it counted a frame.
bool VkModsFrameSubmitted(VkQueue queue, unsigned draws, bool signals, bool shown);
// After the queue took the command buffers, those with draws the engine was
// shown among them: they are followed to when the GPU is done with them
void VkModsSubmitted(VkQueue queue, const VkCommandBuffer *cmds, size_t count);

// True if the draw was dealt with, which includes making it with whichever of
// the two functions it is for: the caller then has nothing left to do
bool VkModsDraw(VkCommandBuffer cmd, bool indexed, uint32_t count, uint32_t instances, uint32_t first,
		int32_t vertex_offset, uint32_t first_instance, PFN_vkCmdDraw draw, PFN_vkCmdDrawIndexed draw_indexed);

void VkModsPresent(VkQueue queue);
VkFramebuffer VkModsLastFramebuffer(VkCommandBuffer cmd);
VkResult VkModsSignalOverlay(VkQueue queue, VkFramebuffer framebuffer, const VkPresentInfoKHR &present, VkSemaphore *signal);
// vkSetLatencyMarkerNV with VK_LATENCY_MARKER_PRESENT_START_NV
void VkModsLatencyMarker(VkDevice device, uint64_t present_id);

// With vk_dump_hashes the device is created with VK_EXT_device_fault and
// VK_NV_device_diagnostic_checkpoints where the driver has them, for
// VkModsDeviceLost to say where the GPU was. Either function may be NULL.
void VkModsDiagnostics(VkDevice device, PFN_vkGetDeviceFaultInfoEXT fault_info, PFN_vkCmdSetCheckpointNV set_checkpoint,
		PFN_vkGetQueueCheckpointDataNV checkpoint_data);
void VkModsCommandsBegun(VkCommandBuffer cmd);
// The game enabled VK_EXT_memory_budget, which shared buffers are kept within
void VkModsMemoryBudget(VkDevice device);
bool VkModsLocalMemory(UINT64 *usage, UINT64 *limit);
struct ShimResource;
// With the shim lock held, returns the creation serial of the game buffer
// published this frame, or zero if its range cannot be bound for this usage.
UINT64 VkModsGameBuffer(ShimResource *resource, VkBufferUsageFlags usage, VkBuffer *buffer, VkDeviceSize *offset, VkDeviceSize *bytes);
// With VK_EXT_device_address_binding_report, which the instance is given
// VK_EXT_debug_utils for: GPU addresses bound to an object or let go of, for
// VkModsDeviceLost to say what was at the address of a fault. From any thread.
void VkModsAddressBinding(bool bound, UINT64 base, UINT64 size, VkObjectType type, UINT64 handle);
// A call on the queue returned VK_ERROR_DEVICE_LOST. The game may well go on
// recording and submitting, which nothing of the mods is part of from then on.
void VkModsDeviceLost(VkQueue queue);
