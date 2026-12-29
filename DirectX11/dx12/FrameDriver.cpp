#include "FrameDriver.h"
#include "../ModAudio.h"
#include "../ShaderRecovery.h"

#include <time.h>

#include "../ResourceLoading.h"
#include "Bridge.h"
#include "DeviceRemoved.h"
#include "DrawPath.h"
#include "FrameBoundary.h"
#include "ShimContext.h"
#include "ShimDevice.h"
#include "ShimObjects.h"

#include "util.h"

#include "../CommandList.h"
#include "../globals.h"
#include "../HackerContext.h"
#include "../HackerDevice.h"
#include "../Hunting.h"
#include "../FrameCapture.h"
#include "../IniHandler.h"
#include "../input.h"
#include "../Override.h"
#include "../vk/VkDrawPath.h"
#include "../vk/shim/VkShimBridge.h"
#include "../desktop/Channel.h"
#include "../webui/Runtime.h"

// Frame actions are run for one swap chain at a time, the first one that
// presents. Another only gets its turn when that one is gone.
static FramePresenter *presenting;
static bool resolution_known;
static PresentTimeline timeline;
static uint64_t last_frame_ticks;
static uint64_t present_serial;
static uint64_t pending_present;
static bool pending_post;
static CommandListPass pending_pass;
static bool pending_interrupted;
// While the boundary pass runs, which has no buffer of the swap chain to use
static bool boundary_commands;
static void invalidate_replay();
static void invalidate_snapshot();
// Mods that draw to the screen from [Present] count on the viewport the game
// left behind, which with D3D11 covers the back buffer by then. Here the game
// leaves nothing behind, so every frame starts out with this.
static D3D11_VIEWPORT viewport;

ID3D11Resource* Dx12ShimBackBuffer()
{
	return presenting && !boundary_commands ? presenting->back_buffer() : nullptr;
}

bool Dx12ShimPresentBufferUsable(const ShimResource *resource)
{
	return presenting && !boundary_commands && presenting->buffer_usable(resource);
}

void FramePresenterResized()
{
	if (presenting)
		presenting->window.clear();
	resolution_known = false;
	pending_present = 0;
	invalidate_replay();
	invalidate_snapshot();
}

void FramePresenterReleased(FramePresenter *presenter)
{
	if (presenting == presenter) {
		presenter->window.retire();
		FramePresenterResized();
		CurrentTransition.deferred_commands.clear();
		timeline = {};
		last_frame_ticks = 0;
		presenting = nullptr;
	}
}

void FramePresenterReplaced(FramePresenter *old, FramePresenter *replacement)
{
	if (presenting == old) {
		old->window.retire();
		FramePresenterResized();
		presenting = replacement;
	}
}

static bool begin(FramePresenter *presenter)
{
	if ((presenting && presenting != presenter) || !presenter->select_buffer(false))
		return false;
	if (!presenting || !(present_serial & 255))
		presenter->refresh_markers();
	presenting = presenter;
	UINT width, height;
	if (!resolution_known && presenter->resolution(width, height)) {
		resolution_known = true;
		viewport = {0, 0, (float)width, (float)height, D3D11_MIN_DEPTH, D3D11_MAX_DEPTH};
		if (G->mResolutionInfo.from == GetResolutionFrom::SWAP_CHAIN) {
			G->mResolutionInfo.width = width;
			G->mResolutionInfo.height = height;
			Dx12LogInfo("Got resolution from swap chain: %ix%i\n", width, height);
		}
	}
	return true;
}

// The presents frame generation adds repeat the [Present] of the game's frame
// as it ran: the variables it wrote, pre and post, are given back what they
// held before it, the pools it touched their slots, and the ini params what
// it saw. Whatever a repeat writes to variables, ini params and the slots of
// pools is undone after.
static VariableWriteLog frame_writes;
static PoolUndoLog frame_pools;
static std::vector<DirectX::XMFLOAT4> params_seen;
static CommandListFrame pre_frame, post_frame;
static WheelDeltas frame_wheel;
static bool present_seen_valid;
// Post of this present is still to go to frame_writes
static bool frame_writes_open;

