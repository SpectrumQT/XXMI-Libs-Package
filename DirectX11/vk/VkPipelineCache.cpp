#include "VkPipelineCache.h"

#include <algorithm>
#include <mutex>

#include "crc32c.h"

ModPipelineCache vk_mod_pipeline_cache;

static constexpr unsigned save_interval = 300;
static constexpr unsigned max_retry_frames = 8 * save_interval;

void ModPipelineCache::attach(VkDevice owner, PFN_vkGetDeviceProcAddr get, const VkPhysicalDeviceProperties &properties)
{
	std::unique_lock lock(mutex);
	device = owner;
	create_cache = (PFN_vkCreatePipelineCache)get(device, "vkCreatePipelineCache");
	destroy_cache = (PFN_vkDestroyPipelineCache)get(device, "vkDestroyPipelineCache");
	get_data = (PFN_vkGetPipelineCacheData)get(device, "vkGetPipelineCacheData");
	header = {sizeof(header), VK_PIPELINE_CACHE_HEADER_VERSION_ONE, properties.vendorID, properties.deviceID};
	memcpy(header.pipelineCacheUUID, properties.pipelineCacheUUID, VK_UUID_SIZE);
	uint64_t uuid[2];
	static_assert(sizeof(uuid) == VK_UUID_SIZE);
	memcpy(uuid, header.pipelineCacheUUID, sizeof(uuid));
	key = {uuid[0], uuid[1], (uint64_t(properties.vendorID) << 32) | properties.deviceID,
		properties.driverVersion, properties.apiVersion, sizeof(void*)};
}

bool ModPipelineCache::captures_binary(const void *chain)
{
#ifndef VK_KHR_pipeline_binary
	// The bundled headers predate VK_KHR_pipeline_binary, but games can supply its flags.
	constexpr VkPipelineCreateFlags2KHR VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR = 0x80000000ULL;
#endif
	for (auto *next = static_cast<const VkBaseInStructure*>(chain); next; next = next->pNext)
		if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR)
			return (reinterpret_cast<const VkPipelineCreateFlags2CreateInfoKHR*>(next)->flags &
				VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR) != 0;
	return false;
}

void ModPipelineCache::reset()
{
	if (cache)
		destroy_cache(device, cache, nullptr);
	cache = VK_NULL_HANDLE;
	file.reset();
	dirty = false;
	last_attempt.reset();
	retry_frames = 0;
	deferred_bytes = 0;
	saved_hash.reset();
}

void ModPipelineCache::configure(const wchar_t *directory)
{
	std::unique_lock lock(mutex);
	if (!device || !create_cache || !destroy_cache || !get_data)
		return;
	if (!directory || !*directory) {
		reset();
		return;
	}

	ShaderCache::File target(directory, ShaderCache::Kind::VulkanPipeline, key);
	if (file && file->filename() == target.filename()) {
		if (deferred_bytes && deferred_bytes <= ShaderCache::File::max_payload_bytes()) {
			deferred_bytes = 0;
			dirty = true;
		}
		return;
	}
	reset();

	std::vector<BYTE> data;
	std::vector<uint32_t> groups;
	VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
	if (target.load(data, groups, 0) && data.size() >= sizeof(header) && !memcmp(data.data(), &header, sizeof(header))) {
		info.initialDataSize = data.size();
		info.pInitialData = data.data();
	}
	VkResult result = create_cache(device, &info, nullptr, &cache);
	if (result != VK_SUCCESS && info.initialDataSize) {
		info.initialDataSize = 0;
		info.pInitialData = nullptr;
		result = create_cache(device, &info, nullptr, &cache);
	}
	if (result != VK_SUCCESS) {
		cache = VK_NULL_HANDLE;
		return;
	}
	if (info.initialDataSize)
		saved_hash = crc32c_append(0, data.data(), data.size());
	file = std::move(target);
}

void ModPipelineCache::retry()
{
	retry_frames = retry_frames ? (std::min)(retry_frames * 2, max_retry_frames) : save_interval;
	dirty = true;
}

void ModPipelineCache::save()
{
	if (!dirty.exchange(false))
		return;

	size_t size = 0;
	if (get_data(device, cache, &size, nullptr) != VK_SUCCESS)
		return retry();
	deferred_bytes = size > ShaderCache::File::max_payload_bytes() ? size : 0;
	if (size <= sizeof(header) || deferred_bytes) {
		retry_frames = 0;
		return;
	}
	std::vector<BYTE> data(size);
	// Pipeline creation can grow the internally synchronized cache between calls.
	if (get_data(device, cache, &size, data.data()) != VK_SUCCESS)
		return retry();
	if (size <= sizeof(header) || memcmp(data.data(), &header, sizeof(header)))
		return;
	data.resize(size);
	const auto hash = crc32c_append(0, data.data(), data.size());
	// Another write under the shared budget can evict an unchanged cache.
	if (hash != saved_hash || GetFileAttributesW(file->filename().c_str()) == INVALID_FILE_ATTRIBUTES) {
		if (!file->save(data, {}))
			return retry();
		saved_hash = hash;
	}
	retry_frames = 0;
}

void CALLBACK ModPipelineCache::write(PTP_CALLBACK_INSTANCE instance, void *module)
{
	FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
	auto &owner = vk_mod_pipeline_cache;
	std::shared_lock lock(owner.mutex);
	// A reset clears last_attempt while queued prevents a replacement submission.
	if (owner.last_attempt)
		owner.save();
	owner.queued.clear();
}

void ModPipelineCache::present(unsigned frame)
{
	if (!dirty || queued.test_and_set())
		return;
	// The worker publishes its retry interval by clearing queued.
	if (!last_attempt || frame - *last_attempt >= (retry_frames ? retry_frames : save_interval)) {
		last_attempt = frame;
		if (ShaderCache::submit_worker(write))
			return;
		retry();
	}
	queued.clear();
}

void ModPipelineCache::detach(bool lost)
{
	std::unique_lock lock(mutex);
	if (!lost)
		save();
	reset();
	device = VK_NULL_HANDLE;
}
