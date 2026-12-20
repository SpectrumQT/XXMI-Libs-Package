#pragma once

#include "../ShaderCache.h"
#include <vulkan/vulkan_core.h>

#include <optional>
#include <shared_mutex>

class ModPipelineCache {
	std::shared_mutex mutex;
	VkDevice device{};
	VkPipelineCache cache{};
	PFN_vkCreatePipelineCache create_cache{};
	PFN_vkDestroyPipelineCache destroy_cache{};
	PFN_vkGetPipelineCacheData get_data{};
	VkPipelineCacheHeaderVersionOne header{};
	ShaderCache::Key key{};
	std::optional<ShaderCache::File> file;
	std::atomic<bool> dirty{};
	std::atomic_flag queued{};
	std::optional<unsigned> last_attempt;
	unsigned retry_frames{};
	size_t deferred_bytes{};
	std::optional<uint32_t> saved_hash;

	static bool captures_binary(const void *chain);
	void reset();
	void retry();
	void save();
	static void CALLBACK write(PTP_CALLBACK_INSTANCE instance, void *module);

public:
	void attach(VkDevice device, PFN_vkGetDeviceProcAddr get, const VkPhysicalDeviceProperties &properties);
	void configure(const wchar_t *directory);
	void present(unsigned frame);
	void detach(bool lost);

	template<class Create, class Info>
	VkResult create(Create fn, VkDevice owner, const Info &info, VkPipeline *pipeline)
	{
		std::shared_lock lock(mutex);
		VkPipelineCache active = owner == device ? cache : VK_NULL_HANDLE;
		if (active && info.pNext && captures_binary(info.pNext))
			active = VK_NULL_HANDLE;
		VkResult result = fn(owner, active, 1, &info, nullptr, pipeline);
		if (active && result == VK_SUCCESS)
			dirty = true;
		return result;
	}
};

extern ModPipelineCache vk_mod_pipeline_cache;
