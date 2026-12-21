#include "VkTextureDHash.h"
#include "VkPipelineCache.h"
#include "../TextureDHash.h"
#include "../dx12/ShimObjects.h"

#include <algorithm>
#include <bit>
#include <vector>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include "DHash64Spv.h"

struct TexelBlock {
	unsigned width, height;

	DHashRect blocks(DHashRect rect) const {
		return {rect.left / width, rect.top / height,
			rect.right / width + (rect.right % width != 0), rect.bottom / height + (rect.bottom % height != 0)};
	}
};

static TexelBlock texel_block(VkFormat format)
{
	if (format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && format <= VK_FORMAT_EAC_R11G11_SNORM_BLOCK)
		return {4, 4};
	if (format >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && format <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) {
		static constexpr TexelBlock astc[] = {{4,4}, {5,4}, {5,5}, {6,5}, {6,6}, {8,5}, {8,6},
			{8,8}, {10,5}, {10,6}, {10,8}, {10,10}, {12,10}, {12,12}};
		return astc[(format - VK_FORMAT_ASTC_4x4_UNORM_BLOCK) / 2];
	}
	if (format >= VK_FORMAT_R4G4_UNORM_PACK8 && format <= VK_FORMAT_E5B9G9R9_UFLOAT_PACK32)
		return {1, 1};
	return {};
}

struct QueueWrites {
	VkQueue queue;
	std::array<uint64_t, 16> versions{};
};

struct HashImage {
	DHashMipHistory mips;
	uint32_t width, height, levels;
	VkImageTiling tiling;
	TexelBlock block;
	std::vector<QueueWrites> writers;
	std::array<uint64_t, 16> unordered_through{};

	DHashRect mip_blocks(unsigned mip) const {
		return block.blocks(DHashMipHistory::bounds(width, height, mip));
	}
};

struct VkDHashView {
	std::shared_ptr<HashImage> image;
	VkImageView handle{};
	VkImageSubresourceRange range{};
	DXGI_FORMAT format{};
	Microsoft::WRL::ComPtr<ShimShaderResourceView> published;
	unsigned completed_mip = 0;
	uint64_t requested = 0, completed = 0, completed_upload = 0, value = 0;
};

namespace {
struct Use {
	std::weak_ptr<VkDHashView> view;
	VkDescriptorSet set;
	unsigned binding, preferred;
	bool rehash;
};
struct ImageWrite {
	std::weak_ptr<HashImage> image, source;
	unsigned mip, source_mip;
	DHashRect dst, src;
	bool copy;
	uint64_t version = 0, previous_writer = 0;
};
using Histories = std::unordered_map<HashImage*, DHashMipHistory>;

static std::unordered_map<VkQueue, uint64_t> completed_writes;

static bool has_foreign_writer(const HashImage &image, unsigned mip, VkQueue queue)
{
	if (mip >= 16) return true;
	for (const auto &writer : image.writers)
		if (writer.queue != queue && writer.versions[mip] > completed_writes[writer.queue])
			return true;
	return false;
}

static void apply(const ImageWrite &write, Histories *projected, uint64_t version, VkQueue queue = VK_NULL_HANDLE)
{
	auto image = write.image.lock();
	if (!image) return;
	auto &mips = projected ? projected->try_emplace(image.get(), image->mips).first->second : image->mips;
	auto source = write.source.lock();
	const DHashMipHistory *src = source ? &source->mips : nullptr;
	if (projected && source) {
		auto it = projected->find(source.get());
		if (it != projected->end()) src = &it->second;
	}
	auto extent = image->mip_blocks(write.mip);
	if (queue && image->unordered_through[write.mip] >= version) {
		mips.update(write.mip, extent, extent, image->unordered_through[write.mip], nullptr, 0, &extent);
		return;
	}
	if (queue && source && has_foreign_writer(*source, write.source_mip, queue))
		src = nullptr;
	mips.update(write.mip, extent, write.dst, version, src, write.source_mip, write.copy ? &write.src : nullptr);
}

struct Commands {
	std::unordered_map<HashImage*, uint32_t> touched;
	std::vector<ImageWrite> writes;
	std::unordered_map<VkDHashView*, Use> uses;