// Whether [Present] and its post for the game's frame left the swap chain's
// buffers alone. Then running them again for a repeat would only do again to
// the same resources what they did, with nothing of it on the picture being
// presented, and the repeat leaves them out.
static bool present_left_buffers;
static bool picture_pending;

static void invalidate_replay()
{
	present_seen_valid = false;
	frame_writes_open = false;
	frame_writes.clear();
	frame_pools.clear();
	params_seen.clear();
}

static void upload_params()
{
	ID3D11Texture1D *texture = dx12_shim->hacker_device->mIniTexture;
	ID3D11DeviceContext1 *context = dx12_shim->hacker_context->GetPassThroughOrigContext1();
	D3D11_MAPPED_SUBRESOURCE mapped;

	if (texture && SUCCEEDED(context->Map(texture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
		memcpy(mapped.pData, G->iniParams.data(), sizeof(DirectX::XMFLOAT4) * G->iniParams.size());
		context->Unmap(texture, 0);
	}
}

// Command lists only upload the params when they change them
static void set_params(const std::vector<DirectX::XMFLOAT4> &params)
{
	size_t bytes = sizeof(DirectX::XMFLOAT4) * params.size();

	if (memcmp(G->iniParams.data(), params.data(), bytes)) {
		memcpy(G->iniParams.data(), params.data(), bytes);
		upload_params();
	}
}

static CommandListFrame command_list_frame()
{
	return {G->frame_no, G->gTime.load(std::memory_order_relaxed), G->gFrameTime};
}

// What [Present] reads of the game's frame, taken at its boundary: the values
// of all variables and of the local variables of [Present], the ini params,
// and the slots of pools and what custom resources refer to as they were
// before the boundary pass first changed them. For repeats this includes
// pools first accessed while presenting the original picture.
struct BoundarySnapshot {
	uint64_t number = 0;
	unsigned generation = 0;
	std::vector<std::pair<float*, float>> values;
	std::vector<DirectX::XMFLOAT4> params;
	PoolUndoLog pools;
	CustomResourceUndoLog resources;
	CommandListFrame pre{}, post{};
	WheelDeltas wheel;
	bool presented = false;
	bool left_buffers = false;
};
static BoundarySnapshot snapshot;
// Moved on with each time the configuration is read, which makes new
// variables, pools and command lists
static unsigned config_generation = 1;
static unsigned presentation_generation;
static bool present_has_presentation;
static unsigned locals_generation;
static std::vector<float*> present_locals;
// For CommandListFrame::limit_frame, apart from any FRAME_NUMBER
static unsigned presentation_serial = 0x80000000u;

// The last frame of the game that a source other than the DXGI presents
// reported, see FrameBoundary.h
static RenderFrameStamp boundary_stamp;
static uint64_t marker_ticks;
static uint64_t marker_id;
static FrameBoundarySource marker_source;
static bool marker_seen;
static bool boundary_deferred;
static uint64_t last_boundary_ticks;
// An input event at a boundary, for the timeout of hunting at the next present
static bool boundary_input_event;

static void invalidate_snapshot()
{
	snapshot.number = 0;
	snapshot.values.clear();
	snapshot.pools.clear();
	ReleaseCustomResourceStates(snapshot.resources);
}

static RenderFrameStamp external_boundary(uint64_t ticks)
{
	if (boundary_stamp.number && PresentTimeline::IsRecent(ticks, boundary_stamp.ticks))
		return boundary_stamp;
	return {};
}

static bool presentation_needed()
{
	if (presentation_generation != config_generation) {
		presentation_generation = config_generation;
		const CommandListCommand *first = nullptr;
		present_has_presentation = !CommandListIsFrameStateOnly(&G->present_command_list, &first)
			|| !CommandListIsFrameStateOnly(&G->post_present_command_list, &first);
		if (first)
			Dx12LogInfo("[Present] has commands that only run for the pictures presented, the first: %S\n", first->ini_line.c_str());
		else
			Dx12LogInfo("[Present] has no commands that only run for the pictures presented\n");
	}
	return present_has_presentation;
}

static bool frame_input_actions(HackerDevice *device)
{
	bool new_event;

	FrameCapture::Advance();

	if (G->hunting == HUNTING_MODE_ENABLED)
		UpdateHuntingBufferSelection(device);

	CriticalSectionGuard(&G->mCriticalSection);
	new_event = DispatchInputEvents(device);
	if (desktop_channel_enabled)
		new_event |= DesktopChannelInput(device);

	CurrentTransition.UpdatePresets(device);
	CurrentTransition.UpdateTransitions(device);
	new_event |= WebUI::Frame(device, presenting->window, dx12_mods_disabled);
	return new_event;
}

static void take_snapshot()
{
	if (locals_generation != config_generation) {
		locals_generation = config_generation;
		present_locals.clear();
		CommandListCollectLocalVariables(&G->present_command_list, present_locals);
		CommandListCollectLocalVariables(&G->post_present_command_list, present_locals);
	}
	snapshot.values.clear();
	snapshot.values.reserve(command_list_globals.size() + present_locals.size());
	for (auto &variable : command_list_globals)
		snapshot.values.emplace_back(&variable.second.fval, variable.second.fval);
	for (float *variable : present_locals)
		snapshot.values.emplace_back(variable, *variable);
	snapshot.params = G->iniParams;
	snapshot.pools.clear();
	ReleaseCustomResourceStates(snapshot.resources);
	snapshot.pre = command_list_frame();
	snapshot.wheel = presenting->window.take_wheel();
	snapshot.number = boundary_stamp.number;
	snapshot.generation = config_generation;
	snapshot.presented = false;
	snapshot.left_buffers = false;
}

// The end of a frame of the game, apart from the presents: what [Present]
// does to variables, ini params, pools and references happens here, once per
// frame and before the game records the next one. The commands that do more
// wait for the presentation pass.
static void boundary_pass(uint64_t ticks)
{
	const bool by_submission = VkModsCountsFrames();

	boundary_deferred = false;
	if (!by_submission && last_boundary_ticks)
		G->gFrameTime = (ticks - last_boundary_ticks) / 1'000'000.0f;
	last_boundary_ticks = ticks;
	G->gTime.store((ticks - G->ticks_at_launch) / 1'000'000.0f, std::memory_order_relaxed);

	if (!dx12_shim || !presenting || !presenting->usable()) {
		if (!by_submission)
			G->frame_no.fetch_add(1, std::memory_order_relaxed);
		snapshot.number = 0;
		return;
	}
	Profiling::Spike::Scope spike(Profiling::Spike::PRESENT_PASS, L"[Present] at the frame boundary");

	boundary_input_event |= frame_input_actions(dx12_shim->hacker_device);

	if (G->gConfigInitialized && !dx12_mods_disabled) {
		take_snapshot();
		boundary_commands = true;
		pool_undo_epoch++;
		pool_undo_log = &snapshot.pools;
		custom_resource_undo_log = &snapshot.resources;
		RunPresentCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, presenting->window,
			snapshot.wheel, &snapshot.pre, CommandListPass::BOUNDARY);
		ModAudio::Frame(dx12_shim->hacker_device);
		if (!by_submission)
			G->frame_no.fetch_add(1, std::memory_order_relaxed);
		snapshot.post = command_list_frame();
		RunCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, &G->post_present_command_list, NULL, true,
			&snapshot.post, CommandListPass::BOUNDARY);
		pool_undo_log = NULL;
		custom_resource_undo_log = NULL;
		boundary_commands = false;
	} else {
		snapshot.number = 0;
		if (!by_submission)
			G->frame_no.fetch_add(1, std::memory_order_relaxed);
	}

	dx12_shim->hacker_context->ResetCallCounters();
	presenting->frame_ended();
	Dx12DrawPathEngineRan();
}

