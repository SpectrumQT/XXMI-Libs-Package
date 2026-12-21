#include "VkShimInternal.h"
#include "../VkDump.h"
#include "../../IniHandler.h"
#include <algorithm>
#include <memory>

VkShimRuntime *vkshim;
static std::map<VkDevice, std::unique_ptr<VkShimRuntime>> devices;
static std::map<VkQueue, std::pair<VkShimRuntime*, uint32_t>> queues;
static std::atomic<unsigned> device_count;
static thread_local VkQueue current_queue;
static thread_local uint32_t current_family;

thread_local VkShimPresentPhase *vkshim_present_phase;

VkShimRuntime *VkShimFindRuntime(VkDevice device)
{
	auto found = devices.find(device);
	return found == devices.end() ? nullptr : found->second.get();
}

bool VkShimDeviceActive()
{
	return device_count.load(std::memory_order_acquire) != 0;
}

bool VkShimAdapterLuid(LUID *luid)
{
	if (!vkshim || !vkshim->has_luid)
		return false;
	*luid = vkshim->luid;
	return true;
}

void VkShimDevice(VkDevice device, VkPhysicalDevice physical, const VkShimApi *api, const VkShimFeatures &features)
{
	auto runtime = std::make_unique<VkShimRuntime>();
	runtime->device = device;
	runtime->physical = physical;
	runtime->api = *api;
	runtime->features = features;
	api->GetPhysicalDeviceMemoryProperties(physical, &runtime->memory);
	api->GetPhysicalDeviceProperties(physical, &runtime->props);
	if (features.api_version >= VK_API_VERSION_1_1 && api->GetPhysicalDeviceProperties2) {
		VkPhysicalDeviceIDProperties id = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
		VkPhysicalDeviceProperties2 props = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
		api->GetPhysicalDeviceProperties2(physical, &props);
		runtime->has_luid = id.deviceLUIDValid;
		memcpy(&runtime->luid, id.deviceLUID, sizeof(runtime->luid));
	}
	uint32_t count = 0;
	api->GetPhysicalDeviceQueueFamilyProperties(physical, &count, nullptr);
	std::vector<VkQueueFamilyProperties> props(count);
	api->GetPhysicalDeviceQueueFamilyProperties(physical, &count, props.data());
	const VkQueueFlags required = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
	for (uint32_t i = 0; i < count; ++i)
		if ((props[i].queueFlags & required) == required)
			runtime->families.push_back(i);
	Dx12ShimLock();
	devices.emplace(device, std::move(runtime));
	++device_count;
	Dx12ShimUnlock();
}

void VkShimQueue(VkDevice device, VkQueue queue, uint32_t family)
{
	Dx12ShimLock();
	auto found = devices.find(device);
	if (found != devices.end()) {
		auto &r = *found->second;
		if (std::find(r.families.begin(), r.families.end(), family) != r.families.end())
			queues[queue] = {&r, family};
	}
	Dx12ShimUnlock();
}

VkShimObject::VkShimObject() : owner(vkshim)
{
	owner->live.insert(this);
}

static void dispose(VkShimObject *object)
{
	if (object->owner) {
		object->destroy();
		object->owner->live.erase(object);
	}
	delete object;
}

UINT64 VkShimPendingValue()
{
	return vkshim->submitted + 1;
}

UINT64 VkShimDrawValue()
{
	return vkshim->submitted + (vkshim->cmd || !vkshim->pending.passes.empty());
}

void VkShimRetire(VkShimObject *object)
{
	if (!object)
		return;
	auto *r = object->owner;
	if (!r) {
		delete object;
		return;
	}
	UINT64 value = r->submitted + (r->cmd || (!object->present_only && !r->pending.passes.empty()));
	if (value <= r->completed)
		dispose(object);
	else if (r->retired.empty() || r->retired.back().first <= value)
		r->retired.emplace_back(value, object);
	else {
		auto it = std::upper_bound(r->retired.begin(), r->retired.end(), value,
			[](UINT64 v, const auto &entry) { return v < entry.first; });
		r->retired.emplace(it, value, object);
	}
}

static bool success(VkResult result, const char *operation)
{
	if (result == VK_SUCCESS)
		return true;
	if (vkshim->failure == VK_SUCCESS) {
		VkLogInfo("*** Native shim %s returned %d, disabling mods on this device\n", operation, result);
		vkshim->failure = result;
	}
	vkshim->lost |= result == VK_ERROR_DEVICE_LOST;
	return false;
}

