#pragma once

#include "../VkCommon.h"
#include "../../dx12/ShimObjects.h"

struct VkShimApi {
	PFN_vkAllocateMemory AllocateMemory;
	PFN_vkFreeMemory FreeMemory;
	PFN_vkMapMemory MapMemory;
	PFN_vkUnmapMemory UnmapMemory;
	PFN_vkFlushMappedMemoryRanges FlushMappedMemoryRanges;
	PFN_vkInvalidateMappedMemoryRanges InvalidateMappedMemoryRanges;
	PFN_vkCreateBuffer CreateBuffer;
	PFN_vkDestroyBuffer DestroyBuffer;
	PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
	PFN_vkBindBufferMemory BindBufferMemory;
	PFN_vkCreateImage CreateImage;
	PFN_vkDestroyImage DestroyImage;
	PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
	PFN_vkBindImageMemory BindImageMemory;
	PFN_vkCreateImageView CreateImageView;
	PFN_vkDestroyImageView DestroyImageView;
	PFN_vkCreateBufferView CreateBufferView;
	PFN_vkDestroyBufferView DestroyBufferView;
	PFN_vkCreateSampler CreateSampler;
	PFN_vkDestroySampler DestroySampler;
	PFN_vkCreateCommandPool CreateCommandPool;
	PFN_vkDestroyCommandPool DestroyCommandPool;
	PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
	PFN_vkFreeCommandBuffers FreeCommandBuffers;
	PFN_vkBeginCommandBuffer BeginCommandBuffer;
	PFN_vkEndCommandBuffer EndCommandBuffer;
	PFN_vkResetCommandBuffer ResetCommandBuffer;
	PFN_vkCmdCopyBuffer CmdCopyBuffer;
	PFN_vkCmdCopyImage CmdCopyImage;
	PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage;
	PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer;
	PFN_vkCmdFillBuffer CmdFillBuffer;
	PFN_vkCmdUpdateBuffer CmdUpdateBuffer;
	PFN_vkCmdClearColorImage CmdClearColorImage;
	PFN_vkCmdClearDepthStencilImage CmdClearDepthStencilImage;
	PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
	PFN_vkCreateFence CreateFence;
	PFN_vkDestroyFence DestroyFence;
	PFN_vkGetFenceStatus GetFenceStatus;
	PFN_vkResetFences ResetFences;
	PFN_vkWaitForFences WaitForFences;
	PFN_vkQueueSubmit QueueSubmit;
	PFN_vkCreateSemaphore CreateSemaphore;
	PFN_vkDestroySemaphore DestroySemaphore;
	PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR;
	PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR GetPhysicalDeviceSurfaceCapabilitiesKHR;
	PFN_vkDeviceWaitIdle DeviceWaitIdle;
	PFN_vkCreateShaderModule CreateShaderModule;
	PFN_vkDestroyShaderModule DestroyShaderModule;
	PFN_vkCreateGraphicsPipelines CreateGraphicsPipelines;
	PFN_vkCreateRenderPass CreateRenderPass;
	PFN_vkDestroyRenderPass DestroyRenderPass;
	PFN_vkCreateFramebuffer CreateFramebuffer;
	PFN_vkDestroyFramebuffer DestroyFramebuffer;
	PFN_vkCmdBeginRenderPass CmdBeginRenderPass;
	PFN_vkCmdEndRenderPass CmdEndRenderPass;
	PFN_vkCmdSetViewport CmdSetViewport;
	PFN_vkCmdSetScissor CmdSetScissor;
	PFN_vkCmdSetBlendConstants CmdSetBlendConstants;
	PFN_vkCmdSetStencilReference CmdSetStencilReference;
	PFN_vkCmdBindIndexBuffer CmdBindIndexBuffer;
	PFN_vkCmdBindVertexBuffers CmdBindVertexBuffers;
	PFN_vkCmdDraw CmdDraw;
	PFN_vkCmdDrawIndexed CmdDrawIndexed;
	PFN_vkCreateComputePipelines CreateComputePipelines;
	PFN_vkDestroyPipeline DestroyPipeline;
	PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout;
	PFN_vkDestroyDescriptorSetLayout DestroyDescriptorSetLayout;
	PFN_vkCreatePipelineLayout CreatePipelineLayout;
	PFN_vkDestroyPipelineLayout DestroyPipelineLayout;
	PFN_vkCreateDescriptorPool CreateDescriptorPool;
	PFN_vkDestroyDescriptorPool DestroyDescriptorPool;
	PFN_vkResetDescriptorPool ResetDescriptorPool;
	PFN_vkAllocateDescriptorSets AllocateDescriptorSets;
	PFN_vkUpdateDescriptorSets UpdateDescriptorSets;
	PFN_vkCmdBindPipeline CmdBindPipeline;
	PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets;
	PFN_vkCmdDispatch CmdDispatch;
	PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties;
	PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
	PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties;
	PFN_vkGetPhysicalDeviceImageFormatProperties GetPhysicalDeviceImageFormatProperties;
	PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
	PFN_vkGetPhysicalDeviceFeatures GetPhysicalDeviceFeatures;
	PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2;
};