	static uint32_t mip_mask(unsigned first, unsigned count) {
		if (first >= 16) return 0;
		return ((1u << (std::min)(16u - first, count)) - 1) << first;
	}
	void invalidate(HashImage *image, uint32_t mask) {
		touched[image] |= mask;
		for (auto it = uses.begin(); it != uses.end();) {
			auto view = it->second.view.lock();
			if (!view || (view->image.get() == image && (mask & mip_mask(view->range.baseMipLevel, view->range.levelCount))))
				it = uses.erase(it);
			else
				++it;
		}
	}
	void merge(const Commands &other) {
		for (auto [key, mask] : other.touched)
			invalidate(key, mask);
		writes.insert(writes.end(), other.writes.begin(), other.writes.end());
		for (const auto &[key, use] : other.uses)
			uses[key] = use;
	}
};

struct Job {
	std::shared_ptr<VkDHashView> view;
	uint64_t generation;
	uint32_t lod;
	VkImageLayout layout;
	uint64_t upload_version;
};
struct Batch {
	std::vector<Job> jobs;
	VkFence fence{};
	VkQueue retry_fence_on{}, writer_queue{};
	uint64_t last_write = 0;
	VkCommandPool pool{};
	VkCommandBuffer cmd{};
	VkDescriptorPool descriptors{};
	VkBuffer buffer{};
	VkDeviceMemory memory{};
	void *mapped{};
	VkDeviceSize stride{};
};
struct Submission {
	std::vector<ImageWrite> writes;
	Histories projected;