static void free_page(VkShimRuntime &r, VkShimPage &p)
{
	r.api.UnmapMemory(r.device, p.memory);
	r.api.DestroyBuffer(r.device, p.buffer, nullptr);
	r.api.FreeMemory(r.device, p.memory, nullptr);
}

static void reclaim()
{
	auto &r = *vkshim;
	while (!r.submissions.empty()) {
		auto &s = r.submissions.front();
		VkResult status = r.api.GetFenceStatus(r.device, s.fence);
		if (status == VK_NOT_READY || !success(status, "GetFenceStatus"))
			break;
		r.completed = s.value;
		r.fences.push_back(s.fence);
		if (s.cmd)
			r.pools[s.family].free.push_back(s.cmd);
		r.submissions.pop_front();
	}
	while (!r.retired.empty() && r.retired.front().first <= r.completed) {
		dispose(r.retired.front().second);
		r.retired.pop_front();
	}
	for (auto it = r.pages.begin(); it != r.pages.end();) {
		if (it->value <= r.completed && it->capacity > (4u << 20)) {
			free_page(r, *it);
			it = r.pages.erase(it);
		} else
			++it;
	}
	const auto now = GetTickCount64();
	for (auto it = r.blocks.begin(); it != r.blocks.end();) {
		if (!it->space.taken && (it->dedicated || now - it->empty_since >= 1000)) {
			r.api.FreeMemory(r.device, it->memory, nullptr);
			it = r.blocks.erase(it);
		} else
			++it;
	}
}

bool VkShimValueReached(UINT64 value)
{
	reclaim();
	return value <= vkshim->completed;
}

HRESULT VkShimWaitForValue(UINT64 value)
{
	auto &r = *vkshim;
	for (const auto &submission : r.submissions) {
		if (submission.value != value)
			continue;
		VkResult result = r.api.WaitForFences(r.device, 1, &submission.fence, VK_TRUE, 2000000000ull);
		if (result == VK_TIMEOUT)
			return DXGI_ERROR_WAS_STILL_DRAWING;
		return success(result, "WaitForFences") ? S_OK : r.lost ? DXGI_ERROR_DEVICE_REMOVED : E_FAIL;
	}
	return E_FAIL;
}

HRESULT VkShimDeviceStatus()
{
	return !vkshim || vkshim->lost ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
}

static bool begin_recording(uint32_t index)
{
	auto &r = *vkshim;
	if (r.cmd)
		return true;
	auto &family = r.pools[index];
	if (!family.pool) {
		VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		ci.queueFamilyIndex = index;
		if (!success(r.api.CreateCommandPool(r.device, &ci, nullptr, &family.pool), "CreateCommandPool"))
			return false;
	}
	VkCommandBuffer cmd{};
	if (family.free.empty()) {
		VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		ai.commandPool = family.pool;
		ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		ai.commandBufferCount = 1;
		if (!success(r.api.AllocateCommandBuffers(r.device, &ai, &cmd), "AllocateCommandBuffers"))
			return false;
	} else {
		cmd = family.free.back();
		family.free.pop_back();
	}
	VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (!success(r.api.BeginCommandBuffer(cmd, &bi), "BeginCommandBuffer"))
		return false;
	r.cmd = cmd;
	if (vkshim_present_phase && vkshim_present_phase->submitted) {
		VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
		b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
		r.api.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
				0, 1, &b, 0, nullptr, 0, nullptr);
		r.recorder.ordered = true;
	}
	return true;
}

static void CALLBACK record_batch(PTP_CALLBACK_INSTANCE, void *context, PTP_WORK)
{
	auto &r = *static_cast<VkShimRuntime*>(context);
	do {
		r.recorder.record(r.api, r.cmd, r.recording[r.consumer]);
		r.consumer = (r.consumer + 1) % _countof(r.recording);
	} while (r.queued.fetch_sub(1, std::memory_order_acq_rel) > 1);
}