struct VkShimFeatures {
	uint32_t api_version;
	bool geometry, independent_blend, depth_clamp, non_solid, fragment_stores, bias_clamp, multi_viewport, draw_parameters, dual_source;
	bool scalar_layout, storage_read, storage_write, null_descriptor, anisotropy, cube_array, mirror_clamp, timeline;
};

void VkShimDevice(VkDevice device, VkPhysicalDevice physical, const VkShimApi *api, const VkShimFeatures &features);
void VkShimForgetDevice(VkDevice device);
void VkShimQueue(VkDevice device, VkQueue queue, uint32_t family);
UINT64 VkShimDrawValue();
void VkShimBeforeSubmit(VkQueue queue, UINT64 needed);
template<class Submit> void VkShimTrackSignals(VkQueue queue, uint32_t count, const Submit *submits);
VkResult VkShimPresent(VkQueue queue, const VkPresentInfoKHR *info, PFN_vkQueuePresentKHR next);
void VkShimSurfaceWindow(VkSurfaceKHR surface, HWND window);
HWND VkShimPresentWindow();
VkResult VkShimCreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR *info,
		const VkAllocationCallbacks *allocator, VkSwapchainKHR *out, PFN_vkCreateSwapchainKHR next);
void VkShimSwapchainImages(VkDevice device, VkSwapchainKHR chain, uint32_t count, const VkImage *images);
void VkShimDestroySwapchain(VkDevice device, VkSwapchainKHR chain);
// The game's draws, counted as their command buffers are submitted, tell the
// presents of its frames from those frame generation adds
void VkShimSubmitDraws(unsigned draws, bool signals_or_shown);
void VkShimLatencyMarker(uint64_t present_id);
bool VkShimDeviceActive();
// Of the device the shim runs on; false if the driver does not give one
bool VkShimAdapterLuid(LUID *luid);
UINT64 VkShimPendingValue();
bool VkShimValueReached(UINT64 value);
void VkShimSubmit();
HRESULT VkShimSubmitAndWait(bool wait_indefinitely = false);
HRESULT VkShimDeviceStatus();

HRESULT VkShimCreateResource(ShimResource *r, const D3D12_RESOURCE_DESC &desc, UINT misc, bool prefer_mapped = false);
HRESULT VkShimCreateView(ShimView *v);
HRESULT VkShimCreateSampler(ShimSamplerState *s);
void VkShimDestroyResource(ShimResource *r);
void VkShimDestroyView(ShimView *v);
void VkShimDestroySampler(ShimSamplerState *s);
struct VkShimShaderInfo;
struct ShimState;
bool VkShimAttachShader(ShimShader *shader, const std::vector<uint32_t> &code, const VkShimShaderInfo &info);
VkPipelineColorBlendAttachmentState VkShimBlendAttachment(const D3D11_RENDER_TARGET_BLEND_DESC &desc);
bool VkShimDraw(const ShimState &state, bool indexed, UINT count, UINT instances, UINT first, INT base, UINT first_instance);
bool VkShimDispatch(const ShimState &state, ShimShader *shader, UINT x, UINT y, UINT z);
void VkShimDestroyShader(ShimShader *s);
void VkShimForgetInputLayout(UINT64 id);
HRESULT VkShimFormatSupport(DXGI_FORMAT format, UINT *support);
void VkShimFootprint(ShimResource *r, UINT subresource, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layout,
		UINT *rows, UINT64 *row_bytes, UINT64 *bytes);
class FileContents;
bool VkShimUploadFile(ShimResource *resource, const FileContents &file, size_t offset, size_t bytes);
bool VkShimWriteBuffer(ShimResource *r, UINT64 offset, const void *data, UINT64 bytes);
bool VkShimWriteImage(ShimResource *r, UINT index, const void *data, UINT pitch, UINT slice, const D3D11_BOX *box = nullptr);
bool VkShimCopyBuffer(ShimResource *dst, UINT64 offset, ShimResource *src, UINT64 first, UINT64 bytes);
bool VkShimRetainBuffer(ShimResource *dst, VkBuffer src, VkDeviceSize offset);
VkShimResourceState *VkShimAcquireFileBuffer(VkDevice device, ShimResource *resource, VkBuffer *buffer);
VkShimResourceState *VkShimAcquireFileImage(VkDevice device, ShimResource *resource, VkFormat format, VkImageView *view);
void VkShimReleaseResource(VkShimResourceState *state);
void VkShimCopyTexture(ShimResource *dst, ShimResource *src);
void VkShimCopyImage(ShimResource *dst, UINT index, UINT x, UINT y, UINT z, ShimResource *src, UINT first, const D3D11_BOX *box);
HRESULT VkShimFetchReadback(ShimResource *r, UINT bytes, bool wait);
// Into a buffer or image of the game's device that is not the shim's, in
// submission order with the shim's own commands. The image goes from
// SHADER_READ_ONLY_OPTIMAL (UNDEFINED unless filled) back to it.
bool VkShimCopyOut(ShimResource *src, UINT64 offset, UINT64 bytes, VkBuffer dst, VkDeviceSize at);
bool VkShimCopyImageOut(ShimResource *src, VkImage dst, bool filled);
void VkShimClearColor(ShimView *v, const void *values, bool integer);
void VkShimClearDepth(ShimView *v, UINT flags, float depth, UINT8 stencil);