	void project(const Commands &batch, VkQueue queue);
	std::vector<std::unique_ptr<Batch>> batches;
};
// Not a namespace-scope thread_local: those are constructed on the loading
// thread before DllMain, and when DllMain rejects a process we were injected
// into, their destructors run after the CRT heap is gone and crash the process.
Submission &submitting()
{
	static thread_local Submission submission;
	return submission;
}
std::mutex dhash_mutex;
VkDevice device;
VkPhysicalDevice physical_device;
PFN_vkGetPhysicalDeviceFormatProperties get_format_properties;
std::unordered_map<VkFormat, VkFormatProperties> formats;
VkModsApi api;
PFN_vkCreateComputePipelines create_compute;
PFN_vkCmdDispatch dispatch;
PFN_vkCmdPushConstants push;
VkPhysicalDeviceMemoryProperties memory;
std::vector<VkQueueFamilyProperties> families;
std::unordered_map<VkQueue, uint32_t> queues;
std::unordered_map<VkImage, std::shared_ptr<HashImage>> images;
std::unordered_map<VkImageView, std::shared_ptr<VkDHashView>> views;
std::unordered_map<VkCommandBuffer, Commands> recordings;
std::unordered_map<VkCommandPool, std::unordered_set<VkCommandBuffer>> pooled_commands;
std::vector<std::unique_ptr<Batch>> inflight;
VkDescriptorSetLayout layout;
VkPipelineLayout pipeline_layout;
VkPipeline pipeline;
VkSampler sampler;
VkDeviceSize alignment;
bool tried_pipeline;
uint64_t next_generation;

void Submission::project(const Commands &batch, VkQueue queue)
{
	for (const auto &change : batch.writes) {
		auto &write = writes.emplace_back(change);
		write.version = ++next_generation;
		auto image = write.image.lock();
		if (!image) continue;
		if (has_foreign_writer(*image, write.mip, queue))
			image->unordered_through[write.mip] = write.version;
		auto &writers = image->writers;
		auto it = std::find_if(writers.begin(), writers.end(), [queue](const auto &w) { return w.queue == queue; });
		if (it == writers.end())
			it = writers.emplace(writers.end(), QueueWrites{queue});
		write.previous_writer = it->versions[write.mip];
		it->versions[write.mip] = write.version;
		apply(write, &projected, write.version, queue);
	}
}

bool ready()
{
	if (tried_pipeline)
		return pipeline != VK_NULL_HANDLE;
	tried_pipeline = true;
	VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
	si.magFilter = si.minFilter = VK_FILTER_LINEAR;
	si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	si.maxLod = VK_LOD_CLAMP_NONE;
	if (api.CreateSampler(device, &si, nullptr, &sampler) != VK_SUCCESS)
		return false;
	VkDescriptorSetLayoutBinding bindings[] = {
		{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
		{1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, &sampler},
		{2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}
	};
	VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
	li.bindingCount = 3;
	li.pBindings = bindings;
	if (api.CreateDescriptorSetLayout(device, &li, nullptr, &layout) != VK_SUCCESS)
		return false;
	VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(uint32_t)};
	VkPipelineLayoutCreateInfo pi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	pi.setLayoutCount = 1;
	pi.pSetLayouts = &layout;
	pi.pushConstantRangeCount = 1;
	pi.pPushConstantRanges = &range;
	if (api.CreatePipelineLayout(device, &pi, nullptr, &pipeline_layout) != VK_SUCCESS)
		return false;
	VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	mi.codeSize = sizeof(dhash_spirv);
	mi.pCode = dhash_spirv;
	VkShaderModule module;
	if (api.CreateShaderModule(device, &mi, nullptr, &module) != VK_SUCCESS)
		return false;
	VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
	ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	ci.stage.module = module;
	ci.stage.pName = "main";
	ci.layout = pipeline_layout;
	auto result = vk_mod_pipeline_cache.create(create_compute, device, ci, &pipeline);
	api.DestroyShaderModule(device, module, nullptr);
	return result == VK_SUCCESS;
}

void release(Batch &b)
{
	if (b.pool) api.DestroyCommandPool(device, b.pool, nullptr);
	if (b.descriptors) api.DestroyDescriptorPool(device, b.descriptors, nullptr);
	if (b.mapped) api.UnmapMemory(device, b.memory);
	if (b.buffer) api.DestroyBuffer(device, b.buffer, nullptr);
	if (b.memory) api.FreeMemory(device, b.memory, nullptr);
	if (b.fence) api.DestroyFence(device, b.fence, nullptr);
	for (auto &job : b.jobs)
		if (job.view->requested == job.generation)
			job.view->requested = 0;
}

bool finished(Batch &batch, VkQueue queue, bool idle)
{
	if (idle && batch.writer_queue && (!queue || batch.writer_queue == queue))
		return true;
	if (!batch.fence)
		return false;
	if (batch.retry_fence_on) {
		if (idle && (!queue || batch.retry_fence_on == queue))
			return true;
		if (batch.retry_fence_on != queue || api.QueueSubmit(queue, 0, nullptr, batch.fence) != VK_SUCCESS)
			return false;
		batch.retry_fence_on = VK_NULL_HANDLE;
	}
	return api.GetFenceStatus(device, batch.fence) == VK_SUCCESS;
}

void collect(VkQueue queue, bool idle = false)
{
	for (auto it = inflight.begin(); it != inflight.end();) {
		auto &b = **it;
		if (!finished(b, queue, idle)) {
			++it;
			continue;
		}
		if (b.writer_queue) {
			auto &completed = completed_writes[b.writer_queue];
			completed = (std::max)(completed, b.last_write);
		}
		for (size_t i = 0; i < b.jobs.size(); ++i) {
			const Job &job = b.jobs[i];
			unsigned mip = job.view->range.baseMipLevel + job.lod;
			if (job.view->image->mips.written[mip] == job.generation) {
				memcpy(&job.view->value, static_cast<const char*>(b.mapped) + i * b.stride, 8);
				job.view->completed = job.generation;
				job.view->completed_upload = job.upload_version;
				job.view->completed_mip = mip;
			}
		}
		release(b);
		it = inflight.erase(it);
	}
}

bool record(Batch &b, uint32_t family)
{
	uint32_t count = static_cast<uint32_t>(b.jobs.size());
	b.stride = (std::max)(VkDeviceSize(8), alignment);
	VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bi.size = b.stride * count;
	bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	if (api.CreateBuffer(device, &bi, nullptr, &b.buffer) != VK_SUCCESS)
		return false;
	VkMemoryRequirements req;
	api.GetBufferMemoryRequirements(device, b.buffer, &req);
	VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	alloc.allocationSize = req.size;
	const auto flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	while (alloc.memoryTypeIndex < memory.memoryTypeCount) {
		uint32_t i = alloc.memoryTypeIndex;
		if ((req.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & flags) == flags)
			break;
		++alloc.memoryTypeIndex;
	}
	if (alloc.memoryTypeIndex == memory.memoryTypeCount || api.AllocateMemory(device, &alloc, nullptr, &b.memory) != VK_SUCCESS
	    || api.BindBufferMemory(device, b.buffer, b.memory, 0) != VK_SUCCESS
	    || api.MapMemory(device, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped) != VK_SUCCESS)
		return false;
	VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,count}, {VK_DESCRIPTOR_TYPE_SAMPLER,count},
		{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,count}};
	VkDescriptorPoolCreateInfo di{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
	di.maxSets = count;
	di.poolSizeCount = 3;
	di.pPoolSizes = sizes;
	if (api.CreateDescriptorPool(device, &di, nullptr, &b.descriptors) != VK_SUCCESS)
		return false;
	VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
	pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
	pool.queueFamilyIndex = family;
	if (api.CreateCommandPool(device, &pool, nullptr, &b.pool) != VK_SUCCESS)
		return false;
	VkCommandBufferAllocateInfo ca{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
	ca.commandPool = b.pool;
	ca.commandBufferCount = 1;
	if (api.AllocateCommandBuffers(device, &ca, &b.cmd) != VK_SUCCESS)
		return false;
	VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (api.BeginCommandBuffer(b.cmd, &begin) != VK_SUCCESS)
		return false;
	VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
	barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
	api.CmdPipelineBarrier(b.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
		0, 1, &barrier, 0, nullptr, 0, nullptr);
	api.CmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
	for (uint32_t i = 0; i < count; ++i) {
		const auto &job = b.jobs[i];
		VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
		ai.descriptorPool = b.descriptors;
		ai.descriptorSetCount = 1;
		ai.pSetLayouts = &layout;
		VkDescriptorSet set;
		if (api.AllocateDescriptorSets(device, &ai, &set) != VK_SUCCESS)
			return false;
		VkDescriptorImageInfo image{VK_NULL_HANDLE, job.view->handle, job.layout};
		VkDescriptorBufferInfo buf{b.buffer, i * b.stride, 8};
		VkWriteDescriptorSet writes[2]{};
		for (auto &w : writes) {
			w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			w.dstSet = set;
			w.descriptorCount = 1;
		}
		writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		writes[0].pImageInfo = &image;
		writes[1].dstBinding = 2;
		writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		writes[1].pBufferInfo = &buf;
		api.UpdateDescriptorSets(device, 2, writes, 0, nullptr);
		api.CmdBindDescriptorSets(b.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0, 1, &set, 0, nullptr);
		push(b.cmd, pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &job.lod);
		dispatch(b.cmd, 1, 1, 1);
	}
	barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
	api.CmdPipelineBarrier(b.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
		0, 1, &barrier, 0, nullptr, 0, nullptr);
	VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	return api.EndCommandBuffer(b.cmd) == VK_SUCCESS && api.CreateFence(device, &fi, nullptr, &b.fence) == VK_SUCCESS;
}

bool readable_binding(const Use &use, const VkDHashView &view, VkImageLayout &layout)
{
	return VkDHashBindingMatches(use.set, use.binding, view.handle, &layout)
		&& (layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || layout == VK_IMAGE_LAYOUT_GENERAL
			|| layout == VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL);
}

VkCommandBuffer prepare(VkQueue queue, const Commands &last)
{
	Submission &pending = submitting();
	auto family = queues.find(queue);
	if (family == queues.end() || last.uses.empty() || std::count_if(inflight.begin(), inflight.end(), [](const auto &b) { return !b->jobs.empty(); }) + pending.batches.size() >= 8)
		return VK_NULL_HANDLE;
	auto batch = std::make_unique<Batch>();
	for (const auto &[key, use] : last.uses) {
		auto v = use.view.lock();
		if (!v || !v->handle || v->requested)
			continue;
		const auto &im = *v->image;
		auto projected = pending.projected.find(v->image.get());
		const auto &mips = projected == pending.projected.end() ? im.mips : projected->second;
		auto completed = mips.invalidated[v->completed_mip] > v->completed ? 0 : v->completed;
		if (completed && !use.rehash)
			continue;
		int mip = mips.select(im.width, im.height, im.levels, use.preferred, completed ? v->completed_upload : 0, v->range.baseMipLevel, v->range.levelCount);
		if (mip < 0 || unsigned(mip) < v->range.baseMipLevel || has_foreign_writer(im, mip, queue))
			continue;
		uint32_t lod = mip - v->range.baseMipLevel;
		VkImageLayout il;
		if (lod >= v->range.levelCount || !readable_binding(use, *v, il))
			continue;
		batch->jobs.push_back({v, mips.written[mip], lod, il, mips.generation});
		if (batch->jobs.size() == 32)
			break;
	}
	if (batch->jobs.empty() || !ready())
		return VK_NULL_HANDLE;
	if (!record(*batch, family->second)) {
		release(*batch);
		return VK_NULL_HANDLE;
	}
	for (const auto &job : batch->jobs)
		job.view->requested = job.generation;
	auto cmd = batch->cmd;
	pending.batches.push_back(std::move(batch));
	return cmd;
}
void merge(VkCommandBuffer cmd, Commands &batch)
{
	auto it = recordings.find(cmd);
	if (it != recordings.end())
		batch.merge(it->second);
}
}