bool VkShimEnqueue(std::span<const VkShimUse> uses, VkShimCommand command)
{
	if (!vkshim || vkshim->failure != VK_SUCCESS)
		return false;
	auto &r = *vkshim;
	if (current_queue) {
		if (!begin_recording(current_family))
			return false;
	} else if (r.pending.passes.size() >= (r.cmd ? r.batch_size : VkShimBatch::min_passes) &&
			r.families.size() == 1 && r.queued.load(std::memory_order_acquire) < _countof(r.recording)) {
		// With several possible queue families the pool cannot be chosen
		// until the game submits. Short streams stay on the submitting thread.
		if (!r.worker)
			r.worker = CreateThreadpoolWork(record_batch, &r, nullptr);
		if (r.worker) {
			if (!begin_recording(r.families.front()))
				return false;
			// Only the empty-to-nonempty transition starts a writer. An active
			// writer takes the next batch without another thread-pool wakeup.
			std::swap(r.recording[r.producer], r.pending);
			r.producer = (r.producer + 1) % _countof(r.recording);
			if (!r.queued.fetch_add(1, std::memory_order_acq_rel))
				SubmitThreadpoolWork(r.worker);
		}
	}
	if (r.present_image && !r.present_image_used)
		for (const auto &use : uses)
			if (use.resource == r.present_image)
				r.present_image_used = true;
	r.pending.uses.insert(r.pending.uses.end(), uses.begin(), uses.end());
	r.pending.passes.push_back({std::move(command), r.pending.uses.size()});
	++r.pass_count;
	return true;
}

static void submit_batch(VkSemaphore signal)
{
	if (!current_queue || !vkshim || vkshim->failure != VK_SUCCESS)
		return;
	auto &r = *vkshim;
	if (!r.pending.passes.empty() && !begin_recording(current_family))
		return;
	if (!r.cmd && !signal)
		return;
	if (r.cmd) {
		if (r.queued.load(std::memory_order_acquire)) {
			// Take over work that has not started when the game submits.
			WaitForThreadpoolWorkCallbacks(r.worker, TRUE);
			if (r.queued.load(std::memory_order_acquire))
				record_batch(nullptr, &r, nullptr);
		}
		r.recorder.record(r.api, r.cmd, r.pending);
		r.recorder.finish(r.api, r.cmd);
		if (!success(r.api.EndCommandBuffer(r.cmd), "EndCommandBuffer"))
			return;
	}
	VkFence fence{};
	if (r.fences.empty()) {
		VkFenceCreateInfo ci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		if (!success(r.api.CreateFence(r.device, &ci, nullptr, &fence), "CreateFence"))
			return;
	} else {
		fence = r.fences.back();
		if (!success(r.api.ResetFences(r.device, 1, &fence), "ResetFences"))
			return;
		r.fences.pop_back();
	}
	VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	auto *phase = vkshim_present_phase;
	if (phase && !phase->submitted) {
		submit.waitSemaphoreCount = phase->info.waitSemaphoreCount;
		submit.pWaitSemaphores = phase->info.pWaitSemaphores;
		submit.pWaitDstStageMask = phase->stages.data();
	}
	VkSemaphore signals[] = {r.timeline, signal};
	submit.signalSemaphoreCount = (signal != VK_NULL_HANDLE) + (r.timeline != VK_NULL_HANDLE);
	submit.pSignalSemaphores = r.timeline ? signals : &signal;
	VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
	uint64_t values[] = {r.submitted + 1, 0};
	if (r.timeline) {
		timeline.signalSemaphoreValueCount = submit.signalSemaphoreCount;
		timeline.pSignalSemaphoreValues = values;
		submit.pNext = &timeline;
	}
	submit.commandBufferCount = r.cmd ? 1 : 0;
	submit.pCommandBuffers = &r.cmd;
	if (!success(r.api.QueueSubmit(current_queue, 1, &submit, fence), "QueueSubmit")) {
		r.fences.push_back(fence);
		return;
	}
	if (phase)
		phase->submitted = true;
	r.submissions.push_back({++r.submitted, fence, r.cmd, current_family, current_queue});
	r.render_signals.clear();
	r.cmd = VK_NULL_HANDLE;
	// Start the first batch early. Target eight batches for a steady workload
	// without letting small present-only submissions reset the estimate.
	if (r.pass_count >= VkShimBatch::min_passes)
		r.batch_size = (std::max)(VkShimBatch::min_passes, r.pass_count / 8);
	r.pass_count = 0;
	++dx12_shim_epoch;
}

void VkShimSubmit()
{
	submit_batch(VK_NULL_HANDLE);
}

