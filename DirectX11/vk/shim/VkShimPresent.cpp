#include "VkShimInternal.h"
#include "../VkDrawPath.h"
#include "../../ShaderStats.h"
#include "../../dx12/FrameBoundary.h"
#include "../../dx12/FrameDriver.h"
#include "../../dx12/PresentTimeline.h"
#include "util.h"

#include <algorithm>
#include <map>

namespace {
struct Image {
	VkImage image{};
	ShimTexture2D *texture{};
	VkSemaphore done{};
};

struct Presenter final : FramePresenter {
	VkShimRuntime *runtime{};
	VkSwapchainKHR chain{};
	HWND window{};
	VkExtent2D extent{};
	uint32_t layers{};
	VkFormat format{};
	DXGI_FORMAT dxgi{};
	VkImageUsageFlags usage{};
	std::vector<Image> images;
	uint32_t index{};

	bool usable() const override { return true; }
	bool select_buffer(bool post) override {
		phase_buffer = post || !vkshim_present_phase ? UINT_MAX : index;
		runtime->present_image = phase_buffer < images.size() && images[index].texture ? images[index].texture->r.vk : nullptr;
		runtime->present_image_used = false;
		return true;
	}
	bool resolution(UINT &width, UINT &height) const override {
		width = extent.width;
		height = extent.height;
		return true;
	}
	uint64_t submitted_draws() override;
	ID3D11Resource *back_buffer() override;
	bool buffer_usable(const ShimResource *r) const override {
		return phase_buffer < images.size() && images[phase_buffer].texture && &images[phase_buffer].texture->r == r;
	}
	bool buffer_used() const override {
		return phase_buffer < images.size() && images[phase_buffer].texture &&
			runtime->present_image == images[phase_buffer].texture->r.vk && runtime->present_image_used;
	}
	void submit(bool) override {}
};

std::map<VkSurfaceKHR, HWND> windows;
std::map<std::pair<VkDevice, VkSwapchainKHR>, Presenter> chains;
Presenter *active;

uint64_t game_draws;
// The thread that submits the game's frames, and the draws of its frame so
// far and of the frame before
SRWLOCK owner_lock = SRWLOCK_INIT;
DWORD owner_thread;
uint64_t owner_ticks, owner_frame_draws, owner_last_frame_draws;

uint64_t last_signalled_draw;

uint64_t Presenter::submitted_draws()
{
	AcquireSRWLockExclusive(&owner_lock);
	if (owner_frame_draws) {
		owner_last_frame_draws = owner_frame_draws;
		owner_frame_draws = 0;
	}
	const uint64_t draws = game_draws;
	ReleaseSRWLockExclusive(&owner_lock);
	return draws;
}

DXGI_FORMAT dxgi_format(VkFormat format)
{
	switch (format) {
	case VK_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM;
	case VK_FORMAT_B8G8R8A8_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
	case VK_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
	case VK_FORMAT_R8G8B8A8_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return DXGI_FORMAT_R10G10B10A2_UNORM;
	case VK_FORMAT_R16G16B16A16_SFLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
	default: return DXGI_FORMAT_UNKNOWN;
	}
}

ID3D11Resource *Presenter::back_buffer()
{
	if (phase_buffer >= images.size() || dxgi == DXGI_FORMAT_UNKNOWN)
		return nullptr;
	auto &slot = images[phase_buffer];
	if (!slot.image)
		return nullptr;
	if (!slot.texture) {
		auto *texture = slot.texture = new ShimTexture2D();
		auto &desc = texture->mDesc;
		desc = {};
		desc.Width = extent.width;
		desc.Height = extent.height;
		desc.ArraySize = layers;
		desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.Format = dxgi;
		if (usage & VK_IMAGE_USAGE_SAMPLED_BIT) desc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
		if (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
		auto &r = texture->r;
		r.foreign = true;
		r.dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
		r.desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		r.desc.Width = extent.width;
		r.desc.Height = extent.height;
		r.desc.DepthOrArraySize = (UINT16)layers;
		r.desc.MipLevels = r.desc.SampleDesc.Count = 1;
		r.desc.Format = dxgi;
		if (desc.BindFlags & D3D11_BIND_RENDER_TARGET) r.desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
		if (!(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE)) r.desc.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
		r.plane_count = 1;
		auto *s = r.vk = new VkShimResourceState();
		s->present_only = true;
		s->swapchain_usage = usage;
		s->image = slot.image;
		s->format = format;
		s->aspects = VK_IMAGE_ASPECT_COLOR_BIT;
		s->range = {s->aspects, 0, 1, 0, layers};
		s->rest = s->layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
		runtime->present_image = s;
	}
	slot.texture->AddRef();
	return slot.texture;
}
}

void VkShimSurfaceWindow(VkSurfaceKHR surface, HWND window)
{
	Dx12ShimLock();
	if (window)
		windows[surface] = window;
	else
		windows.erase(surface);
	Dx12ShimUnlock();
}

HWND VkShimPresentWindow()
{
	Dx12ShimLock();
	HWND window = active ? active->window : nullptr;
	Dx12ShimUnlock();
	return window;
}

VkResult VkShimCreateSwapchain(VkDevice device, const VkSwapchainCreateInfoKHR *info,
		const VkAllocationCallbacks *allocator, VkSwapchainKHR *out, PFN_vkCreateSwapchainKHR next)
{
	Dx12ShimLock();
	auto *r = VkShimFindRuntime(device);
	if (!r) {
		Dx12ShimUnlock();
		return next(device, info, allocator, out);
	}
	auto ci = *info;
	VkSurfaceCapabilitiesKHR caps;
	if (r->api.GetPhysicalDeviceSurfaceCapabilitiesKHR &&
			r->api.GetPhysicalDeviceSurfaceCapabilitiesKHR(r->physical, ci.surface, &caps) == VK_SUCCESS)
		ci.imageUsage |= caps.supportedUsageFlags & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
			VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
	Dx12ShimUnlock();
	VkResult result = next(device, &ci, allocator, out);
	if (result != VK_SUCCESS)
		return result;
	Dx12ShimLock();
	auto &p = chains[{device, *out}];
	p.runtime = r;
	p.chain = *out;
	if (auto it = windows.find(ci.surface); it != windows.end())
		p.window = it->second;
	p.extent = ci.imageExtent;
	p.layers = ci.imageArrayLayers;
	p.format = ci.imageFormat;
	p.dxgi = dxgi_format(ci.imageFormat);
	p.usage = ci.imageUsage;
	VkLogInfo("Native swapchain %p: %ux%u format %d usage 0x%x\n", *out, p.extent.width, p.extent.height, p.format, p.usage);
	if (p.dxgi == DXGI_FORMAT_UNKNOWN)
		VkLogInfo("*** Native swapchain format %d has no back buffer wrapper\n", p.format);
	if (active && active->runtime == r && active->chain == ci.oldSwapchain) {
		FramePresenterReplaced(active, &p);
		active = &p;
	}
	Dx12ShimUnlock();
	return result;
}

void VkShimSwapchainImages(VkDevice device, VkSwapchainKHR chain, uint32_t count, const VkImage *images)
{
	Dx12ShimLock();
	auto it = chains.find({device, chain});
	if (it != chains.end()) {
		auto &slots = it->second.images;
		if (slots.size() < count)
			slots.resize(count);
		const auto &presenter = it->second;
		VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
		info.imageType = VK_IMAGE_TYPE_2D;
		info.extent = {presenter.extent.width, presenter.extent.height, 1};
		info.mipLevels = 1;
		info.arrayLayers = presenter.layers;
		info.format = presenter.format;
		info.samples = VK_SAMPLE_COUNT_1_BIT;
		info.usage = presenter.usage;
		for (uint32_t i = 0; i < count; ++i) {
			if (slots[i].image == images[i])
				continue;
			if (slots[i].image)
				VkModsForgetImage(slots[i].image);
			slots[i].image = images[i];
			VkModsImageCreated(images[i], &info);
		}
	}
	Dx12ShimUnlock();
}

void VkShimDestroySwapchain(VkDevice device, VkSwapchainKHR chain)
{
	Dx12ShimLock();
	auto it = chains.find({device, chain});
	if (it != chains.end()) {
		auto &p = it->second;
		if (active == &p) {
			FramePresenterReleased(active);
			active = nullptr;
		}
		for (auto &slot : p.images)
			if (slot.image)
				VkModsForgetImage(slot.image);
		if (p.runtime == vkshim) {
			// Only the present phase can record uses of these images. Post may
			// have queued unrelated work, with no queue owned by this thread.
			VkShimSubmitAndWait(true);
			for (auto &slot : p.images) {
				if (auto *t = slot.texture) {
					for (auto *v : t->r.views)
						VkShimDestroyView(v);
					t->r.vk->image = VK_NULL_HANDLE;
					t->Release();
				}
				p.runtime->api.DestroySemaphore(device, slot.done, nullptr);
			}
		}
		chains.erase(it);
	}
	Dx12ShimUnlock();
}

void VkShimSubmitDraws(unsigned draws, bool signals_or_shown)
{
	if (!draws)
		return;
	ShaderStats::game_draws.add(draws);
	const DWORD thread = GetCurrentThreadId();
	const uint64_t now = GetSystemTicks();
	AcquireSRWLockExclusive(&owner_lock);
	// Frame generation's pacer draws the UI it composites over generated
	// pictures from a thread of its own, as an overlay does
	const bool overlay = owner_thread && thread != owner_thread && PresentTimeline::IsRecent(now, owner_ticks)
		&& draws <= (owner_frame_draws > owner_last_frame_draws ? owner_frame_draws : owner_last_frame_draws);
	if (!overlay) {
		if (thread != owner_thread) {
			owner_thread = thread;
			owner_frame_draws = 0;
		}
		owner_frame_draws += draws;
		owner_ticks = now;
		// Present layers can submit on the game thread without a render-finished
		// semaphore. Keep counting games that never signal one.
		if (signals_or_shown)
			last_signalled_draw = now;
		if (signals_or_shown || !last_signalled_draw || !PresentTimeline::IsRecent(now, last_signalled_draw))
			game_draws += draws;
	}
	ReleaseSRWLockExclusive(&owner_lock);
}

void VkShimLatencyMarker(uint64_t present_id)
{
	Dx12ShimLock();
	Dx12FrameBoundary(FrameBoundarySource::VULKAN_LATENCY_MARKER, present_id);
	Dx12ShimUnlock();
}

static bool present_ordered(VkQueue queue, const VkPresentInfoKHR &info)
{
	if (vkshim->submissions.empty() || vkshim->submissions.back().queue == queue)
		return true;
	// The first present batch consumes these waits at ALL_COMMANDS. Adding a
	// wait for a newer, unrelated draw can block the very image it needs.
	const auto &signals = vkshim->render_signals;
	for (auto wait : std::span(info.pWaitSemaphores, info.waitSemaphoreCount))
		if (std::ranges::any_of(signals, [wait](const auto &signal) { return signal.first == wait; }))
			return true;
	return false;
}

VkResult VkShimPresent(VkQueue queue, const VkPresentInfoKHR *info, PFN_vkQueuePresentKHR next)
{
	Dx12ShimLock();
	if (!VkShimEnterQueue(queue, true)) {
		Dx12ShimUnlock();
		return next(queue, info);
	}
	Presenter *p = nullptr;
	uint32_t entry = 0;
	for (; entry < info->swapchainCount; ++entry) {
		auto it = chains.find({vkshim->device, info->pSwapchains[entry]});
		if (it != chains.end() && (!active || active == &it->second)) {
			p = &it->second;
			break;
		}
	}
	const bool ordered = present_ordered(queue, *info);
	if (!ordered)
		VkShimLeaveQueue();
	uint64_t serial = 0;
	VkPresentInfoKHR present;
	VkSemaphore signal{};
	if (p) {
		p->index = info->pImageIndices[entry];
		if (p->index >= p->images.size()) {
			uint32_t count = 0;
			auto get = vkshim->api.GetSwapchainImagesKHR;
			if (get(vkshim->device, p->chain, &count, nullptr) == VK_SUCCESS) {
				std::vector<VkImage> images(count);
				if (get(vkshim->device, p->chain, &count, images.data()) == VK_SUCCESS)
					VkShimSwapchainImages(vkshim->device, p->chain, count, images.data());
			}
		}
		if (p->index < p->images.size()) {
			active = p;
			VkShimPresentPhase phase{*info};
			if (ordered) {
				phase.stages.assign(info->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
				vkshim_present_phase = &phase;
			}
			serial = FramePresentBegin(p, !ordered);
			auto &done = p->images[p->index].done;
			VkResult status = ordered ? VkShimFinishPresent(&done) : VK_NOT_READY;
			vkshim_present_phase = nullptr;
			if (phase.submitted) {
				present = *info;
				info = &present;
				if (status == VK_SUCCESS) {
					signal = done;
					present.waitSemaphoreCount = 1;
					present.pWaitSemaphores = &signal;
				} else {
					// An earlier batch consumed the game's waits. Its fence must
					// complete before presenting without a replacement semaphore.
					VkShimSubmitAndWait(true);
					present.waitSemaphoreCount = 0;
					present.pWaitSemaphores = nullptr;
				}
			}
		}
	}
	if (ordered)
		VkShimLeaveQueue();
	Dx12ShimUnlock();
	VkResult result = next(queue, info);
	Dx12ShimLock();
	if (serial && active == p) {
		VkResult image_result = info->pResults ? info->pResults[entry] : result;
		bool completed = p->runtime->failure == VK_SUCCESS && (image_result == VK_SUCCESS || image_result == VK_SUBOPTIMAL_KHR);
		FramePresentEnd(p, serial, completed ? S_OK : E_FAIL);
	}
	Dx12ShimUnlock();
	return result;
}