void VkDHashDevice(VkDevice d, VkPhysicalDevice physical, const VkModsApi &methods,
	PFN_vkGetPhysicalDeviceQueueFamilyProperties get_families, PFN_vkGetPhysicalDeviceFormatProperties get_formats,
	PFN_vkCreateComputePipelines compute,
	PFN_vkCmdDispatch run, PFN_vkCmdPushConstants constants)
{
	std::lock_guard guard(dhash_mutex);
	if (device || !get_families || !get_formats || !compute || !run || !constants)
		return;
	api = methods;
	device = d;
	physical_device = physical;
	get_format_properties = get_formats;
	create_compute = compute;
	dispatch = run;
	push = constants;
	VkPhysicalDeviceProperties props;
	api.GetPhysicalDeviceProperties(physical, &props);
	alignment = props.limits.minStorageBufferOffsetAlignment;
	api.GetPhysicalDeviceMemoryProperties(physical, &memory);
	uint32_t count = 0;
	get_families(physical, &count, nullptr);
	families.resize(count);
	get_families(physical, &count, families.data());
}

void VkDHashForgetDevice(VkDevice d)
{
	std::lock_guard guard(dhash_mutex);
	if (d != device)
		return;
	for (auto &b : inflight)
		release(*b);
	inflight.clear();
	if (pipeline) api.DestroyPipeline(device, pipeline, nullptr);
	if (pipeline_layout) api.DestroyPipelineLayout(device, pipeline_layout, nullptr);
	if (layout) api.DestroyDescriptorSetLayout(device, layout, nullptr);
	if (sampler) api.DestroySampler(device, sampler, nullptr);
	views.clear();
	images.clear();
	queues.clear();
	completed_writes.clear();
	formats.clear();
	recordings.clear();
	pooled_commands.clear();
	device = VK_NULL_HANDLE;
	pipeline = VK_NULL_HANDLE;
	pipeline_layout = VK_NULL_HANDLE;
	layout = VK_NULL_HANDLE;
	sampler = VK_NULL_HANDLE;
	tried_pipeline = false;
}