VkResult VkShimFinishPresent(VkSemaphore *signal)
{
	auto &r = *vkshim;
	if (r.failure != VK_SUCCESS)
		return r.failure;
	if (!r.cmd && r.pending.passes.empty() && !vkshim_present_phase->submitted)
		return VK_NOT_READY;
	if (!*signal) {
		VkSemaphoreCreateInfo ci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
		VkResult result = r.api.CreateSemaphore(r.device, &ci, nullptr, signal);
		if (!success(result, "CreateSemaphore"))
			return result;
	}
	submit_batch(*signal);
	return r.failure;
}

HRESULT VkShimSubmitAndWait(bool wait_indefinitely)
{
	if (!current_queue && !wait_indefinitely)
		return DXGI_ERROR_WAS_STILL_DRAWING;
	auto &r = *vkshim;
	VkShimSubmit();
	if (!r.submissions.empty() && (wait_indefinitely || r.failure == VK_SUCCESS)) {
		VkResult result = r.api.WaitForFences(r.device, 1, &r.submissions.back().fence, VK_TRUE, wait_indefinitely ? UINT64_MAX : 2000000000ull);
		if (result == VK_TIMEOUT)
			return DXGI_ERROR_WAS_STILL_DRAWING;
		success(result, "WaitForFences");
	}
	reclaim();
	return r.lost ? DXGI_ERROR_DEVICE_REMOVED : r.failure != VK_SUCCESS ? E_FAIL : S_OK;
}

static bool queue_ready(VkQueue queue, UINT64 value)
{
	auto &r = *vkshim;
	if (value <= r.completed)
		return true;
	// Submissions are numbered consecutively and reclaimed from the front.
	const auto &producer = r.submissions[value - r.completed - 1];
	if (producer.queue == queue)
		return true;
	if (r.timeline) {
		// A wait-only submit orders the following game commands without
		// rewriting the game's semaphore arrays or its pNext chain.
		VkTimelineSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
		wait.waitSemaphoreValueCount = 1;
		wait.pWaitSemaphoreValues = &value;
		VkPipelineStageFlags stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
		VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, &wait};
		submit.waitSemaphoreCount = 1;
		submit.pWaitSemaphores = &r.timeline;
		submit.pWaitDstStageMask = &stages;
		return success(r.api.QueueSubmit(queue, 1, &submit, VK_NULL_HANDLE), "QueueSubmit wait");
	}
	// The pending commands may consume writes from the previous queue.
	// Its fence can be behind a signal the game is about to submit here.
	VkResult status = r.api.WaitForFences(r.device, 1, &producer.fence, VK_TRUE, 100000000ull);
	if (status == VK_TIMEOUT) {
		VkDumpNote("*** Native Vulkan queue %p timed out waiting for submission %llu on %p\n", queue, value, producer.queue);
		return false;
	}
	return success(status, "WaitForFences");
}

bool VkShimEnterQueue(VkQueue queue, bool present)
{
	auto found = queues.find(queue);
	if (found == queues.end() || (vkshim && vkshim != found->second.first) ||
			(dx12_shim && !ShimNative()) || (!present && !vkshim))
		return false;
	vkshim = found->second.first;
	if (vkshim->failure != VK_SUCCESS)
		return false;
	reclaim();
	if (vkshim->failure != VK_SUCCESS || (!present && !queue_ready(queue, vkshim->submitted)))
		return false;
	current_queue = queue;
	current_family = found->second.second;
	if (!dx12_shim && present) {
		if (vkshim->features.timeline && !vkshim->timeline) {
			VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
			type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
			VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
			if (vkshim->api.CreateSemaphore(vkshim->device, &ci, nullptr, &vkshim->timeline) != VK_SUCCESS)
				vkshim->timeline = VK_NULL_HANDLE;
		}
		LoadSkippedIncludes();
		ShimCreateNativeHost(vkshim->props.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU);
		if (vkshim->failure != VK_SUCCESS) {
			VkShimLeaveQueue();
			return false;
		}
	}
	return true;
}

void VkShimLeaveQueue()
{
	reclaim();
	current_queue = VK_NULL_HANDLE;
}

void VkShimBeforeSubmit(VkQueue queue, UINT64 needed)
{
	Dx12ShimLock();
	if (vkshim && needed > vkshim->submitted && VkShimEnterQueue(queue, false)) {
		VkShimSubmit();
		VkShimLeaveQueue();
	} else if (vkshim && needed > vkshim->completed && needed <= vkshim->submitted) {
		// A recorded-ahead draw can share a batch already submitted
		// by another draw. Do not flush a later batch for this one.
		auto found = queues.find(queue);
		if (found != queues.end() && found->second.first == vkshim)
			queue_ready(queue, needed);
	}
	VkScopeFinishRefresh();
	Dx12ShimUnlock();
}