void Dx12FrameBoundary(FrameBoundarySource source, uint64_t id)
{
	// A D3D11 game can make a D3D12 device before its first present, which
	// hooks the Reflex markers it then sets. HackerSwapChain::RunFrameActions
	// runs [Present] and counts its frames, so a boundary here would count
	// each frame twice. The native Vulkan backend has only the markers of
	// its own device.
	if ((ShimNative() && source != FrameBoundarySource::VULKAN_LATENCY_MARKER)
	    || (!dx12_shim && VkShimDeviceActive()) || Dx12IsD3D11Game())
		return;

	const uint64_t ticks = GetSystemTicks();

	if (source != FrameBoundarySource::VULKAN_PRESENT) {
		if (marker_seen && source != marker_source && PresentTimeline::IsRecent(ticks, marker_ticks))
			return;
		if (marker_seen && source == marker_source && id == marker_id)
			return;
		if (!marker_seen || source != marker_source)
			Dx12LogInfo("Frame boundaries from Reflex latency markers of the %s device\n",
				source == FrameBoundarySource::D3D_LATENCY_MARKER ? "D3D" : "Vulkan");
		marker_seen = true;
		marker_source = source;
		marker_id = id;
		marker_ticks = ticks;
	} else if (marker_seen && PresentTimeline::IsRecent(ticks, marker_ticks)) {
		return;
	}

	boundary_stamp = {boundary_stamp.number + 1, ticks};
	// Our present ran [Present] for the frame before, and its post is
	// still to run in Dx12PresentEnd. A present of the presentation pass
	// has nothing left to run there, and the game may be recording its next
	// frame while that present waits in DXGI.
	if (pending_present && pending_post) {
		boundary_deferred = true;
		return;
	}
	boundary_pass(ticks);
}

