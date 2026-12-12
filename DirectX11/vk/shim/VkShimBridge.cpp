#include "VkShimInternal.h"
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

void VkShimRetire(VkShimObject *object)
{
	if (!object)
		return;
	auto *r = object->owner;
	if (!r) {
		delete object;
		return;
	}
	UINT64 value = r->submitted + (r->cmd || (!object->present_only && !r->pending.empty()));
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

static void barrier(VkCommandBuffer cmd, VkPipelineStageFlags dst = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
		const VkImageMemoryBarrier *image = nullptr);

VkCommandBuffer VkShimCmd()
{
	if (!vkshim || !current_queue || vkshim->failure != VK_SUCCESS)
		return VK_NULL_HANDLE;
	auto &r = *vkshim;
	if (r.cmd)
		return r.cmd;
	auto &family = r.pools[current_family];
	if (!family.pool) {
		VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		ci.queueFamilyIndex = current_family;
		if (!success(r.api.CreateCommandPool(r.device, &ci, nullptr, &family.pool), "CreateCommandPool"))
			return VK_NULL_HANDLE;
	}
	VkCommandBuffer cmd{};
	if (family.free.empty()) {
		VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		ai.commandPool = family.pool;
		ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		ai.commandBufferCount = 1;
		if (!success(r.api.AllocateCommandBuffers(r.device, &ai, &cmd), "AllocateCommandBuffers"))
			return VK_NULL_HANDLE;
	} else {
		cmd = family.free.back();
		family.free.pop_back();
	}
	VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if (!success(r.api.BeginCommandBuffer(cmd, &bi), "BeginCommandBuffer"))
		return VK_NULL_HANDLE;
	r.cmd = cmd;
	r.compute_pipeline = VK_NULL_HANDLE;
	r.ordered = VK_NULL_HANDLE;
	if (vkshim_present_phase && vkshim_present_phase->submitted)
		barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
	for (auto &record : r.pending)
		record(cmd);
	r.pending.clear();
	return cmd;
}

bool VkShimRecord(std::function<void(VkCommandBuffer)> command)
{
	if (!vkshim || vkshim->failure != VK_SUCCESS)
		return false;
	// The next eligible queue may belong to another family. Choose its pool
	// only when the game has entered a hook on that queue.
	if (!current_queue) {
		vkshim->pending.push_back(std::move(command));
		return true;
	}
	VkCommandBuffer cmd = VkShimCmd();
	if (!cmd)
		return false;
	command(cmd);
	return true;
}

static void barrier(VkCommandBuffer cmd, VkPipelineStageFlags dst, const VkImageMemoryBarrier *image)
{
	VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
	b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
	b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	vkshim->api.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
		dst, 0, 1, &b, 0, nullptr, image ? 1 : 0, image);
	++vkshim->access_epoch;
	vkshim->ordered = cmd;
}

static void transition(VkCommandBuffer cmd, VkShimResourceState *s, VkImageLayout layout, bool order = false)
{
	if (!s->image || s->layout == layout) {
		if (order)
			barrier(cmd);
		return;
	}
	VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	b.srcAccessMask = s->layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	b.oldLayout = s->layout;
	b.newLayout = layout;
	b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = s->image;
	b.subresourceRange = s->range;
	if (order)
		barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, &b);
	else
		vkshim->api.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			0, 0, nullptr, 0, nullptr, 1, &b);
	s->layout = layout;
}

static void mark_access(VkCommandBuffer cmd, VkShimResourceState *s, bool write, VkImageLayout layout)
{
	auto &r = *vkshim;
	if (s->image) {
		transition(cmd, s, layout);
		r.touched.insert(s);
		if (s == r.present_image)
			r.present_image_used = true;
	}
	s->access_epoch = r.access_epoch;
	if (write)
		s->write_epoch = r.access_epoch;
}

static bool needs_barrier(const VkShimResourceState *s, bool write)
{
	return (write ? s->access_epoch : s->write_epoch) == vkshim->access_epoch;
}

void VkShimAccess(VkCommandBuffer cmd, VkShimResourceState *s, bool write, VkImageLayout layout)
{
	if (needs_barrier(s, write))
		transition(cmd, s, layout, true);
	mark_access(cmd, s, write, layout);
}

void VkShimAccess(VkCommandBuffer cmd, const std::vector<VkShimDispatchAccess> &resources)
{
	for (const auto &a : resources) {
		if (a.resource && needs_barrier(a.resource, a.write)) {
			transition(cmd, a.resource, a.layout, true);
			break;
		}
		if (!a.resource && vkshim->ordered != cmd) {
			barrier(cmd);
			break;
		}
	}
	for (const auto &a : resources) {
		if (a.resource)
			mark_access(cmd, a.resource, a.write, a.layout);
	}
}

void VkShimCopyAccess(VkCommandBuffer cmd, VkShimResourceState *from, VkShimResourceState *to)
{
	if ((from ? needs_barrier(from, false) : vkshim->ordered != cmd) || needs_barrier(to, true))
		barrier(cmd);
	if (from == to) {
		mark_access(cmd, to, true, VK_IMAGE_LAYOUT_GENERAL);
	} else {
		if (from)
			mark_access(cmd, from, false, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		mark_access(cmd, to, true, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
	}
}

static void submit_batch(VkSemaphore signal)
{
	if (!current_queue || !vkshim || vkshim->failure != VK_SUCCESS)
		return;
	auto &r = *vkshim;
	if (!r.pending.empty() && !VkShimCmd())
		return;
	if (!r.cmd && !signal)
		return;
	if (r.cmd) {
		for (auto *s : r.touched)
			transition(r.cmd, s, s->rest);
		r.touched.clear();
		barrier(r.cmd);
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
	submit.signalSemaphoreCount = signal ? 1 : 0;
	submit.pSignalSemaphores = &signal;
	submit.commandBufferCount = r.cmd ? 1 : 0;
	submit.pCommandBuffers = &r.cmd;
	if (!success(r.api.QueueSubmit(current_queue, 1, &submit, fence), "QueueSubmit")) {
		r.fences.push_back(fence);
		return;
	}
	if (phase)
		phase->submitted = true;
	r.submissions.push_back({++r.submitted, fence, r.cmd, current_family, current_queue});
	r.cmd = VK_NULL_HANDLE;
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
	if (!r.cmd && r.pending.empty() && !vkshim_present_phase->submitted)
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

static bool queue_ready(VkQueue queue)
{
	auto &r = *vkshim;
	if (r.pending.empty() || r.submissions.empty() || r.submissions.back().queue == queue)
		return true;
	// The pending commands may consume writes from the previous queue.
	// Its fence can be behind a signal the game is about to submit here.
	VkResult status = r.api.WaitForFences(r.device, 1, &r.submissions.back().fence, VK_TRUE, 100000000ull);
	return status != VK_TIMEOUT && success(status, "WaitForFences");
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
	if (vkshim->failure != VK_SUCCESS || !queue_ready(queue))
		return false;
	current_queue = queue;
	current_family = found->second.second;
	if (!dx12_shim && present) {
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

void VkShimBeforeSubmit(VkQueue queue)
{
	Dx12ShimLock();
	if (VkShimEnterQueue(queue, false)) {
		VkShimSubmit();
		VkShimLeaveQueue();
	}
	VkScopeFinishRefresh();
	Dx12ShimUnlock();
}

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
			r.api.DeviceWaitIdle(device);
			r.pending.clear();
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