// A relay must wait for the tracked signal, not an earlier value of the
// same timeline. Both ends must cover all commands.
template<class Submit>
void VkShimTrackSignals(VkQueue queue, uint32_t count, const Submit *submits)
{
	Dx12ShimLock();
	if (vkshim && !vkshim->submissions.empty()) {
		auto &signals = vkshim->render_signals;
		const bool producer = vkshim->submissions.back().queue == queue;
		auto track = [&](VkSemaphore semaphore, uint64_t value, bool ordered) {
			if (ordered)
				signals.emplace_back(semaphore, value);
			else
				std::erase(signals, std::pair{semaphore, value});
		};
		for (const auto &submit : std::span(submits, count)) {
			bool ordered = producer;
			if constexpr (std::is_same_v<Submit, VkSubmitInfo>) {
				auto *next = static_cast<const VkBaseInStructure *>(submit.pNext);
				while (next && next->sType != VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO)
					next = next->pNext;
				auto *timeline = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo *>(next);
				for (uint32_t i = 0; !ordered && i < submit.waitSemaphoreCount; ++i) {
					const uint64_t value = timeline && i < timeline->waitSemaphoreValueCount ? timeline->pWaitSemaphoreValues[i] : 0;
					ordered = (submit.pWaitDstStageMask[i] & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT) &&
						std::ranges::contains(signals, std::pair{submit.pWaitSemaphores[i], value});
				}
				for (uint32_t i = 0; i < submit.signalSemaphoreCount; ++i) {
					const uint64_t value = timeline && i < timeline->signalSemaphoreValueCount ? timeline->pSignalSemaphoreValues[i] : 0;
					track(submit.pSignalSemaphores[i], value, ordered);
				}
			} else {
				for (uint32_t i = 0; !ordered && i < submit.waitSemaphoreInfoCount; ++i) {
					const auto &wait = submit.pWaitSemaphoreInfos[i];
					ordered = (wait.stageMask & VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT) &&
						std::ranges::contains(signals, std::pair{wait.semaphore, wait.value});
				}
				for (const auto &signal : std::span(submit.pSignalSemaphoreInfos, submit.signalSemaphoreInfoCount))
					track(signal.semaphore, signal.value, ordered && (signal.stageMask & VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT));
			}
		}
	}
	Dx12ShimUnlock();
}

template void VkShimTrackSignals(VkQueue, uint32_t, const VkSubmitInfo *);
template void VkShimTrackSignals(VkQueue, uint32_t, const VkSubmitInfo2 *);

void VkShimForgetDevice(VkDevice device)
{
	Dx12ShimLock();
	auto found = devices.find(device);
	if (found != devices.end()) {
		auto &r = *found->second;
		for (auto it = queues.begin(); it != queues.end();) {
			if (it->second.first == &r)
				it = queues.erase(it);
			else
				++it;
		}
		if (vkshim == &r) {
			if (r.worker) {
				WaitForThreadpoolWorkCallbacks(r.worker, FALSE);
				CloseThreadpoolWork(r.worker);
			}
			r.api.DeviceWaitIdle(device);
			r.api.DestroySemaphore(device, r.timeline, nullptr);
			r.pending = {};
			VkShimForgetGraphics(r);
			for (auto &pool : r.descriptor_pools)
				r.api.DestroyDescriptorPool(device, pool.pool, nullptr);
			r.api.DestroySampler(device, r.default_sampler, nullptr);
			for (auto &item : r.pools)
				r.api.DestroyCommandPool(device, item.second.pool, nullptr);
			for (auto &s : r.submissions)
				r.api.DestroyFence(device, s.fence, nullptr);
			for (auto fence : r.fences)
				r.api.DestroyFence(device, fence, nullptr);
			for (auto &item : r.retired)
				dispose(item.second);
			for (auto *obj : r.live) {
				obj->destroy();
				obj->owner = nullptr;
			}
			for (auto &p : r.pages)
				free_page(r, p);
			for (auto &b : r.blocks)
				r.api.FreeMemory(device, b.memory, nullptr);
			ShimDetachNativeHost();
			vkshim = nullptr;
		}
		devices.erase(found);
		--device_count;
	}
	Dx12ShimUnlock();
}