static void run_deferred_boundary()
{
	if (boundary_deferred && !pending_present)
		boundary_pass(GetSystemTicks());
}

static void run_present_list_for_frame()
{
	frame_writes.clear();
	frame_pools.clear();
	pool_undo_epoch++;
	params_seen = G->iniParams;
	pre_frame = command_list_frame();
	picture_pending = pending_pass == CommandListPass::BOUNDARY;
	frame_wheel = presenting->window.take_wheel();
	variable_write_log = &frame_writes;
	pool_undo_log = &frame_pools;
	RunPresentCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, presenting->window, frame_wheel, nullptr, pending_pass);
	variable_write_log = NULL;
	pool_undo_log = NULL;
	present_seen_valid = true;
	frame_writes_open = true;
	// A later repeat with an available back buffer can still run the GPU commands.
	present_left_buffers = pending_pass == CommandListPass::NORMAL && !presenting->buffer_used();
}

// A repeat leaves the variables, pools and ini params as the frame's post left
// them, the same as running [Present] again and undoing its writes
static void skip_present_list()
{
	static bool noted;

	InterlockedIncrement64(&dx12_stats.present_skips);
	if (!noted) {
		noted = true;
		Dx12LogInfo("Frame generation presents leave out [Present] where it does not use the swap chain's buffers\n");
	}
}

static void repeat_present_list()
{
	static VariableWriteLog repeat_writes;
	static PoolUndoLog pool_states;
	static std::vector<DirectX::XMFLOAT4> params_kept;
	Profiling::Spike::Scope spike(Profiling::Spike::PRESENT_PASS, L"[Present] of the game's frame run again");

	InterlockedIncrement64(&dx12_stats.present_reruns);

	repeat_writes.clear();
	pool_states.clear();
	pool_undo_epoch++;
	variable_write_log = &repeat_writes;
	pool_undo_log = &pool_states;

	// The first value noted for a variable is the one from before
	for (auto write = frame_writes.rbegin(); write != frame_writes.rend(); ++write) {
		LogVariableWrite(write->first);
		*write->first = write->second;
	}
	for (auto &pool : frame_pools) {
		pool.first->SaveStateForUndo();
		pool.first->RestoreState(pool.second);
	}
	params_kept = G->iniParams;
	set_params(params_seen);

	if (!++presentation_serial)
		presentation_serial = 0x80000000u;
	CommandListFrame pre = pre_frame, post = post_frame;
	pre.replay = post.replay = true;
	pre.first_picture = post.first_picture = std::exchange(picture_pending, false);
	const auto pass = pre.first_picture ? CommandListPass::PRESENTATION : CommandListPass::NORMAL;
	pre.limit_frame = post.limit_frame = presentation_serial;

	// Post right away too: the draws of the game must not see the
	// variables of the repeat, and the lock is let go of for the present.
	// What it sets free of resources, such as references, is kept.
	RunPresentCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, presenting->window, frame_wheel, &pre, pass);
	G->bb_is_upscaling_bb = !!G->SCREEN_UPSCALING && G->upscaling_command_list_using_explicit_bb_flip;
	RunCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, &G->post_present_command_list, NULL, true, &post, pass);

	variable_write_log = NULL;
	pool_undo_log = NULL;
	for (auto write = repeat_writes.rbegin(); write != repeat_writes.rend(); ++write)
		*write->first = write->second;
	for (auto pool = pool_states.rbegin(); pool != pool_states.rend(); ++pool)
		pool->first->RestoreState(pool->second);
	set_params(params_kept);
}