void VkDHashIdle(VkDevice d, VkQueue queue)
{
	std::lock_guard guard(dhash_mutex);
	if (queue ? (queues.count(queue) || completed_writes.count(queue)) : device == d)
		collect(queue, true);
}

void VkDHashQueue(VkDevice d, VkQueue queue, uint32_t family)
{
	std::lock_guard guard(dhash_mutex);
	if (device == d && family < families.size() && (families[family].queueFlags & VK_QUEUE_COMPUTE_BIT))
		queues[queue] = family;
}

void VkDHashImage(VkDevice d, VkImage image, const VkImageCreateInfo &ci)
{
	if (ci.imageType != VK_IMAGE_TYPE_2D || ci.samples != VK_SAMPLE_COUNT_1_BIT || ci.arrayLayers != 1
	    || !(ci.usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) || (ci.usage & (VK_IMAGE_USAGE_STORAGE_BIT |
		VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT))
	    || (ci.flags & (VK_IMAGE_CREATE_PROTECTED_BIT | VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_ALIAS_BIT)))
		return;
	std::lock_guard guard(dhash_mutex);
	auto block = texel_block(ci.format);
	if (device == d && block.width)
		images[image] = std::make_shared<HashImage>(HashImage{{}, ci.extent.width, ci.extent.height, ci.mipLevels, ci.tiling, block});
}

