#pragma once

#include "VkShimBridge.h"
#include "VkShimShader.h"
#include "../VkBlockSpace.h"

#include <atomic>
#include <deque>
#include <functional>
#include <list>
#include <set>
#include <span>
#include <variant>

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
	unsigned owners = 1;
	UINT64 access_epoch{}, write_epoch{};
	UINT64 last_write{};
	struct BufferCopy {
		VkShimResourceState *source{};
		VkBufferCopy region{};
		bool read{};
	} copied;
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
	uint32_t used[VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC + 1]{};
};
struct VkShimUse {
	// A null resource denotes a read of a game buffer from a previous submission.
	VkShimResourceState *resource;
	bool write;
	VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};
struct VkShimPipelineLayout {
	struct Descriptor {
		VkDescriptorBufferInfo buffer{VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
		VkDescriptorImageInfo image{};
		VkBufferView texel{};
		UINT64 game_serial{};
		bool operator==(const Descriptor &other) const
		{
			return buffer.buffer == other.buffer.buffer && buffer.offset == other.buffer.offset &&
				buffer.range == other.buffer.range && image.sampler == other.image.sampler &&
				image.imageView == other.image.imageView && image.imageLayout == other.image.imageLayout &&
				texel == other.texel && game_serial == other.game_serial;
		}
	};
	VkDescriptorSetLayout set_layout{};
	VkPipelineLayout layout{};
	std::vector<VkShimDescriptorBinding> bindings;
	std::vector<Descriptor> descriptors, previous;
	UINT64 descriptor_value{};
	VkDescriptorSet last_set{};
	std::vector<VkWriteDescriptorSet> writes;
	uint32_t counts[VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC + 1]{};
	bool create();
	void destroy_layout(VkShimRuntime &r);
};
struct VkShimShaderState final : VkShimObject, VkShimPipelineLayout {
	UINT64 id{};
	VkShimShaderInfo info{};
	std::vector<VkShimUse> accesses;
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
struct VkShimBufferCopy {
	VkBuffer src, dst;
	VkBufferCopy region;
	bool discarded{};
};
struct VkShimImageUpload {
	VkBuffer src;
	VkImage dst;
	VkBufferImageCopy region;
};
struct VkShimCompute {
	VkPipeline pipeline;
	VkPipelineLayout layout;
	VkDescriptorSet set;
	UINT x, y, z;
	uint32_t offset_count, offsets[SHIM_CBV_SLOTS];
};
using VkShimDrawOrTransfer = std::function<void(const VkShimApi &, VkCommandBuffer)>;
using VkShimCommand = std::variant<std::monostate, VkShimBufferCopy, VkShimImageUpload, VkShimCompute, VkShimDrawOrTransfer>;

struct VkShimBatch {
	static constexpr size_t min_passes = 32;
	struct Pass {
		VkShimCommand command;
		size_t end;
	};
	std::vector<Pass> passes;
	std::vector<VkShimUse> uses;
};

// Only the command buffer writer accesses this state and the resource epochs.
// Batch handoff does not end a submission or discard dependencies.
struct VkShimRecorder {
	UINT64 epoch = 1, completed_epoch{};
	bool ordered{};
	VkPipeline pipeline{};
	VkDescriptorSet set{};
	std::vector<VkShimResourceState*> images;
	std::vector<VkImageMemoryBarrier> transitions;

	void record(const VkShimApi &api, VkCommandBuffer cmd, VkShimBatch &batch);
	void finish(const VkShimApi &api, VkCommandBuffer cmd);

private:
	UINT64 pass_number{}, submitted_pass{};
	uint32_t bound_offsets[SHIM_CBV_SLOTS]{};
	void plan(VkShimBatch &batch);
	void transition(VkShimResourceState &image, VkImageLayout layout);
	void synchronize(const VkShimApi &api, VkCommandBuffer cmd, bool memory);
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
	std::vector<std::pair<VkSemaphore, uint64_t>> render_signals;
	VkSemaphore timeline{};
	VkCommandBuffer cmd{};
	UINT64 submitted{}, completed{};
	bool lost{};
	VkResult failure = VK_SUCCESS;
	VkShimBatch pending, recording[2];
	VkShimRecorder recorder;
	PTP_WORK worker{};
	std::atomic<unsigned> queued{};
	unsigned producer{}, consumer{};
	size_t pass_count{}, batch_size = VkShimBatch::min_passes;
	VkShimResourceState *present_image{};
	bool present_image_used{};
	std::set<VkShimObject*> live;
	std::deque<std::pair<UINT64, VkShimObject*>> retired;
	std::list<VkShimBlock> blocks;
	std::list<VkShimPage> pages;
};

bool VkShimEnqueue(std::span<const VkShimUse> uses, VkShimCommand command);
inline bool VkShimEnqueue(std::initializer_list<VkShimUse> uses, VkShimCommand command)
{
	return VkShimEnqueue(std::span(uses), std::move(command));
}
void VkShimRetire(VkShimObject *object);
bool VkShimAccessible(ShimResource *r, bool write, bool overwrite = false);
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
		std::vector<VkShimUse> &accesses, std::span<uint32_t> offsets = {});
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