// [Present] for a picture presented apart from the boundary of the game's
// frame: run as it would have at the boundary, with the variables, ini params
// and pool slots of the snapshot, and undone after. What the commands that
// only this pass runs write to variables at the first picture of a frame is
// kept, so that it has its effect once per frame.
static void presentation_pass()
{
	static VariableWriteLog writes;
	static PoolUndoLog pools;
	static CustomResourceUndoLog resources, resources_kept;
	static std::vector<float*> keep;
	static ParamKeepLog keep_params;
	static std::vector<PresentationResource> keep_resources;
	static std::vector<std::pair<float*, float>> kept;
	static std::vector<DirectX::XMFLOAT4> params_kept;

	if (dx12_mods_disabled || !snapshot.number || snapshot.generation != config_generation
	    || snapshot.params.size() != G->iniParams.size() || !presentation_needed())
		return;
	if (snapshot.presented && snapshot.left_buffers) {
		skip_present_list();
		return;
	}
	Profiling::Spike::Scope spike(Profiling::Spike::PRESENT_PASS, L"[Present] for the picture presented");

	const bool first = !snapshot.presented;
	if (!first)
		InterlockedIncrement64(&dx12_stats.present_reruns);

	writes.clear();
	pools.clear();
	keep.clear();
	keep_params.clear();
	keep_resources.clear();
	kept.clear();
	pool_undo_epoch++;
	variable_write_log = &writes;
	pool_undo_log = &pools;
	custom_resource_undo_log = &resources;

	for (auto &value : snapshot.values) {
		if (*value.first != value.second) {
			LogVariableWrite(value.first);
			*value.first = value.second;
		}
	}
	for (auto &pool : snapshot.pools) {
		pool.first->SaveStateForUndo();
		pool.first->RestoreState(pool.second);
	}
	for (auto &resource : snapshot.resources) {
		SaveCustomResourceForUndo(resource.custom_resource);
		RestoreCustomResource(resource);
	}
	const size_t restored_pools = pools.size(), restored_resources = resources.size();
	params_kept = G->iniParams;
	set_params(snapshot.params);

	if (!++presentation_serial)
		presentation_serial = 0x80000000u;
	CommandListFrame pre = snapshot.pre, post = snapshot.post;
	pre.replay = post.replay = true;
	pre.first_picture = post.first_picture = first;
	pre.limit_frame = post.limit_frame = presentation_serial;
	variable_keep_log = first ? &keep : NULL;
	param_keep_log = first ? &keep_params : nullptr;
	custom_resource_keep_log = first ? &keep_resources : NULL;
	RunPresentCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, presenting->window,
		snapshot.wheel, &pre, CommandListPass::PRESENTATION);
	G->bb_is_upscaling_bb = !!G->SCREEN_UPSCALING && G->upscaling_command_list_using_explicit_bb_flip;
	RunCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, &G->post_present_command_list, NULL, true,
		&post, CommandListPass::PRESENTATION);
	variable_keep_log = NULL;
	param_keep_log = nullptr;
	custom_resource_keep_log = NULL;
	variable_write_log = NULL;
	pool_undo_log = NULL;
	custom_resource_undo_log = NULL;
	const bool left_buffers = !presenting->buffer_used();

	for (float *variable : keep)
		kept.emplace_back(variable, *variable);
	for (const auto &target : keep_resources) {
		// Even evicted keys must advance the FIFO in order. Their slots
		// already contain another binding, which belongs to a later write.
		if (target.pool_key != UINT32_MAX && target.resource->pool->GetSlotKey(target.resource->pool_index) != target.pool_key)
			resources_kept.emplace_back();
		else
			resources_kept.push_back(SaveCustomResourceState(target.resource));
	}
	for (auto write = writes.rbegin(); write != writes.rend(); ++write)
		*write->first = write->second;
	for (auto pool = pools.rbegin(); pool != pools.rend(); ++pool)
		pool->first->RestoreState(pool->second);
	for (auto resource = resources.rbegin(); resource != resources.rend(); ++resource)
		RestoreCustomResource(*resource);
	if (first && !left_buffers) {
		// A repeat must see the keys and bindings from before this picture
		// evicted them, even for pools the boundary pass never accessed.
		for (size_t i = restored_pools; i < pools.size(); ++i)
			snapshot.pools.push_back(std::move(pools[i]));
		for (size_t i = restored_resources; i < resources.size(); ++i) {
			if (resources[i].custom_resource->pool_index >= 0)
				snapshot.resources.push_back(std::exchange(resources[i], CustomResourceSavedState{}));
		}
	}
	ReleaseCustomResourceStates(resources);
	for (auto [index, component] : keep_params)
		params_kept[index].*component = G->iniParams[index].*component;
	set_params(params_kept);
	for (auto &variable : kept)
		*variable.first = variable.second;
	for (size_t i = 0; i < resources_kept.size(); ++i) {
		CustomResource *destination = keep_resources[i].Resolve();
		auto &state = resources_kept[i];
		if (state.custom_resource) {
			state.custom_resource = destination;
			RestoreCustomResource(state);
		}
	}
	ReleaseCustomResourceStates(resources_kept);

	if (first) {
		snapshot.presented = true;
		snapshot.left_buffers = left_buffers;
	}
	Dx12DrawPathEngineRan();
}