void VkDHashForgetImage(VkImage image)
{
	std::lock_guard guard(dhash_mutex);
	images.erase(image);
}

void VkDHashViewCreated(VkImageView handle, const VkImageViewCreateInfo &ci, DXGI_FORMAT format)
{
	if (ci.viewType != VK_IMAGE_VIEW_TYPE_2D || ci.subresourceRange.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT)
		return;
	std::lock_guard guard(dhash_mutex);
	auto image = images.find(ci.image);
	if (image == images.end())
		return;
	auto [properties, inserted] = formats.try_emplace(ci.format);
	if (inserted)
		get_format_properties(physical_device, ci.format, &properties->second);
	auto features = image->second->tiling == VK_IMAGE_TILING_LINEAR
		? properties->second.linearTilingFeatures : properties->second.optimalTilingFeatures;
	if (!(features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
		return;
	auto &v = views[handle];
	v = std::make_shared<VkDHashView>();
	v->image = image->second;
	v->range = ci.subresourceRange;
	v->handle = handle;
	v->format = format;
}

void VkDHashForgetView(VkImageView view)
{
	std::lock_guard guard(dhash_mutex);
	auto it = views.find(view);
	if (it != views.end()) {
		it->second->handle = VK_NULL_HANDLE;
		views.erase(it);
	}
}

void VkDHashPublishViews(uint32_t slots, const VkImageView *native, ID3D11ShaderResourceView **srvs)
{
	std::lock_guard guard(dhash_mutex);
	for (; slots; slots &= slots - 1) {
		const auto slot = std::countr_zero(slots);
		auto it = views.find(native[slot]);
		if (it == views.end())
			continue;
		auto &v = *it->second;
		if (!v.published) {
			auto *original = static_cast<ShimShaderResourceView*>(srvs[slot]);
			v.published.Attach(new ShimShaderResourceView());
			v.published->v.resource = original->v.resource;
			v.published->v.resource11 = original->v.resource11;
			v.published->v.resource11->AddRef();
			v.published->v.heap_type = original->v.heap_type;
			v.published->v.format = v.format;
			v.published->mDesc = original->mDesc;
			v.published->mDesc.Format = v.format;
			v.published->mDesc.Texture2D.MostDetailedMip = v.range.baseMipLevel;
			v.published->mDesc.Texture2D.MipLevels = v.range.levelCount;
			v.published->dhash_view = it->second;
		}
		srvs[slot] = v.published.Get();
	}
}

bool VkDHashQuery(const std::shared_ptr<VkDHashView> &view, VkCommandBuffer cmd, VkDescriptorSet set,
	UINT binding, UINT preferred, bool rehash, uint64_t &hash, bool &pending)
{
	std::lock_guard guard(dhash_mutex);
	if (!view->handle)
		return false;
	auto &im = *view->image;
	if (im.mips.invalidated[view->completed_mip] > view->completed)
		view->completed = 0;
	auto completed = view->completed;
	hash = view->value;
	VkImageLayout bound_layout;
	Use use{view, set, binding, preferred, rehash};
	if (cmd && readable_binding(use, *view, bound_layout)) {
		auto &commands = recordings[cmd];
		const DHashMipHistory *mips = &im.mips;
		Histories projected;
		if (commands.touched.contains(&im) && !commands.writes.empty()) {
			auto version = next_generation;
			for (const auto &write : commands.writes)
				apply(write, &projected, ++version);
			auto it = projected.find(&im);
			if (it != projected.end())
				mips = &it->second;
		}
		if (mips->invalidated[view->completed_mip] > completed)
			completed = 0;
		if (!completed || rehash)
			commands.uses[view.get()] = use;
		if (!completed)
			pending = view->requested != 0;
	}
	return completed != 0;
}

void VkDHashAllocated(VkCommandPool pool, uint32_t count, const VkCommandBuffer *cmds)
{
	std::lock_guard guard(dhash_mutex);
	pooled_commands[pool].insert(cmds, cmds + count);
}

void VkDHashFree(VkCommandPool pool, uint32_t count, const VkCommandBuffer *cmds)
{
	std::lock_guard guard(dhash_mutex);
	auto found = pooled_commands.find(pool);
	if (found == pooled_commands.end())
		return;
	for (uint32_t i = 0; i < count; ++i) {
		recordings.erase(cmds[i]);
		found->second.erase(cmds[i]);
	}
}

void VkDHashResetPool(VkCommandPool pool, bool destroy)
{
	std::lock_guard guard(dhash_mutex);
	auto found = pooled_commands.find(pool);
	if (found == pooled_commands.end())
		return;
	for (auto cmd : found->second)
		recordings.erase(cmd);
	if (destroy)
		pooled_commands.erase(found);
}

void VkDHashBegin(VkCommandBuffer cmd)
{
	std::lock_guard guard(dhash_mutex);
	recordings.erase(cmd);
}

void VkDHashExecute(VkCommandBuffer cmd, uint32_t count, const VkCommandBuffer *secondary)
{
	std::lock_guard guard(dhash_mutex);
	for (uint32_t i = 0; i < count; ++i)
		if (recordings.count(secondary[i]))
			recordings[cmd].merge(recordings.at(secondary[i]));
}

void VkDHashChange(VkCommandBuffer cmd, VkImage image, unsigned mip, DHashRect dst,
	VkImage source, unsigned source_mip, DHashRect src)
{
	std::lock_guard guard(dhash_mutex);
	auto it = images.find(image);
	if (it == images.end() || mip >= it->second->levels || mip >= 16) return;
	auto &c = recordings[cmd];
	c.invalidate(it->second.get(), 1u << mip);
	auto from = images.find(source);
	dst = it->second->block.blocks(dst);
	if (source && !src.empty()) {
		if (from == images.end()) {
			// The source block geometry determines the extent of an image copy.
			dst = it->second->mip_blocks(mip);
		} else {
			src = from->second->block.blocks(src);
			dst.right = dst.left + (src.right - src.left);
			dst.bottom = dst.top + (src.bottom - src.top);
		}
	}
	c.writes.push_back({it->second, from == images.end() ? std::weak_ptr<HashImage>{} : from->second,
		mip, source_mip, dst, src, source != VK_NULL_HANDLE});
}

void VkDHashBarrier(VkCommandBuffer cmd, VkImage image, VkImageSubresourceRange range, bool discard)
{
	std::lock_guard guard(dhash_mutex);
	auto it = images.find(image);
	if (it == images.end()) return;
	auto &c = recordings[cmd];
	c.invalidate(it->second.get(), Commands::mip_mask(range.baseMipLevel, range.levelCount));
	if (discard && (range.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT)) {
		unsigned levels = (std::min)(16u, it->second->levels);
		for (unsigned mip = range.baseMipLevel; mip < levels && mip - range.baseMipLevel < range.levelCount; ++mip) {
			auto dst = it->second->mip_blocks(mip);
			c.writes.push_back({it->second, {}, mip, 0, dst, {}, true});
		}
	}
}

const VkSubmitInfo *VkDHashSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo *submits)
{
	static thread_local std::vector<VkSubmitInfo> patched;
	static thread_local std::vector<std::vector<VkCommandBuffer>> commands;
	std::lock_guard guard(dhash_mutex);
	if (!device)
		return submits;
	collect(queue);
	patched.clear();
	for (uint32_t i = 0; i < count; ++i) {
		const auto &item = submits[i];
		Commands batch;
		for (uint32_t j = 0; j < item.commandBufferCount; ++j)
			merge(item.pCommandBuffers[j], batch);
		submitting().project(batch, queue);
		if (batch.uses.empty())
			continue;
		auto *next = static_cast<const VkBaseInStructure*>(item.pNext);
		while (next && (next->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO
			|| next->sType == VK_STRUCTURE_TYPE_D3D12_FENCE_SUBMIT_INFO_KHR))
			next = next->pNext;
		auto cmd = next ? VK_NULL_HANDLE : prepare(queue, batch);
		if (!cmd)
			continue;
		if (patched.empty()) {
			patched.assign(submits, submits + count);
			commands.resize(count);
		}
		auto &cmds = commands[i];
		cmds.assign(item.pCommandBuffers, item.pCommandBuffers + item.commandBufferCount);
		cmds.push_back(cmd);
		patched[i].pCommandBuffers = cmds.data();
		++patched[i].commandBufferCount;
	}
	return patched.empty() ? submits : patched.data();
}

const VkSubmitInfo2 *VkDHashSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *submits)
{
	static thread_local std::vector<VkSubmitInfo2> patched;
	static thread_local std::vector<std::vector<VkCommandBufferSubmitInfo>> commands;
	std::lock_guard guard(dhash_mutex);
	if (!device)
		return submits;
	collect(queue);
	patched.clear();
	for (uint32_t i = 0; i < count; ++i) {
		const auto &item = submits[i];
		Commands batch;
		bool supported = !item.flags && !item.pNext;
		for (uint32_t j = 0; j < item.signalSemaphoreInfoCount; ++j)
			supported &= (item.pSignalSemaphoreInfos[j].stageMask & VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT) != 0;
		for (uint32_t j = 0; j < item.commandBufferInfoCount; ++j) {
			merge(item.pCommandBufferInfos[j].commandBuffer, batch);
			supported &= item.pCommandBufferInfos[j].deviceMask <= 1;
		}
		submitting().project(batch, queue);
		auto cmd = supported ? prepare(queue, batch) : VK_NULL_HANDLE;
		if (!cmd)
			continue;
		if (patched.empty()) {
			patched.assign(submits, submits + count);
			commands.resize(count);
		}
		auto &cmds = commands[i];
		cmds.assign(item.pCommandBufferInfos, item.pCommandBufferInfos + item.commandBufferInfoCount);
		cmds.push_back({VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, cmd, 1});
		patched[i].pCommandBufferInfos = cmds.data();
		++patched[i].commandBufferInfoCount;
	}
	return patched.empty() ? submits : patched.data();
}

