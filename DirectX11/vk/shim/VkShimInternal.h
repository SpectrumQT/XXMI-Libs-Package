#pragma once

#include "VkShimBridge.h"
#include "VkShimShader.h"
#include "../VkBlockSpace.h"

#include <deque>
#include <functional>
#include <list>
#include <set>

struct VkShimRuntime;
extern VkShimRuntime *vkshim;
HRESULT VkShimWaitForValue(UINT64 value);

struct VkShimBlock {
	VkDeviceMemory memory{};
	BlockSpace space{};
	uint32_t type{};
	bool image{}, dedicated{};
	ULONGLONG empty_since{};
};

struct VkShimObject {
	VkShimRuntime *owner;
	bool present_only{};
	VkShimObject();
	virtual ~VkShimObject() = default;
	virtual void destroy() = 0;
};

struct VkShimResourceState final : VkShimObject {
	UINT64 access_epoch{}, write_epoch{};
	VkBuffer buffer{};
	VkImage image{};
	VkFormat format{};
	VkImageAspectFlags aspects{};
	VkImageSubresourceRange range{};
	VkImageLayout layout{}, rest{};
	VkImageUsageFlags swapchain_usage{};
	VkShimBlock *block{};
	VkDeviceSize offset{}, size{};
	VkDeviceMemory host_memory{};
	void *mapped{};
	bool coherent{};
	std::vector<VkBufferCopy> readback_regions;

	void destroy() override;
};
struct VkShimViewState final : VkShimObject {
	VkImageView image{};
	VkFormat view_format{};
	uint32_t layers{};
	VkBufferView buffer{};
	VkDeviceSize offset{}, bytes{};
	VkImageSubresourceRange range{};
	void destroy() override;
};
struct VkShimSampler final : VkShimObject {
	VkSampler sampler{};
	void destroy() override;
};
struct VkShimDescriptorBinding {
	Dx12ShaderStage stage;
	VkDescriptorType type;
	uint32_t binding, reg;
	VkShimRegisterClass cls;
};
struct VkShimDescriptorPool {
	VkDescriptorPool pool{};
	UINT64 value{};
	uint32_t sets{};
	uint32_t used[VK_DESCRIPTOR_TYPE_STORAGE_BUFFER + 1]{};
};
struct VkShimDispatchAccess {
	// NULL for a buffer of the game, which VkShimAccess has read after what
	// earlier submissions of the queue wrote
	VkShimResourceState *resource;
	bool write;
	VkImageLayout layout;
};
struct VkShimPipelineLayout {
	struct Descriptor {
		VkDescriptorBufferInfo buffer{VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
		VkDescriptorImageInfo image{};
		VkBufferView texel{};
	};
	VkDescriptorSetLayout set_layout{};
	VkPipelineLayout layout{};
	std::vector<VkShimDescriptorBinding> bindings;
	std::vector<Descriptor> descriptors;
	std::vector<VkWriteDescriptorSet> writes;
	uint32_t counts[VK_DESCRIPTOR_TYPE_STORAGE_BUFFER + 1]{};
	bool create();
	void destroy_layout(VkShimRuntime &r);
};
struct VkShimShaderState final : VkShimObject, VkShimPipelineLayout {
	UINT64 id{};
	VkShimShaderInfo info{};
	std::vector<uint32_t> code;
	VkShaderModule module{};
	VkPipeline pipeline{};
	void destroy() override;
};

struct VkShimPage {
	VkBuffer buffer{};
	VkDeviceMemory memory{};
	BYTE *data{};
	VkDeviceSize capacity{}, used{};
	UINT64 value{};
};
struct VkShimFamily {
	VkCommandPool pool{};
	std::vector<VkCommandBuffer> free;
};
struct VkShimSubmission {
	UINT64 value;
	VkFence fence;
	VkCommandBuffer cmd;
	uint32_t family;
	VkQueue queue;
};
struct VkShimRuntime {
	VkDevice device{};
	VkPhysicalDevice physical{};
	VkShimApi api{};
	VkShimFeatures features{};
	VkPhysicalDeviceMemoryProperties memory{};
	VkPhysicalDeviceProperties props{};
	LUID luid{};
	bool has_luid{};
	std::vector<uint32_t> families;
	std::map<uint32_t, VkShimFamily> pools;
	std::vector<VkFence> fences;
	std::vector<VkShimDescriptorPool> descriptor_pools;
	VkSampler default_sampler{};
	struct VkShimGraphicsCache *graphics{};
	std::deque<VkShimSubmission> submissions;
	VkCommandBuffer cmd{};
	VkPipeline compute_pipeline{};
	UINT64 submitted{}, completed{};
	bool lost{};
	VkResult failure = VK_SUCCESS;
	std::vector<std::function<void(VkCommandBuffer)>> pending;
	std::set<VkShimResourceState*> touched;
	UINT64 access_epoch = 1;
	// The swap chain image of the present phase, and whether a command used
	// it since the phase began: touched forgets it at each submission
	VkShimResourceState *present_image{};
	bool present_image_used{};
	// The command buffer recorded since its last full barrier, which orders
	// it after earlier submissions of the queue
	VkCommandBuffer ordered{};
	std::set<VkShimObject*> live;
	std::deque<std::pair<UINT64, VkShimObject*>> retired;
	std::list<VkShimBlock> blocks;
	std::list<VkShimPage> pages;
};

bool VkShimRecord(std::function<void(VkCommandBuffer)> command);
void VkShimRetire(VkShimObject *object);
void VkShimAccess(VkCommandBuffer cmd, VkShimResourceState *resource, bool write, VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED);
bool VkShimAccessible(ShimResource *r, bool write, bool overwrite = false);
void VkShimAccess(VkCommandBuffer cmd, const std::vector<VkShimDispatchAccess> &resources);
void VkShimCopyAccess(VkCommandBuffer cmd, VkShimResourceState *from, VkShimResourceState *to);
uint32_t VkShimMemoryType(uint32_t bits, VkMemoryPropertyFlags require, VkMemoryPropertyFlags prefer);
bool VkShimHostBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage, VkMemoryPropertyFlags require, VkMemoryPropertyFlags prefer,
		VkBuffer *buffer, VkDeviceMemory *memory, void **mapped, bool *coherent);
BYTE *VkShimUpload(VkDeviceSize bytes, VkDeviceSize align, VkBuffer *buffer, VkDeviceSize *offset);
bool VkShimReadbackBuffer(ShimResource *r);
VkFormat VkShimFormat(DXGI_FORMAT format, bool depth = false);
UINT VkShimTexelBytes(DXGI_FORMAT format);

struct ShimState;
VkShaderStageFlagBits VkShimStage(Dx12ShaderStage stage);
VkDescriptorSet VkShimPrepareDescriptors(const ShimState &state, VkShimPipelineLayout &layout,
		std::vector<VkShimDispatchAccess> &accesses);
void VkShimForgetGraphics(VkShimRuntime &r);
void VkShimForgetFramebuffers(VkShimViewState *view);
void VkShimForgetGraphicsShader(VkShimShaderState *shader);

struct VkShimPresentPhase {
	const VkPresentInfoKHR &info;
	std::vector<VkPipelineStageFlags> stages;
	bool submitted{};
};

VkShimRuntime *VkShimFindRuntime(VkDevice device);
bool VkShimEnterQueue(VkQueue queue, bool present);
void VkShimLeaveQueue();
VkResult VkShimFinishPresent(VkSemaphore *signal);
extern thread_local VkShimPresentPhase *vkshim_present_phase;