void FrameReloadConfig()
{
	config_generation++;
	invalidate_replay();
	invalidate_snapshot();
	const bool requested = G->gReloadConfigPending && !IniDx12HashesProvisional();
	if (!ReloadConfig(dx12_shim->hacker_device))
		return;
	++ShaderRecovery::generation;
	if (requested)
		++ShaderRecovery::explicit_reload;
	// Vulkan's pipeline filters also retain expressions from the previous command lists.
	Dx12DrawPathConfigReloaded();
	VkModsConfigReloaded();
	if (!ShimNative())
		Dx12WatchDevice(dx12_shim->device);
}

// HackerSwapChain::RunFrameActions without what needs a D3D11 swap chain:
// frame analysis. With external set, the boundary pass ran [Present] and the
// input of the game's frame.
static void frame_actions(bool frames_by_submission, bool external, uint64_t ticks)
{
	HackerDevice *device = dx12_shim->hacker_device;
	bool new_event;

	if (external) {
		invalidate_replay();
		new_event = boundary_input_event;
		boundary_input_event = false;
	} else {
		if (!frames_by_submission && last_frame_ticks)
			G->gFrameTime = (ticks - last_frame_ticks) / 1'000'000.0f;
		if (!dx12_mods_disabled)
			run_present_list_for_frame();
		else
			invalidate_replay();
		CurrentTransition.defer_gpu_commands = pending_pass == CommandListPass::BOUNDARY;
		new_event = frame_input_actions(device);
		CurrentTransition.defer_gpu_commands = false;
		if (!dx12_mods_disabled)
			ModAudio::Frame(device);
	}
	last_frame_ticks = ticks;

	VideoFrameEnd(nullptr);
	if (G->gReloadConfigPending)
		FrameReloadConfig();

	if (G->gConfigInitialized) {
		if (G->gTime.load(std::memory_order_relaxed) - G->gSettingsSaveTime > G->gSettingsAutoSaveInterval)
			SavePersistentSettingsInBackground();
	} else if (G->gTime.load(std::memory_order_relaxed) > G->gConfigInitializationDelay) {
		G->gConfigInitialized = true;
		FrameReloadConfig();
	}

	if (!external) {
		if (!frames_by_submission)
			G->frame_no.fetch_add(1, std::memory_order_relaxed);
		dx12_shim->hacker_context->ResetCallCounters();
	}

	if (G->hunting != HUNTING_MODE_ENABLED)
		return;

	if (new_event)
		G->huntTime = time(NULL);
}