void VkDHashSubmitted(VkQueue queue, VkResult result)
{
	Submission &pending = submitting();
	if (pending.writes.empty() && pending.batches.empty())
		return;
	std::lock_guard guard(dhash_mutex);
	if (result == VK_SUCCESS) {
		for (const auto &change : pending.writes)
			apply(change, nullptr, change.version, queue);
	}
	if (!pending.writes.empty()) {
		auto last_write = pending.writes.back().version;
		if (result == VK_SUCCESS) {
			if (pending.batches.empty()) {
				auto marker = std::make_unique<Batch>();
				VkFenceCreateInfo ci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
				if (api.CreateFence(device, &ci, nullptr, &marker->fence) != VK_SUCCESS)
					marker->fence = VK_NULL_HANDLE;
				pending.batches.push_back(std::move(marker));
			}
			auto &marker = *pending.batches.back();
			marker.writer_queue = queue;
			marker.last_write = last_write;
			completed_writes.try_emplace(queue);
		} else {
			// An earlier successful submission on this queue can still be in flight.
			for (auto it = pending.writes.rbegin(); it != pending.writes.rend(); ++it) {
				const auto &write = *it;
				if (auto image = write.image.lock())
					for (auto &writer : image->writers)
						if (writer.queue == queue && writer.versions[write.mip] == write.version)
							writer.versions[write.mip] = write.previous_writer;
			}
		}
	}
	pending.writes.clear();
	pending.projected.clear();
	for (auto &batch : pending.batches) {
		if (result != VK_SUCCESS) {
			release(*batch);
			continue;
		}
		if (batch->fence && api.QueueSubmit(queue, 0, nullptr, batch->fence) != VK_SUCCESS)
			batch->retry_fence_on = queue;
		inflight.push_back(std::move(batch));
	}
	pending.batches.clear();
}