uint64_t FramePresentBegin(FramePresenter *swap_chain, bool state_only)
{
	if (pending_present && swap_chain == presenting) {
		pending_interrupted = true;
		invalidate_replay();
		return 0;
	}
	bool active = begin(swap_chain);
	if (active) {
		run_deferred_boundary();
		pending_present = ++present_serial;
		pending_interrupted = false;
		pending_pass = state_only ? CommandListPass::BOUNDARY : CommandListPass::NORMAL;
		const uint64_t ticks = GetSystemTicks();
		const bool by_submission = !ShimNative() && VkModsFramesBySubmission(ticks);
		const RenderFrameStamp boundary = external_boundary(ticks);
		const bool external = boundary.number != 0;
		const PresentFrame frame = timeline.Classify(ticks, swap_chain->take_submitted_draws(), GetCurrentThreadId(), boundary);
		const bool new_frame = frame != PresentFrame::Repeat;
		// The presentation pass runs post together with [Present]
		pending_post = new_frame && !external;
		G->gTime.store((ticks - G->ticks_at_launch) / 1'000'000.0f, std::memory_order_relaxed);
		G->gSystemTickCount = ticks;
		G->gFPSCounter.Update(ticks);
		MaintainResourceFiles(dx12_shim->shim_device);

		if (resolution_known)
			dx12_shim->shim_context->RSSetViewports(1, &viewport);
		// A repeat may be the first present with a queue for an override's readback.
		if (!state_only && !CurrentTransition.deferred_commands.empty())
			CurrentTransition.RunDeferredCommands(dx12_shim->hacker_device);
		if (new_frame) {
			if (!dx12_mods_disabled)
				CustomShader::prepare_dxc_shaders();
			presenting->prepare_pipelines();
			frame_actions(by_submission, external, ticks);
		}
		if (dx12_mods_disabled)
			presenting->window.clear();
		if (!state_only && external) {
			presentation_pass();
		} else if (!state_only && !new_frame && !dx12_mods_disabled && present_seen_valid && params_seen.size() == G->iniParams.size()) {
			if (present_left_buffers)
				skip_present_list();
			else
				repeat_present_list();
		}

		Profiling::Spike::sample_mod_state();
		if (desktop_channel_enabled)
			DesktopChannelFrame(dx12_shim->hacker_device, NULL, (ShimNative() || vk_mods_active) ? DesktopProtocol::RENDER_VULKAN : DesktopProtocol::RENDER_D3D12);
		if (new_frame && G->hunting == HUNTING_MODE_ENABLED && difftime(time(NULL), G->huntTime) > 60) {
			CriticalSectionGuard(&G->mCriticalSection);
			TimeoutHuntingBuffers();
		}
		if (!state_only)
			FrameCapture::BeforeOverlay();
		if (!state_only && !G->suppress_overlay)
			Dx12DrawOverlay();
		G->suppress_overlay = false;

		presenting->frame_presented();
		if (new_frame && !external)
			presenting->frame_ended();
		swap_chain->submit(false);
		if (new_frame)
			FrameCapture::Presented();
		swap_chain->phase_buffer = UINT_MAX;
	}
	const uint64_t serial = active ? pending_present : 0;
	return serial;
}

void FramePresentEnd(FramePresenter *swap_chain, uint64_t serial, HRESULT result)
{
	if (!serial || serial != pending_present || swap_chain != presenting) {
		run_deferred_boundary();
		return;
	}
	pending_present = 0;
	if (FAILED(result) || pending_interrupted) {
		invalidate_replay();
	} else if (pending_post && !dx12_mods_disabled) {
		G->bb_is_upscaling_bb = !!G->SCREEN_UPSCALING && G->upscaling_command_list_using_explicit_bb_flip;
		if (!swap_chain->select_buffer(true)) {
			// Post commands can use the next back buffer and need its present queue.
			invalidate_replay();
		} else {
			post_frame = command_list_frame();
			variable_write_log = frame_writes_open ? &frame_writes : NULL;
			pool_undo_log = frame_writes_open ? &frame_pools : NULL;
			RunCommandList(dx12_shim->hacker_device, dx12_shim->hacker_context, &G->post_present_command_list, NULL, true, nullptr, pending_pass);
			variable_write_log = NULL;
			pool_undo_log = NULL;
			if (frame_writes_open && presenting->buffer_used())
				present_left_buffers = false;
		}
		frame_writes_open = false;
		Dx12DrawPathEngineRan();
		swap_chain->submit(true);
		swap_chain->phase_buffer = UINT_MAX;
	}
	run_deferred_boundary();
}
