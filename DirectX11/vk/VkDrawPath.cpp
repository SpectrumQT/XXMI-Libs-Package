#include "../ShaderRecords.h"
#include "VkBlockSpace.h"
#include "../ShaderStats.h"
#include "../ShaderRecovery.h"
#include "../RenderTrace.h"
#include "../lod/Program.h"
#include "VkDrawPath.h"
#include "VkTextureDHash.h"
#include "../FrameCapture.h"
#include "../desktop/Analysis.h"
#include "../desktop/Commands.h"
#include "../desktop/GpuFault.h"
#include <format>

#include <immintrin.h>
#include <DirectXTex.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Spirv.h"
#include "SpirvConvert.h"
#include "SpirvPatch.h"
#include "SpirvPatchCache.h"
#include "SpirvTools.h"
#include "VkDump.h"
#include "VkGpuTiming.h"
#include "VkPipelineCache.h"
#include "VkScope.h"

#include "../dx12/Bridge.h"
#include "../dx12/DeviceRemoved.h"
#include "../dx12/DrawPath.h"
#include "../dx12/FrameBoundary.h"
#include "../dx12/PresentTimeline.h"
#include "../dx12/ShimContext.h"
#include "../dx12/ShimDevice.h"
#include "../dx12/ShimObjects.h"
#include "shim/VkShimBridge.h"
#include "util.h"

#include "../globals.h"
#include "../HackerContext.h"
#include "../Hunting.h"
#include "../ResourceHash.h"
#include "../ShaderRegex.h"
#include "../ShaderDeclarations.h"

std::atomic<bool> vk_mods_active;

// Whether any draw could be of interest at all. Read without a lock by the
// threads recording, like wanted_generation, which changes when what was
// worked out for a pipeline no longer holds.
static volatile bool draw_path_active;
static volatile LONG wanted_generation = 1;
static std::atomic<bool> device_lost;
static std::shared_ptr<ShaderRecovery::Queue> shader_recovery;

// Why a draw was stopped for, see draw_is_boring
enum SlowReason {
	SLOW_SETTINGS,
	SLOW_LISTS,
	SLOW_INDEX_COUNT,
	SLOW_CONSTANTS,
	SLOW_REASONS
};

// What the time in the engine is told apart by for the report
enum TimedPart {
	// Telling it what the game has bound
	TIMED_ANSWERS,
	// Bringing what a mod draws with to the game's device
	TIMED_MOD_DRAWS,
	// and recording its draws
	TIMED_RECORDING,
	TIMED_PARTS
};

// Since the last report, with the lock of dx12/Bridge.h held
static struct {
	unsigned draws, skipped, mod_draws, mod_draws_failed;
	unsigned slow[SLOW_REASONS];
	unsigned regions_hashed, regions_checked, regions_unmapped, regions_uploaded;
	unsigned mirrored, mirrored_from_gpu;
	UINT64 mirrored_bytes;
	unsigned constants_shown, constants_read, constants_unmapped, constants_unbound, constants_made, constants_reused;
	// Bound to a shader of a mod as the buffer of the game itself
	unsigned constants_direct;
	UINT64 constants_bytes, constants_ticks;
	unsigned views_shown, views_missing;
	// Buffers of mods brought over for a shader of the game to read, of
	// which from the GPU, and what that took
	unsigned brought, brought_from_gpu, sets_made, submits_waited;
	// Submissions that had the GPU wait for the D3D12 device, not the thread
	unsigned submits_chained;
	// Submissions reading copies handed to the D3D12 device before them, and
	// those of them that waited for the copies
	unsigned submits_after_copies, submits_rewaited;
	UINT64 brought_bytes, submit_ticks;
	// Of those from the GPU, what never left it, see shared_buffers
	unsigned shared;
	UINT64 shared_bytes;
	// Of those, how often there was no memory for another shared buffer, and
	// how often one was given out again early then
	unsigned shared_over_budget, shared_tight;
	// What was looked at of the storage buffers of the game for a shader of
	// a mod, and what of it the D3D12 device had to be given
	UINT64 compared_bytes, uploaded_bytes, upload_ticks;
	// Of those, the times threads of their own read them, and how long the
	// submissions waited for them, see refresh_later
	unsigned refreshed_apart;
	UINT64 refresh_wait_ticks;
	unsigned variants_made, variants_failed;
	UINT64 variant_ticks;
	// Draws of mods that want a patched shader, with a texture where it has
	// one or not needing one, of which drawn with it, and why the others were
	// not: a shader or the pipeline was still being made, a texture was still
	// being brought, or it cannot be
	unsigned patch_wanted, patch_drawn, patch_shader_pending, patch_pipeline_pending, patch_texture_pending, patch_impossible;
	unsigned textures_made, textures_failed, textures_set, textures_shared;
	unsigned direct_buffers, direct_images;
	unsigned apart_draws, textures_shown;
	UINT64 textures_bytes;
	UINT64 wait_ticks, engine_ticks;
	UINT64 part_ticks[TIMED_PARTS];
	// Draws the engine was run for that it neither skipped nor drew for
	unsigned idle_draws;
	// Presents of the game's device, of which on another thread than the
	// draws were last submitted on, submissions with draws the engine was
	// shown and the frames counted by them, and such submissions of another
	// thread that were not
	unsigned presents, presents_apart, frame_submits, frames_counted, frames_unpresented, overlay_submits;
	// How many frames back the GPU was done with what mods were given, summed
	// over the frames, and submissions the fence of VkModsSubmitted could not
	// follow
	unsigned frames_behind, frames_over, fences_failed;
} stats;

// Submissions without such draws while something was yet to be brought for
// the draws recorded: not the game's, which would have been taken for it
static volatile LONG submits_apart;

// The frames the game has drawn, which what is kept for some frames is kept
// by: frame generation presents more often than that, see
// frames_by_submission
static volatile UINT mods_frame;

static UINT64 ticks()
{
	LARGE_INTEGER now;

	QueryPerformanceCounter(&now);
	return now.QuadPart;
}

struct Timed {
	int part;
	UINT64 start;

	Timed(int part) : part(part), start(G->vk_dump_hashes ? ticks() : 0) {}
	~Timed()
	{
		if (start)
			stats.part_ticks[part] += ticks() - start;
	}
};

// -----------------------------------------------------------------------------
// Shaders and pipelines

static int stage_of(VkShaderStageFlagBits stage)
{
	switch (stage) {
		case VK_SHADER_STAGE_VERTEX_BIT: return DX12_STAGE_VS;
		case VK_SHADER_STAGE_FRAGMENT_BIT: return DX12_STAGE_PS;
		case VK_SHADER_STAGE_GEOMETRY_BIT: return DX12_STAGE_GS;
		case VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT: return DX12_STAGE_HS;
		case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT: return DX12_STAGE_DS;
		case VK_SHADER_STAGE_COMPUTE_BIT: return DX12_STAGE_CS;
	}
	return -1;
}

// The vertex bindings kept track of, which are more than a mesh has streams
const UINT MAX_VBS = 16;
const UINT MAX_SETS = 8;
const UINT SCOPE_SRVS = 32;

// What a shader reads, by the register a D3D11 one would have it at. Vulkan
// has none for a mod to name it by, a shader says which binding of which
// descriptor set. So the uniform blocks of a stage are taken for its cb0, cb1
// and so on in the order the shader declares them, and the textures and
// buffers it only reads for its t0, t1 and so on likewise. That is where the
// mods of the game this was written for expect what they look for.
struct ShaderLayout {
	mutable std::shared_ptr<struct SpirvShaderPlan> patch_plans[DX12_STAGE_COUNT];
	// ShaderOverride keys are module hashes and cannot distinguish entry points.
	std::string single_entry;
	std::shared_ptr<const std::vector<uint32_t>> code;
	std::vector<SpirvBinding> cbs, views, outputs;
	UINT target_count{};
	UINT textures_by_set[MAX_SETS]{};
	UINT texture_sets{};
	// Which of the views the code samples, in the order it first does
	std::vector<uint8_t> sampled;
	std::vector<ShaderSample> samples;
	UINT discard_count{};
	// What the assembly of the shader would declare were it a D3D11 one,
	// for the patterns of the ShaderRegex sections
	std::string declarations;
	// The same as the engine has it of a D3D11 shader, once it asked. With
	// the lock of dx12/Bridge.h held.
	ShaderBindings *declared;
	// By Dx12ShaderStage, -1 if none
	int stage;
};

struct BlendTargets {
	std::array<VkFormat, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> formats{};
	UINT count = 0;
	UINT checked = 0, supported = 0;
};

// What a pipeline was created from, with everything it points at
struct PipelineRecipe {
	std::vector<std::unique_ptr<BYTE[]>> memory;
	VkGraphicsPipelineCreateInfo info;
	// Of the input layout the engine made of its vertex input, once it
	// did: see VkScopeLayoutHash
	volatile UINT64 layout_hash;
	bool dynamic_blend_constants = false;
	bool dynamic_blend_state = false;
	std::shared_ptr<BlendTargets> targets;
};

struct BlendOverride {
	std::array<VkPipelineColorBlendAttachmentState, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> attachments{};
	VkSampleMask sample_mask;
	bool coverage;
	bool logic_op;
	bool constants = false;

	bool operator==(const BlendOverride &other) const
	{
		return sample_mask == other.sample_mask && coverage == other.coverage && logic_op == other.logic_op
			&& !memcmp(attachments.data(), other.attachments.data(), sizeof(attachments));
	}
};

// The unpatched variant owns the canonical blend state for this vertex input.
// Patch jobs and their variants share that identity across different blend constants.
struct PipelineVariant {
	std::shared_ptr<ShaderRecovery::Ticket> retry;
	bool pink;
	UINT64 layout;
	UINT strides[MAX_VBS];
	std::shared_ptr<const BlendOverride> blend;
	VkPipeline pipeline;
	// A bit for each Dx12ShaderStage that has the patched shader
	UINT patched;
	bool original_layout;
	MaterialSlots materials;
	bool pending;
	UINT generation;
};

struct Pipeline {
	bool blended = false;
	VkPipeline handle;
	VkPipelineLayout pipeline_layout;
	VkRenderPass render_pass;
	std::vector<VkShaderModule> modules;
	// Read and changed with the shim lock, after registry publication.
	bool can_modify;
	// NULL if it could not be kept. This and the variants with
	// registry_lock held.
	std::shared_ptr<PipelineRecipe> recipe;
	std::vector<PipelineVariant> variants;
	// By Dx12ShaderStage, 0 where it has none
	UINT64 shaders[DX12_STAGE_COUNT];
	ShaderLayout *layouts[DX12_STAGE_COUNT];
	// The names of the entry points of those shaders it uses
	std::string entries[DX12_STAGE_COUNT];
	// The vertex bindings it was created with, if that is known: a bit for
	// each, and their strides
	bool vbs_known;
	bool triangle_list;
	UINT vbs, vbs_per_instance;
	UINT vb_strides[MAX_VBS];
	// Whether a draw with it is the engine's business, as of the
	// wanted_generation this was worked out for
	volatile LONG generation;
	volatile bool wanted;
	volatile UINT fix_stages;
	// What its command lists would do, see Dx12WorkOutFilter
	Dx12DrawFilter filter;
};

struct SeenShader {
	UINT64 hash;
	int stage;
};

static SRWLOCK registry_lock = SRWLOCK_INIT;
static std::unordered_map<VkShaderModule, UINT64> shader_modules;
// By hash, and kept: pipelines point at them
static std::unordered_map<UINT64, ShaderLayout*> shader_layouts;
struct ComputeShader {
	UINT64 hash;
	std::string entry;
	VkPipelineLayout layout = VK_NULL_HANDLE;
	VkPipeline variant = VK_NULL_HANDLE;
	bool attempted = false;
};
static std::unordered_map<VkPipeline, ComputeShader> compute_pipelines;
static std::unordered_map<VkPipeline, Pipeline*> pipelines;
static std::unordered_map<VkPipelineLayout, UINT64> retired_layout_epochs;
static std::atomic<bool> has_retired_layouts;
// A command buffer may be left pointing at the pipeline it had bound when
// that is destroyed, so these are never freed, only used again
static std::vector<Pipeline*> spare_pipelines;
// The variants of pipelines the game has destroyed, until the next frame
static std::vector<VkPipeline> dead_variants;
// For the report: pipelines kept to be made again, those that could not be,
// and the first structure met that is not known here
static unsigned recipes_kept, recipes_failed;
static volatile LONG recipe_unknown_structure;
// Every shader a pipeline was created with, in the order they turned up, and
// the stages each was seen for
static std::vector<SeenShader> seen_shaders;
static std::unordered_map<UINT64, UINT> seen_stages;

// The hashes of the [ShaderOverride] sections, as in dx12/DrawPath
static std::unordered_set<UINT64> wanted_hashes, fix_hashes, dispatch_hashes;
static std::atomic<bool> has_dispatches;
static SRWLOCK wanted_lock = SRWLOCK_INIT;
static unsigned seen_override_generation;
// With hunting enabled every draw is the engine's business
static std::atomic<bool> want_all;
// How many of seen_shaders the ShaderRegex sections have been linked to
static size_t linked_shaders;
// and how many of them a section took for what they declare
static size_t matched_shaders;

static void declare_view(ShaderDeclarations &declarations, UINT slot, const SpirvBinding &view)
{
	if (view.kind == SPIRV_SSBO)
		declarations.structured(slot, view.stride);
	else
		declarations.texture(slot, view.kind == SPIRV_TEXEL_BUFFER ? "buffer" : view.dim == 3 ? "texturecube"
			: view.dim == 2 ? "texture3d" : view.arrayed ? "texture2darray" : "texture2d");
}

// The position takes the first output of a vertex shader and the first
// input of a pixel shader. Locations name the registers that follow.
static void declare_as_d3d11(const SpirvInfo &info, ShaderLayout *layout)
{
	int stage = stage_of((VkShaderStageFlagBits)info.stage);
	std::vector<SpirvVarying> in = info.in, out = info.out;
	UINT samplers = 0, i;

	if (stage < 0)
		return;
	auto by_location = [](const SpirvVarying &a, const SpirvVarying &b) { return a.location < b.location; };
	std::sort(in.begin(), in.end(), by_location);
	std::sort(out.begin(), out.end(), by_location);

	ShaderDeclarations declarations(dx12_stage_names[stage]);
	for (i = 0; i < layout->cbs.size(); i++) {
		const auto &cb = layout->cbs[i];
		if (cb.used)
			declarations.constant_buffer(i, (cb.used + 15) / 16, cb.dynamic);
	}
	for (const SpirvBinding &binding : info.bindings) {
		if (binding.is_sampler())
			declarations.sampler(samplers++);
	}
	for (i = 0; i < layout->views.size(); i++)
		declare_view(declarations, i, layout->views[i]);
	if (stage == DX12_STAGE_PS)
		declarations.signature(false, true, 0, 15, true);
	for (const SpirvVarying &varying : in)
		declarations.signature(false, stage == DX12_STAGE_PS, varying.location + (stage == DX12_STAGE_PS),
			(1u << varying.components) - 1, false, varying.flat);
	if (stage == DX12_STAGE_VS)
		declarations.signature(true, false, 0, 15, true);
	for (const SpirvVarying &varying : out)
		declarations.signature(true, false, varying.location + (stage == DX12_STAGE_VS),
			(1u << varying.components) - 1, false);
	layout->declarations = declarations.finish();
}

static std::string entry_declarations(const ShaderLayout &layout, int stage, const ShaderFingerprint::Features &entry)
{
	using namespace ShaderFingerprint;
	// The shim assigns slots across the module. Filtering out inactive bindings must not renumber them.
	if (!layout.code)
		return {};
	SpirvInfo module;
	SpirvReflect(layout.code->data(), layout.code->size(), &module);
	if (!module.valid || module.entry_count < 2)
		return {};
	using Binding = std::pair<uint32_t, uint32_t>;
	std::map<Binding, const Resource *> active;
	std::set<Binding> samplers;
	for (const auto &resource : entry.resources) {
		if (resource.kind == Kind::Sampler)
			samplers.emplace(resource.space, resource.slot);
		else if (!active.emplace(std::pair{resource.space, resource.slot}, &resource).second)
			return {};
	}
	ShaderDeclarations declarations(dx12_stage_names[stage]);
	for (UINT i = 0; i < layout.cbs.size(); ++i) {
		const auto &cb = layout.cbs[i];
		auto it = active.find({cb.set, cb.binding});
		if (it != active.end() && it->second->kind == Kind::Constants && it->second->used)
			declarations.constant_buffer(i, (*it->second->used + 15) / 16, *it->second->dynamic);
	}
	std::set<Binding> seen;
	UINT slot = 0;
	for (const auto &binding : module.bindings) {
		const Binding key{binding.set, binding.binding};
		if (!seen.insert(key).second)
			return {};
		if (binding.is_sampler()) {
			if (samplers.contains(key))
				declarations.sampler(slot);
			++slot;
		}
	}
	for (UINT i = 0; i < layout.views.size(); ++i) {
		const auto &view = layout.views[i];
		auto it = active.find({view.set, view.binding});
		if (it != active.end() && it->second->kind == (view.kind == SPIRV_SSBO ? Kind::Structured : Kind::Texture))
			declare_view(declarations, i, view);
	}
	for (bool output : {false, true}) {
		const bool position = output ? stage == DX12_STAGE_VS : stage == DX12_STAGE_PS;
		const auto &fields = output ? entry.outputs : entry.inputs;
		if (position && std::ranges::contains(fields, "sv_position", &Interface::semantic))
			declarations.signature(output, !output, 0, 15, true);
		for (const auto &field : fields)
			if (field.location != UINT32_MAX)
				declarations.signature(output, !output && position, field.location + position, field.mask, false);
	}
	return declarations.finish();
}

static ShaderLayout* reflect_shader(const uint32_t *code, size_t bytes)
{
	ShaderLayout *layout = new ShaderLayout();
	SpirvInfo info;
	size_t i;
	int stage;

	SpirvReflect(code, bytes / sizeof(uint32_t), &info);
	stage = stage_of((VkShaderStageFlagBits)info.stage);
	std::vector<uint8_t> slots;
	if (stage == DX12_STAGE_PS && !info.samples.empty())
		slots.resize(info.bindings.size(), UINT8_MAX);
	for (const SpirvBinding &binding : info.bindings) {
		if (binding.kind == SPIRV_UBO)
			layout->cbs.push_back(binding);
		else if (binding.is_view()) {
			if (!slots.empty() && layout->views.size() < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT)
				slots[&binding - info.bindings.data()] = static_cast<uint8_t>(layout->views.size());
			layout->views.push_back(binding);
		} else if (binding.kind == SPIRV_SSBO || binding.kind == SPIRV_STORAGE_IMAGE)
			layout->outputs.push_back(binding);
	}
	if (G->vk_buffers_first && stage >= 0 && stage != DX12_STAGE_PS && stage != DX12_STAGE_CS) {
		std::stable_partition(layout->views.begin(), layout->views.end(),
			[](const SpirvBinding &view) { return view.kind == SPIRV_SSBO; });
	}
	if (stage == DX12_STAGE_PS) {
		layout->target_count = static_cast<UINT>(info.out.size());
		for (UINT slot = 0; slot < layout->views.size() && slot < SCOPE_SRVS; ++slot) {
			const auto &view = layout->views[slot];
			if ((view.kind == SPIRV_TEXTURE || view.kind == SPIRV_TEXTURE_SAMPLER) && view.set < MAX_SETS) {
				layout->textures_by_set[view.set] |= 1u << slot;
				layout->texture_sets |= 1u << view.set;
			}
		}
	}
	for (uint32_t sampled : info.sampled) {
		for (i = 0; i < layout->views.size() && i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; i++) {
			if (layout->views[i].set == info.bindings[sampled].set && layout->views[i].binding == info.bindings[sampled].binding
			    && layout->views[i].kind == info.bindings[sampled].kind)
				layout->sampled.push_back((uint8_t)i);
		}
	}
	layout->discard_count = info.discard_count;
	if (!slots.empty()) {
		for (const auto &sample : info.samples) {
			const uint32_t index = sample.binding;
			if (slots[index] == UINT8_MAX) {
				layout->samples.clear();
				break;
			}
			layout->samples.push_back({sample.discards, slots[index], sample.biased, -1, 0, sample.direct_outputs});
		}
	}
	layout->declared = NULL;
	layout->stage = stage;
	if (stage >= 0 && info.entry_count == 1)
		layout->single_entry = std::move(info.entry);
	declare_as_d3d11(info, layout);
	return layout;
}

std::string VkShaderDeclarations(const uint32_t *code, size_t bytes)
{
	ShaderLayout *layout = reflect_shader(code, bytes);
	std::string declarations = layout->declarations;

	delete layout;
	return declarations;
}

static ShaderLayout *module_layout(const VkShaderModuleCreateInfo *info)
{
	ShaderLayout *layout = reflect_shader(info->pCode, info->codeSize);
	// A module can be destroyed before a reload enables hunting.
	if (layout->stage >= 0)
		layout->code = std::make_shared<const std::vector<uint32_t>>(info->pCode, info->pCode + info->codeSize / sizeof(uint32_t));
	return layout;
}

std::shared_ptr<const std::vector<uint32_t>> VkShaderCode(UINT64 hash)
{
	AcquireSRWLockShared(&registry_lock);
	auto found = shader_layouts.find(hash);
	auto code = found == shader_layouts.end() ? nullptr : found->second->code;
	ReleaseSRWLockShared(&registry_lock);
	return code;
}

void VkModsShaderModule(VkShaderModule module, const VkShaderModuleCreateInfo *info)
{
	ShaderLayout *layout;
	UINT64 hash;
	bool known;

	if (!info || !info->pCode || !info->codeSize)
		return;
	hash = fnv_64_buf(info->pCode, info->codeSize);

	AcquireSRWLockExclusive(&registry_lock);
	shader_modules[module] = hash;
	known = !!shader_layouts.count(hash);
	ReleaseSRWLockExclusive(&registry_lock);
	if (known)
		return;

	layout = module_layout(info);
	AcquireSRWLockExclusive(&registry_lock);
	if (!shader_layouts.emplace(hash, layout).second)
		delete layout;
	ReleaseSRWLockExclusive(&registry_lock);
}

void VkModsForgetShaderModule(VkShaderModule module)
{
	AcquireSRWLockExclusive(&registry_lock);
	shader_modules.erase(module);
	ReleaseSRWLockExclusive(&registry_lock);
}

static const void* find_in_chain(const void *chain, VkStructureType type)
{
	const VkBaseInStructure *next = (const VkBaseInStructure*)chain;

	while (next && next->sType != type)
		next = next->pNext;
	return next;
}

template <typename T> static T* keep(PipelineRecipe *recipe, const T *from, size_t count = 1)
{
	BYTE *copy;

	if (!from || !count)
		return NULL;
	copy = new BYTE[count * sizeof(T)];
	memcpy(copy, from, count * sizeof(T));
	recipe->memory.emplace_back(copy);
	return (T*)copy;
}

// The structures a chain may have that are kept as they are
static const struct {
	VkStructureType type;
	size_t size;
} flat_structures[] = {
	{ VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR, sizeof(VkPipelineCreateFlags2CreateInfoKHR) },
	{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT, sizeof(VkPipelineRasterizationDepthClipStateCreateInfoEXT) },
	{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT, sizeof(VkPipelineRasterizationLineStateCreateInfoEXT) },
	{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT, sizeof(VkPipelineRasterizationProvokingVertexStateCreateInfoEXT) },
	{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT, sizeof(VkPipelineRasterizationConservativeStateCreateInfoEXT) },
	{ VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO, sizeof(VkPipelineTessellationDomainOriginStateCreateInfo) },
	{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_ADVANCED_STATE_CREATE_INFO_EXT, sizeof(VkPipelineColorBlendAdvancedStateCreateInfoEXT) },
	{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, sizeof(VkPipelineShaderStageRequiredSubgroupSizeCreateInfo) },
	{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT, sizeof(VkPipelineViewportDepthClipControlCreateInfoEXT) },
};

// False for a chain with something in it that is not known here
static bool keep_chain(PipelineRecipe *recipe, const void **chain)
{
	const VkBaseInStructure *next = (const VkBaseInStructure*)*chain;
	VkBaseInStructure *copy, *last = NULL;
	const void *first = NULL;

	for (; next; next = next->pNext) {
		copy = NULL;
		// Written to by the device
		if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO)
			continue;
		if (next->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
			VkPipelineRenderingCreateInfo *rendering = keep(recipe, (const VkPipelineRenderingCreateInfo*)next);

			rendering->pColorAttachmentFormats = keep(recipe, rendering->pColorAttachmentFormats, rendering->colorAttachmentCount);
			copy = (VkBaseInStructure*)rendering;
		}
		for (const auto &flat : flat_structures) {
			if (next->sType == flat.type)
				copy = (VkBaseInStructure*)keep(recipe, (const BYTE*)next, flat.size);
		}
		if (!copy) {
			InterlockedCompareExchange(&recipe_unknown_structure, next->sType, 0);
			return false;
		}

		copy->pNext = NULL;
		if (last)
			last->pNext = copy;
		else
			first = copy;
		last = copy;
	}

	*chain = first;
	return true;
}

static bool keep_recipe_parts(PipelineRecipe *recipe, const VkGraphicsPipelineCreateInfo *from)
{
	VkGraphicsPipelineCreateInfo *info = &recipe->info;
	bool dynamic_viewports = false, dynamic_scissors = false;
	VkPipelineShaderStageCreateInfo *stages;
	uint32_t i;

	*info = *from;
	// Made by itself, and not to be had only if it is there already
	info->flags &= ~(VK_PIPELINE_CREATE_DERIVATIVE_BIT | VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT
		| VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT);
	info->basePipelineHandle = VK_NULL_HANDLE;
	info->basePipelineIndex = -1;
	if (!keep_chain(recipe, &info->pNext))
		return false;
	if (!from->pStages || !from->stageCount || !from->pVertexInputState || !from->pInputAssemblyState || !from->pRasterizationState)
		return false;

	stages = keep(recipe, from->pStages, from->stageCount);
	info->pStages = stages;
	for (i = 0; i < from->stageCount; i++) {
		if (!stages[i].module || !stages[i].pName || !keep_chain(recipe, &stages[i].pNext))
			return false;
		stages[i].pName = keep(recipe, stages[i].pName, strlen(stages[i].pName) + 1);
		if (stages[i].pSpecializationInfo) {
			VkSpecializationInfo *constants = keep(recipe, stages[i].pSpecializationInfo);

			constants->pMapEntries = keep(recipe, constants->pMapEntries, constants->mapEntryCount);
			constants->pData = keep(recipe, (const BYTE*)constants->pData, constants->dataSize);
			stages[i].pSpecializationInfo = constants;
		}
	}

	VkPipelineVertexInputStateCreateInfo *input = keep(recipe, from->pVertexInputState);
	info->pVertexInputState = input;
	if (input->pNext)
		return false;
	input->pVertexBindingDescriptions = keep(recipe, input->pVertexBindingDescriptions, input->vertexBindingDescriptionCount);
	input->pVertexAttributeDescriptions = keep(recipe, input->pVertexAttributeDescriptions, input->vertexAttributeDescriptionCount);

	VkPipelineInputAssemblyStateCreateInfo *assembly = keep(recipe, from->pInputAssemblyState);
	info->pInputAssemblyState = assembly;
	if (assembly->pNext)
		return false;

	if (from->pTessellationState) {
		VkPipelineTessellationStateCreateInfo *tessellation = keep(recipe, from->pTessellationState);

		info->pTessellationState = tessellation;
		if (!keep_chain(recipe, &tessellation->pNext))
			return false;
	}

	VkPipelineRasterizationStateCreateInfo *raster = keep(recipe, from->pRasterizationState);
	info->pRasterizationState = raster;
	if (!keep_chain(recipe, &raster->pNext))
		return false;

	if (from->pDynamicState) {
		VkPipelineDynamicStateCreateInfo *dynamic = keep(recipe, from->pDynamicState);

		info->pDynamicState = dynamic;
		if (dynamic->pNext)
			return false;
		dynamic->pDynamicStates = keep(recipe, dynamic->pDynamicStates, dynamic->dynamicStateCount);
		for (i = 0; i < dynamic->dynamicStateCount; i++) {
			switch (dynamic->pDynamicStates[i]) {
				case VK_DYNAMIC_STATE_BLEND_CONSTANTS:
					recipe->dynamic_blend_constants = true;
					break;
				case VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT:
				case VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT:
				case VK_DYNAMIC_STATE_COLOR_BLEND_ADVANCED_EXT:
				case VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT:
				case VK_DYNAMIC_STATE_COLOR_WRITE_ENABLE_EXT:
				case VK_DYNAMIC_STATE_LOGIC_OP_ENABLE_EXT:
				case VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT:
				case VK_DYNAMIC_STATE_SAMPLE_MASK_EXT:
				case VK_DYNAMIC_STATE_RASTERIZATION_SAMPLES_EXT:
					recipe->dynamic_blend_state = true;
					break;
				case VK_DYNAMIC_STATE_VIEWPORT:
				case VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT:
					dynamic_viewports = true;
					break;
				case VK_DYNAMIC_STATE_SCISSOR:
				case VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT:
					dynamic_scissors = true;
					break;
				// The vertex input is not the pipeline's then
				case VK_DYNAMIC_STATE_VERTEX_INPUT_EXT:
				case VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE:
					return false;
			}
		}
	}

	if (from->pViewportState) {
		VkPipelineViewportStateCreateInfo *viewport = keep(recipe, from->pViewportState);

		info->pViewportState = viewport;
		if (!keep_chain(recipe, &viewport->pNext))
			return false;
		// Not looked at where they are set while the pipeline is bound
		viewport->pViewports = dynamic_viewports ? NULL : keep(recipe, viewport->pViewports, viewport->viewportCount);
		viewport->pScissors = dynamic_scissors ? NULL : keep(recipe, viewport->pScissors, viewport->scissorCount);
	}
	if (from->pMultisampleState) {
		VkPipelineMultisampleStateCreateInfo *multisample = keep(recipe, from->pMultisampleState);

		info->pMultisampleState = multisample;
		if (multisample->pNext)
			return false;
		multisample->pSampleMask = keep(recipe, multisample->pSampleMask, ((size_t)multisample->rasterizationSamples + 31) / 32);
	}
	if (from->pDepthStencilState) {
		VkPipelineDepthStencilStateCreateInfo *depth = keep(recipe, from->pDepthStencilState);

		info->pDepthStencilState = depth;
		if (depth->pNext)
			return false;
	}
	if (from->pColorBlendState) {
		VkPipelineColorBlendStateCreateInfo *blend = keep(recipe, from->pColorBlendState);

		info->pColorBlendState = blend;
		if (!keep_chain(recipe, &blend->pNext))
			return false;
		blend->pAttachments = keep(recipe, blend->pAttachments, blend->attachmentCount);
	}
	return true;
}

// A game need not give a valid pointer for a state its pipeline does not use
static bool keep_recipe(PipelineRecipe *recipe, const VkGraphicsPipelineCreateInfo *from)
{
	__try {
		return keep_recipe_parts(recipe, from);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
}

// With registry_lock held. A stage can supply SPIR-V inline without a module.
static UINT64 stage_hash(const VkPipelineShaderStageCreateInfo *stage)
{
	if (stage->module) {
		auto module = shader_modules.find(stage->module);
		return module == shader_modules.end() ? 0 : module->second;
	}
	auto code = (const VkShaderModuleCreateInfo*)find_in_chain(stage->pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
	if (!code || !code->pCode || !code->codeSize)
		return 0;
	UINT64 hash = fnv_64_buf(code->pCode, code->codeSize);
	if (!shader_layouts.count(hash))
		shader_layouts.emplace(hash, module_layout(code));
	return hash;
}

void VkModsComputePipeline(VkPipeline pipeline, const VkComputePipelineCreateInfo *info)
{
	AcquireSRWLockExclusive(&registry_lock);
	const auto hash = stage_hash(&info->stage);
	auto &shader = compute_pipelines[pipeline];
	shader = {hash, info->stage.pName ? info->stage.pName : ""};
	if (!info->pNext && !info->stage.pNext && !info->stage.pSpecializationInfo && !info->flags && !info->stage.flags)
		shader.layout = info->layout;
	ReleaseSRWLockExclusive(&registry_lock);
	if (ShaderRecords::enabled.load(std::memory_order_relaxed) && hash && info->stage.pName)
		if (auto code = VkShaderCode(hash))
			ShaderRecords::Observe(hash, *code, "cs", info->stage.pName);
	if (hash) {
		AcquireSRWLockExclusive(&registry_lock);
		auto &stages = seen_stages[hash];
		if (!(stages & (1u << DX12_STAGE_CS))) {
			stages |= 1u << DX12_STAGE_CS;
			seen_shaders.push_back({hash, DX12_STAGE_CS});
		}
		ReleaseSRWLockExclusive(&registry_lock);
	}
}

static std::shared_ptr<BlendTargets> pipeline_targets(VkRenderPass pass);

void VkModsGraphicsPipeline(VkPipeline pipeline, const VkGraphicsPipelineCreateInfo *info)
{
	const VkGraphicsPipelineLibraryCreateInfoEXT *library = (const VkGraphicsPipelineLibraryCreateInfoEXT*)
		find_in_chain(info->pNext, VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT);
	// A part of a pipeline only has to have valid pointers for what it is of
	bool has_shaders = !library || (library->flags & (VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT
		| VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT));
	// What a pipeline linked from libraries is created with leaves out what
	// the libraries have
	const VkPipelineLibraryCreateInfoKHR *linked = (const VkPipelineLibraryCreateInfoKHR*)
		find_in_chain(info->pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR);
	const VkPipelineCreateFlags2CreateInfoKHR *flags2 = (const VkPipelineCreateFlags2CreateInfoKHR*)
		find_in_chain(info->pNext, VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR);
	// Its draws read descriptors from buffers, not from the sets a draw of a
	// mod is given
	const bool descriptor_buffer = flags2 ? !!(flags2->flags & VK_PIPELINE_CREATE_2_DESCRIPTOR_BUFFER_BIT_EXT)
		: !!(info->flags & VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT);
	const VkPipelineVertexInputStateCreateInfo *input = linked
		|| (library && !(library->flags & VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT))
		? NULL : info->pVertexInputState;
	// The library a linked pipeline has its vertex bindings from
	const Pipeline *vertex_part = NULL;
	UINT64 shaders[DX12_STAGE_COUNT] = {};
	ShaderLayout *layouts[DX12_STAGE_COUNT] = {};
	const char *entries[DX12_STAGE_COUNT] = {};
	std::shared_ptr<PipelineRecipe> recipe;
	Pipeline *entry;
	uint32_t i;
	int stage;

	if (!library && !linked) {
		recipe = std::make_shared<PipelineRecipe>();
		if (!keep_recipe(recipe.get(), info))
			recipe.reset();
	}

	AcquireSRWLockExclusive(&registry_lock);
	if (recipe) {
		recipe->targets = pipeline_targets(info->renderPass);
		recipes_kept++;
	} else
		recipes_failed++;

	for (i = 0; has_shaders && info->pStages && i < info->stageCount; i++) {
		const VkPipelineShaderStageCreateInfo *created = &info->pStages[i];

		stage = stage_of(created->stage);
		if (stage < 0)
			continue;
		entries[stage] = created->pName;

		shaders[stage] = stage_hash(created);

		if (shaders[stage]) {
			auto layout = shader_layouts.find(shaders[stage]);

			if (layout != shader_layouts.end())
				layouts[stage] = layout->second;
		}
	}

	for (i = 0; linked && linked->pLibraries && i < linked->libraryCount; i++) {
		auto part = pipelines.find(linked->pLibraries[i]);
		if (part == pipelines.end())
			continue;
		if (!vertex_part && part->second->vbs_known)
			vertex_part = part->second;
		for (stage = 0; stage < DX12_STAGE_COUNT; stage++) {
			if (shaders[stage] || !part->second->shaders[stage])
				continue;
			shaders[stage] = part->second->shaders[stage];
			layouts[stage] = part->second->layouts[stage];
			entries[stage] = part->second->entries[stage].c_str();
		}
	}

	if (spare_pipelines.empty()) {
		entry = new Pipeline();
	} else {
		entry = spare_pipelines.back();
		spare_pipelines.pop_back();
	}
	entry->handle = pipeline;
	entry->pipeline_layout = info->layout;
	entry->render_pass = info->renderPass;
	entry->modules.clear();
	for (i = 0; has_shaders && info->pStages && i < info->stageCount; i++) {
		if (info->pStages[i].module)
			entry->modules.push_back(info->pStages[i].module);
	}
	entry->can_modify = !descriptor_buffer;
	entry->recipe = recipe;
	if (recipe && recipe->info.pColorBlendState) {
		auto *blend = recipe->info.pColorBlendState;
		entry->blended = blend->attachmentCount && blend->pAttachments && blend->pAttachments[0].blendEnable;
	}
	memcpy(entry->shaders, shaders, sizeof(shaders));
	memcpy(entry->layouts, layouts, sizeof(layouts));
	for (stage = 0; stage < DX12_STAGE_COUNT; stage++)
		entry->entries[stage] = entries[stage] ? entries[stage] : "";
	entry->vbs = 0;
	entry->vbs_per_instance = 0;
	entry->triangle_list = recipe && recipe->info.pInputAssemblyState &&
		recipe->info.pInputAssemblyState->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	// Set while the pipeline is bound instead, the pointer is not looked at
	for (i = 0; input && info->pDynamicState && i < info->pDynamicState->dynamicStateCount; i++) {
		if (info->pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY)
			entry->triangle_list = false;
		if (info->pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_VERTEX_INPUT_EXT
		    || info->pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE)
			input = NULL;
	}
	for (i = 0; input && i < input->vertexBindingDescriptionCount; i++) {
		const VkVertexInputBindingDescription *binding = &input->pVertexBindingDescriptions[i];

		if (binding->binding >= MAX_VBS) {
			input = NULL;
			break;
		}
		entry->vbs |= 1u << binding->binding;
		if (binding->inputRate != VK_VERTEX_INPUT_RATE_VERTEX)
			entry->vbs_per_instance |= 1u << binding->binding;
		entry->vb_strides[binding->binding] = binding->stride;
	}
	entry->vbs_known = !!input;
	if (vertex_part) {
		entry->vbs = vertex_part->vbs;
		entry->vbs_per_instance = vertex_part->vbs_per_instance;
		entry->triangle_list = vertex_part->triangle_list;
		memcpy(entry->vb_strides, vertex_part->vb_strides, sizeof(entry->vb_strides));
		entry->vbs_known = true;
	}
	InterlockedExchange(&entry->filter.generation, 0);
	entry->generation = 0;
	entry->wanted = false;
	pipelines[pipeline] = entry;

	if (ShaderRecords::enabled.load(std::memory_order_relaxed)) {
		ReleaseSRWLockExclusive(&registry_lock);
		for (int index = 0; index < DX12_STAGE_COUNT; ++index)
			if (layouts[index] && layouts[index]->code && !entry->entries[index].empty())
				ShaderRecords::Observe(shaders[index], *layouts[index]->code, dx12_stage_names[index], entry->entries[index]);
		AcquireSRWLockExclusive(&registry_lock);
	}
	// Present consumes each hash and stage once, including negative matches.
	for (int index = 0; index < DX12_STAGE_COUNT; ++index) {
		if (!shaders[index])
			continue;
		auto &stages = seen_stages[shaders[index]];
		if (!(stages & (1u << index))) {
			stages |= 1u << index;
			seen_shaders.push_back({ shaders[index], index });
		}
	}
	ReleaseSRWLockExclusive(&registry_lock);
}

uint32_t VkObserveExistingShaders(std::stop_token stop)
{
	std::set<std::tuple<UINT64, int, std::string>> entries;
	AcquireSRWLockShared(&registry_lock);
	for (const auto &[handle, pipeline] : pipelines)
		for (int stage = 0; stage < DX12_STAGE_COUNT; ++stage)
			if (pipeline->shaders[stage] && !pipeline->entries[stage].empty())
				entries.emplace(pipeline->shaders[stage], stage, pipeline->entries[stage]);
	for (const auto &[handle, shader] : compute_pipelines)
		if (shader.hash && !shader.entry.empty())
			entries.emplace(shader.hash, DX12_STAGE_CS, shader.entry);
	ReleaseSRWLockShared(&registry_lock);
	uint32_t missing = 0;
	for (const auto &[hash, stage, entry] : entries) {
		if (stop.stop_requested())
			break;
		if (auto code = VkShaderCode(hash))
			ShaderRecords::Observe(hash, *code, dx12_stage_names[stage], entry);
		else
			++missing;
	}
	return missing;
}

void VkModsForgetPipeline(VkPipeline pipeline)
{
	AcquireSRWLockExclusive(&registry_lock);
	auto found = pipelines.find(pipeline);
	if (found != pipelines.end()) {
		for (const PipelineVariant &variant : found->second->variants) {
			if (variant.pipeline)
				dead_variants.push_back(variant.pipeline);
		}
		found->second->variants.clear();
		found->second->recipe.reset();
		spare_pipelines.push_back(found->second);
		pipelines.erase(found);
	} else if (auto compute = compute_pipelines.extract(pipeline); compute && compute.mapped().variant)
		dead_variants.push_back(compute.mapped().variant);
	ReleaseSRWLockExclusive(&registry_lock);
}

void VkModsRetirePipelineObject(VkObjectType type, uint64_t handle)
{
	if (!handle)
		return;
	// A draw may already have copied a recipe or bound-layout state. Wait
	// for it before retiring the handle, and keep later draws on the game path.
	AcquireSRWLockExclusive(&vk_variant_build_lock);
	Dx12ShimLock();
	AcquireSRWLockExclusive(&registry_lock);
	if (type == VK_OBJECT_TYPE_PIPELINE_LAYOUT) {
		for (auto &[pipeline, shader] : compute_pipelines)
			if (shader.layout == (VkPipelineLayout)handle)
				shader.layout = VK_NULL_HANDLE;
		retired_layout_epochs[(VkPipelineLayout)handle]++;
		has_retired_layouts = true;
	}
	for (const auto &entry : pipelines) {
		Pipeline *pipeline = entry.second;
		bool uses = type == VK_OBJECT_TYPE_PIPELINE_LAYOUT && pipeline->pipeline_layout == (VkPipelineLayout)handle;
		uses |= type == VK_OBJECT_TYPE_RENDER_PASS && pipeline->render_pass == (VkRenderPass)handle;
		if (type == VK_OBJECT_TYPE_SHADER_MODULE)
			uses |= std::find(pipeline->modules.begin(), pipeline->modules.end(), (VkShaderModule)handle) != pipeline->modules.end();
		if (uses) {
			pipeline->can_modify = false;
			pipeline->recipe.reset();
		}
	}
	ReleaseSRWLockExclusive(&registry_lock);
	Dx12ShimUnlock();
	ReleaseSRWLockExclusive(&vk_variant_build_lock);
}

// What the game's pipeline layouts are made of, and the one of ours made of
// each for the configuration of patch_generation. With registry_lock held.
struct GameLayout {
	std::shared_ptr<ShaderRecovery::Ticket> retry;
	std::vector<VkDescriptorSetLayout> sets;
	std::vector<VkPushConstantRange> push;
	VkPipelineLayoutCreateFlags flags;
	VkPipelineLayout extended;
	UINT generation;
};

static std::unordered_map<VkPipelineLayout, GameLayout> game_layouts;

// Objects of ours that a command buffer may still have been recorded with,
// until the GPU is done with the frame. With registry_lock held.
struct RetiredObject {
	VkObjectType type;
	uint64_t handle;
	UINT frame;
};

static std::vector<RetiredObject> retired_objects;

static void retire_object(VkObjectType type, uint64_t handle)
{
	if (handle)
		retired_objects.push_back({ type, handle, mods_frame });
}

void VkModsPipelineLayout(VkPipelineLayout layout, const VkPipelineLayoutCreateInfo *info)
{
	GameLayout made = {};

	if (!info)
		return;
	made.sets.assign(info->pSetLayouts, info->pSetLayouts + info->setLayoutCount);
	made.push.assign(info->pPushConstantRanges, info->pPushConstantRanges + info->pushConstantRangeCount);
	made.flags = info->flags;
	AcquireSRWLockExclusive(&registry_lock);
	auto found = game_layouts.find(layout);
	if (found != game_layouts.end())
		retire_object(VK_OBJECT_TYPE_PIPELINE_LAYOUT, (uint64_t)found->second.extended);
	game_layouts[layout] = made;
	ReleaseSRWLockExclusive(&registry_lock);
}

void VkModsForgetPipelineLayout(VkPipelineLayout layout)
{
	AcquireSRWLockExclusive(&registry_lock);
	auto found = game_layouts.find(layout);
	if (found != game_layouts.end()) {
		retire_object(VK_OBJECT_TYPE_PIPELINE_LAYOUT, (uint64_t)found->second.extended);
		game_layouts.erase(found);
	}
	ReleaseSRWLockExclusive(&registry_lock);
}

static bool pipeline_wanted(Pipeline *pipeline)
{
	LONG generation = wanted_generation;
	bool wanted;
	int stage;

	if (pipeline->generation == generation)
		return pipeline->wanted;

	wanted = want_all;
	UINT fixes = 0;
	if (!wanted || ShaderRecords::fixes) {
		AcquireSRWLockShared(&wanted_lock);
		for (stage = 0; stage < DX12_STAGE_COUNT; stage++)
			wanted |= pipeline->shaders[stage] && wanted_hashes.count(pipeline->shaders[stage]);
		if (!fix_hashes.empty())
			for (int index = 0; index < DX12_STAGE_CS; ++index)
				if (fix_hashes.contains(pipeline->shaders[index]))
					fixes |= 1u << index;
		ReleaseSRWLockShared(&wanted_lock);
	}

	// Whoever reads the generation finds the answer that goes with it
	pipeline->fix_stages = fixes;
	pipeline->wanted = wanted;
	MemoryBarrier();
	pipeline->generation = generation;
	return wanted;
}

// -----------------------------------------------------------------------------
// Buffers, and the memory behind them

struct Buffer {
	UINT64 serial;
	VkDeviceSize size;
	VkBufferUsageFlags usage;
	VkDeviceMemory memory;
	VkDeviceSize memory_offset;
};

struct Mapping {
	const BYTE *data;
	VkDeviceSize offset, size;
};

struct Allocation {
	VkDevice device;
	uint32_t type;
	VkDeviceSize size;
	// By the game, which is how what it holds can have been written by the
	// CPU
	bool mapped;
};

// A buffer with no other usage than these is not written by the GPU, so what
// it holds is what the CPU wrote
const VkBufferUsageFlags GPU_READ_ONLY_USAGE = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT
	| VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT
	| VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;

// Held while mapped memory is read, which keeps it from being unmapped
static SRWLOCK memory_lock = SRWLOCK_INIT;
static std::unordered_map<VkBuffer, Buffer> buffers;
static std::unordered_map<VkDeviceMemory, Mapping> mappings;
static std::unordered_map<VkDeviceMemory, Allocation> allocations;

// See VkModsMapLock. Taken before memory_lock.
static SRWLOCK map_locks[64];

// A game with its meshes in a few large buffers writes those through memory
// it keeps mapped, and nothing tells when it does: the place of a mesh that
// was unloaded is given to another. So a region that was hashed is looked at
// again once every frame it is asked about, by a few bytes from across it
// that are compared with what was there when it was hashed, and hashed again
// if those differ. Every so many frames it is hashed again regardless, for
// the change those bytes would not show.
const UINT REGION_SAMPLES = 4;
const UINT REGION_SAMPLE_BYTES = 16;
const UINT REGION_REHASH_FRAMES = 600;

// A write to an index buffer a command buffer records, see VkModsCopyBuffer
enum IndexWriteKind { INDEX_COPY, INDEX_UPDATE, INDEX_FILL };

struct IndexWrite {
	IndexWriteKind kind;
	VkBuffer dst;
	VkDeviceSize offset, bytes;
	VkBuffer src;
	VkDeviceSize src_offset;
	// Of an update, whose data the command buffer keeps from when it is
	// recorded
	uint32_t hash;
};

// Whether the writes a command buffer recorded before a draw touch a region
// of its indices, which they have not written yet when the draw is recorded:
// what the region holds then is not what the draw reads. With the hash the
// last of them leaves, where that is an update of exactly the region, else 0.
static bool written_before(const std::vector<IndexWrite> *writes, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize bytes,
		uint32_t *hash)
{
	bool touched = false;

	if (!writes)
		return false;
	for (const IndexWrite &write : *writes) {
		if (write.dst != buffer || write.offset >= offset + bytes || write.offset + write.bytes <= offset)
			continue;
		touched = true;
		*hash = write.kind == INDEX_UPDATE && write.offset == offset && write.bytes == bytes ? write.hash : 0;
	}
	return touched;
}

struct Region {
	uint64_t lod_generation;
	uint32_t hash;
	bool hashed;
	UINT hashed_frame, checked_frame;
	BYTE samples[REGION_SAMPLES * REGION_SAMPLE_BYTES];
	UINT component_vertices;
};

// A buffer of the game as the engine is given it
struct PublishedBuffer {
	ShimBuffer *object;
	// By offset and size
	std::map<std::pair<VkDeviceSize, UINT>, Region> regions;
};

// With the lock of dx12/Bridge.h held
// A binding needs its own identity for GetRegionHash when one buffer is
// simultaneously bound at multiple offsets. MAX_VBS denotes the index binding.
static std::unordered_map<VkBuffer, std::map<UINT, PublishedBuffer>> published;
// The buffers destroyed since anything was published, which may be on
// whatever thread. With dead_lock held, which is not memory_lock: that is held
// for as long as the bones take to read.
static std::vector<VkBuffer> dead_buffers;
static SRWLOCK dead_lock = SRWLOCK_INIT;
static volatile bool any_published;

static void forget_uploads(VkBuffer buffer);

// A handle may be allocated again with the same value. Collisions can
// cause an extra lookup, but cannot make an older allocation current.
static std::atomic_uint &resource_stamp(uintptr_t handle)
{
	static std::atomic_uint stamps[4096];
	return stamps[(handle * 0x9e3779b97f4a7c15ull) >> 52];
}

void VkModsBufferCreated(VkBuffer buffer, const VkBufferCreateInfo *info)
{
	++resource_stamp((uintptr_t)buffer);
	Buffer created = {};

	created.size = info->size;
	created.usage = info->usage;

	forget_uploads(buffer);
	AcquireSRWLockExclusive(&memory_lock);
	static UINT64 serial;
	created.serial = ++serial;
	buffers[buffer] = created;
	ReleaseSRWLockExclusive(&memory_lock);
}

void VkModsBufferBound(VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
	AcquireSRWLockExclusive(&memory_lock);
	auto found = buffers.find(buffer);
	if (found != buffers.end()) {
		found->second.memory = memory;
		found->second.memory_offset = offset;
	}
	ReleaseSRWLockExclusive(&memory_lock);
}

void VkModsForgetBuffer(VkBuffer buffer)
{
	// Before it leaves buffers, so that one made with the handle after is never
	// taken for it
	if (any_published) {
		AcquireSRWLockExclusive(&dead_lock);
		dead_buffers.push_back(buffer);
		ReleaseSRWLockExclusive(&dead_lock);
	}
	AcquireSRWLockExclusive(&memory_lock);
	buffers.erase(buffer);
	ReleaseSRWLockExclusive(&memory_lock);
	forget_uploads(buffer);
}

void VkModsMemoryMapped(VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, void *data)
{
	Mapping mapping = { (const BYTE*)data, offset, size };

	AcquireSRWLockExclusive(&memory_lock);
	mappings[memory] = mapping;
	auto allocation = allocations.find(memory);
	if (data && allocation != allocations.end())
		allocation->second.mapped = true;
	ReleaseSRWLockExclusive(&memory_lock);
}

void VkModsMemoryUnmapped(VkDeviceMemory memory)
{
	AcquireSRWLockExclusive(&memory_lock);
	mappings.erase(memory);
	ReleaseSRWLockExclusive(&memory_lock);
}

void VkModsMemoryAllocated(VkDevice device, VkDeviceMemory memory, const VkMemoryAllocateInfo *info)
{
	AcquireSRWLockExclusive(&memory_lock);
	allocations[memory] = { device, info->memoryTypeIndex, info->allocationSize, false };
	ReleaseSRWLockExclusive(&memory_lock);
}

void VkModsMemoryFreed(VkDeviceMemory memory)
{
	AcquireSRWLockExclusive(&memory_lock);
	mappings.erase(memory);
	allocations.erase(memory);
	ReleaseSRWLockExclusive(&memory_lock);
}

SRWLOCK* VkModsMapLock(VkDeviceMemory memory)
{
	return &map_locks[((UINT64)(uintptr_t)memory * 0x9e3779b97f4a7c15ull) >> 58];
}

// With the lock of dx12/Bridge.h held, before anything is looked up in
// published: the handle of a buffer that is gone may be another's by now
static void forget_dead_constants(VkBuffer buffer);
static void forget_region_memos(const std::vector<VkBuffer> &gone);
static bool uploaded_hash(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize bytes, uint32_t *hash);

static void forget_dead_buffers()
{
	std::vector<VkBuffer> dead;

	if (!any_published)
		return;

	AcquireSRWLockExclusive(&dead_lock);
	dead.swap(dead_buffers);
	ReleaseSRWLockExclusive(&dead_lock);

	for (VkBuffer buffer : dead) {
		forget_dead_constants(buffer);
		auto found = published.find(buffer);
		if (found == published.end())
			continue;
		for (auto &[slot, binding] : found->second)
			binding.object->Release();
		published.erase(found);
	}
	if (!dead.empty())
		forget_region_memos(dead);
}

// With memory_lock held. NULL if the game does not have the bytes mapped.
static const BYTE* mapped_bytes(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize bytes, bool require_read_only = false)
{
	VkDeviceSize start;

	auto info = buffers.find(buffer);
	if (info == buffers.end() || !info->second.memory || offset > info->second.size || bytes > info->second.size - offset ||
	    (require_read_only && (info->second.usage & ~GPU_READ_ONLY_USAGE)))
		return NULL;

	auto mapping = mappings.find(info->second.memory);
	start = info->second.memory_offset + offset;
	if (mapping == mappings.end() || !mapping->second.data || start < mapping->second.offset
	    || (mapping->second.size != VK_WHOLE_SIZE && start + bytes > mapping->second.offset + mapping->second.size))
		return NULL;

	return mapping->second.data + (start - mapping->second.offset);
}

// The memory is read the way copy_mapped reads it, which takes the samples
// from where a load of that kind can be: the multiple of their size before
// where they would be, or the first one within the region
static void take_samples(const BYTE *data, UINT bytes, BYTE *samples)
{
	const BYTE *at;
	UINT i;

	memset(samples, 0, REGION_SAMPLES * REGION_SAMPLE_BYTES);
	if (bytes < REGION_SAMPLE_BYTES * 2) {
		memcpy(samples, data, bytes);
		return;
	}
	for (i = 0; i < REGION_SAMPLES; i++) {
		at = data + (UINT64)(bytes - REGION_SAMPLE_BYTES) * i / (REGION_SAMPLES - 1);
		at = (const BYTE*)((size_t)at & ~(size_t)(REGION_SAMPLE_BYTES - 1));
		if (at < data)
			at += REGION_SAMPLE_BYTES;
		_mm_storeu_si128((__m128i*)(samples + i * REGION_SAMPLE_BYTES), _mm_stream_load_si128((__m128i*)at));
	}
}

// Most draws that have the index count of some section have other indices
// than any section is for, and the engine would be run for each only to find
// that out. What region_hash last found of a region is kept here as well, for
// the threads recording to go by themselves: where the samples are still what
// they were, the hash is, and a hash no section has needs no engine.
const UINT REGION_MEMOS = 1 << 13;

struct RegionMemo {
	// Odd while it is written, which is with the lock of dx12/Bridge.h held
	volatile LONG sequence;
	VkBuffer buffer;
	VkDeviceSize offset;
	UINT bytes;
	uint32_t hash;
	UINT hashed_frame;
	BYTE samples[REGION_SAMPLES * REGION_SAMPLE_BYTES];
};

static RegionMemo region_memos[REGION_MEMOS];

static RegionMemo* region_memo(VkBuffer buffer, VkDeviceSize offset, UINT bytes)
{
	UINT64 key = ((UINT64)buffer ^ (offset * 0x9e3779b97f4a7c15ull) ^ ((UINT64)bytes << 32)) * 0xff51afd7ed558ccdull;

	return &region_memos[key >> 51];
}

static void remember_region(VkBuffer buffer, VkDeviceSize offset, UINT bytes, const Region *region)
{
	RegionMemo *memo = region_memo(buffer, offset, bytes);

	if (memo->buffer == buffer && memo->offset == offset && memo->bytes == bytes && memo->hash == region->hash
	    && memo->hashed_frame == region->hashed_frame)
		return;

	InterlockedIncrement(&memo->sequence);
	memo->buffer = buffer;
	memo->offset = offset;
	memo->bytes = bytes;
	memo->hash = region->hash;
	memo->hashed_frame = region->hashed_frame;
	memcpy(memo->samples, region->samples, sizeof(memo->samples));
	InterlockedIncrement(&memo->sequence);
}

static void forget_region_memos(const std::vector<VkBuffer> &gone)
{
	for (RegionMemo &memo : region_memos) {
		if (!memo.buffer || std::find(gone.begin(), gone.end(), memo.buffer) == gone.end())
			continue;
		InterlockedIncrement(&memo.sequence);
		memo.buffer = VK_NULL_HANDLE;
		InterlockedIncrement(&memo.sequence);
	}
}

// 0 if there is no telling. writes: what the command buffer of the draw
// recorded before it.
static uint32_t region_hash(VkBuffer buffer, PublishedBuffer *entry, VkDeviceSize offset, UINT bytes,
		const std::vector<IndexWrite> *writes, uint64_t lod_generation = 0)
{
	Profiling::Spike::Scope spike(Profiling::Spike::VK_REGION_HASH);
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_VK_REGION_HASH);
	Region *region;
	BYTE samples[sizeof(region->samples)];
	UINT frame = mods_frame;
	const BYTE *data;
	uint32_t hash;

	if (written_before(writes, buffer, offset, bytes, &hash))
		return hash;

	region = &entry->regions[std::make_pair(offset, bytes)];
	if (region->hashed && region->checked_frame == frame && (!lod_generation || lod_generation == region->lod_generation)) {
		remember_region(buffer, offset, bytes, region);
		return region->hash;
	}

	AcquireSRWLockShared(&memory_lock);

	data = mapped_bytes(buffer, offset, bytes);
	if (!data) {
		ReleaseSRWLockShared(&memory_lock);
		if (uploaded_hash(buffer, offset, bytes, &hash)) {
			stats.regions_uploaded++;
			return hash;
		}
		stats.regions_unmapped++;
		return 0;
	}

	take_samples(data, bytes, samples);
	if (!region->hashed || memcmp(samples, region->samples, sizeof(samples))
	    || frame - region->hashed_frame >= REGION_REHASH_FRAMES) {
		const auto current = Dx12Crc32cWriteCombined(0, data, bytes);
		if (region->hashed && current != region->hash)
			region->component_vertices = 0;
		region->hash = current;
		region->lod_generation = 0;
		spike.add_bytes(bytes);
		region->hashed = true;
		// Not all of them in the same frame
		region->hashed_frame = frame - (UINT)(offset >> 4) % (REGION_REHASH_FRAMES / 4);
		memcpy(region->samples, samples, sizeof(samples));
		stats.regions_hashed++;
	} else {
		stats.regions_checked++;
	}
	if (lod_generation && region->lod_generation != lod_generation) {
		LodSnapshots::capture(region->hash, data, bytes);
		region->lod_generation = lod_generation;
	}

	ReleaseSRWLockShared(&memory_lock);

	region->checked_frame = frame;
	remember_region(buffer, offset, bytes, region);
	return region->hash;
}

// What the engine keeps of a resource it is to know
static void register_buffer(ShimBuffer *object, uint32_t hash)
{
	// Has the engine's record of the object removed along with it
	new ResourceReleaseTracker(object);

	EnterCriticalSectionPretty(&G->mResourcesLock);
	ResourceHandleInfo *handle = &G->mResources[object];
	handle->type = D3D11_RESOURCE_DIMENSION_BUFFER;
	handle->untracked_generation = GetUntrackedCommandGeneration();
	handle->hash = hash;
	handle->orig_hash = hash;
	handle->data_hash = 0;
	handle->texture_override_candidates_valid = false;
	LeaveCriticalSection(&G->mResourcesLock);
	// The address may be that of a buffer released since
	ForgetTextureOverrideMiss(object);
}

static ShimBuffer* new_game_buffer(VkDeviceSize size, const D3D11_BUFFER_DESC &desc)
{
	auto *object = new ShimBuffer();
	object->r.dimension = D3D11_RESOURCE_DIMENSION_BUFFER;
	object->r.desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	object->r.desc.Width = size;
	object->r.foreign = true;
	object->mDesc = desc;
	return object;
}

static PublishedBuffer* publish_buffer(VkBuffer buffer, UINT slot)
{
	VkDeviceSize size = 0;

	auto found = published.find(buffer);
	if (found != published.end()) {
		auto binding = found->second.find(slot);
		if (binding != found->second.end())
			return &binding->second;
	}

	AcquireSRWLockShared(&memory_lock);
	auto info = buffers.find(buffer);
	if (info != buffers.end())
		size = info->second.size;
	any_published = true;
	ReleaseSRWLockShared(&memory_lock);
	if (!size)
		return NULL;

	D3D11_BUFFER_DESC desc = {};
	desc.ByteWidth = (UINT)min(size, (VkDeviceSize)UINT_MAX);
	desc.BindFlags = slot == MAX_VBS ? D3D11_BIND_INDEX_BUFFER : D3D11_BIND_VERTEX_BUFFER;
	auto *object = new_game_buffer(size, desc);
	register_buffer(object, 0);

	PublishedBuffer *entry = &published[buffer][slot];
	entry->object = object;
	return entry;
}

// -----------------------------------------------------------------------------
// The constant buffers of the game
//
// A uniform block a draw reads is some bytes of a buffer the game writes
// through mapped memory, other ones for every draw. A storage buffer is the
// same with a stride, and is shown as a structured buffer with a view. The engine is given them
// as a constant buffer of the shim that has those bytes for its contents, like
// one a mod would have filled itself: a mod can read values from it, take the
// hash of a part or bind it elsewhere, also to a shader of its own that runs
// on the D3D12 device. There is one for every place and size asked about, for
// as long as the game keeps drawing with that.
//
// Most that are asked about are only asked how large they are, and reading
// all of them took longer than everything else. The engine and the shim read
// the pages needed by each request. Once a frame at most: the game
// is taken to have written what a draw reads before recording the draw, and
// not to write there again before the frame is done.

// Frames one is kept for without a draw asking for it
const UINT CONSTANTS_KEEP_FRAMES = 4;

struct PublishedConstants {
	ShimBuffer *object;
	// Of a storage buffer
	ID3D11ShaderResourceView *srv;
	UINT used_frame;
	bool shown;
};

typedef std::tuple<VkBuffer, VkDeviceSize, UINT, UINT> ConstantsKey;

// By buffer, offset, size and the stride of a storage buffer, with the lock
// of dx12/Bridge.h held
static std::map<ConstantsKey, PublishedConstants> published_constants;

// The game moves its constants through a ring buffer, so most offsets are new
// every frame and a buffer of the shim was made for each. Those forgotten that
// nothing else holds are kept here, by size and stride, to be published again
// for another offset, and released after CONSTANTS_POOL_FRAMES unused.
struct PooledConstants {
	ShimBuffer *object;
	ID3D11ShaderResourceView *srv;
	UINT frame;
};
const UINT CONSTANTS_POOL_FRAMES = 16;
static std::map<std::pair<UINT, UINT>, std::vector<PooledConstants>> constants_pool;

// Where the shadow of one is read from, and the pages of it that have been
const UINT SHADOW_PAGE = 4096;

struct VkBufferBinding {};

struct ConstantsSource {
	ConstantsKey key;
	std::weak_ptr<VkBufferBinding> binding;
	std::vector<bool> pages;
	UINT pages_left;
	// Of one with a resource, the pages the resource does not have as the
	// shadow has them. Empty until the resource was given any, see
	// VkScopeUploadShadow.
	std::vector<BYTE> stale;
};

static std::unordered_map<ShimResource*, ConstantsSource> constants_sources;

// The references of a view, and of a resource to its views, are the only ones
// besides this file's
static bool held_here_alone(ShimBuffer *object, ID3D11ShaderResourceView *srv)
{
	LONG views = 0;

	if (srv) {
		srv->AddRef();
		if (srv->Release() != 1)
			return false;
		views = 1;
	}
	return object->mRef == 1 + views;
}

static void forget_constants(std::map<ConstantsKey, PublishedConstants>::iterator *entry, bool keep)
{
	ShimBuffer *object = (*entry)->second.object;
	ID3D11ShaderResourceView *srv = (*entry)->second.srv;
	const ConstantsKey &key = (*entry)->first;

	VkScopeFinishRefresh(&object->r);
	// A mod may keep it
	object->r.shadow_pending = false;
	auto source = constants_sources.find(&object->r);
	// An incomplete upload can be retried from the retained, fully populated shadow.
	object->r.upload_pending = object->r.upload_pending && !source->second.binding.expired();
	constants_sources.erase(source);
	if (keep && !object->r.foreign && held_here_alone(object, srv)) {
		constants_pool[std::make_pair(std::get<2>(key), std::get<3>(key))].push_back({ object, srv, mods_frame });
	} else {
		if (srv)
			srv->Release();
		object->Release();
	}
	*entry = published_constants.erase(*entry);
}

static void release_pooled_constants(bool all)
{
	UINT frame = mods_frame;

	for (auto i = constants_pool.begin(); i != constants_pool.end();) {
		std::vector<PooledConstants> &pooled = i->second;
		size_t old = 0;

		// Oldest first, as they were put there
		while (old < pooled.size() && (all || frame - pooled[old].frame > CONSTANTS_POOL_FRAMES))
			old++;
		for (size_t j = 0; j < old; j++) {
			if (pooled[j].srv)
				pooled[j].srv->Release();
			pooled[j].object->Release();
		}
		pooled.erase(pooled.begin(), pooled.begin() + old);
		if (pooled.empty())
			i = constants_pool.erase(i);
		else
			++i;
	}
}

static void forget_dead_constants(VkBuffer buffer)
{
	auto i = published_constants.lower_bound(std::make_tuple(buffer, (VkDeviceSize)0, 0u, 0u));

	while (i != published_constants.end() && std::get<0>(i->first) == buffer)
		forget_constants(&i, true);
}

static void forget_unused_constants(bool all)
{
	Profiling::Spike::Scope spike(Profiling::Spike::VK_FORGET_CONSTANTS);
	UINT frame = mods_frame;

	for (auto i = published_constants.begin(); i != published_constants.end();) {
		if (all || frame - i->second.used_frame > CONSTANTS_KEEP_FRAMES)
			forget_constants(&i, !all);
		else
			++i;
	}
	release_pooled_constants(all);
}

// From where a part of copy_mapped is worth a thread of its own, and how many
// there are
const size_t COPY_THREAD_BYTES = 1 << 20;
const size_t COPY_THREADS = 4;

// src is aligned to 32 bytes, and bytes a multiple of 32
static void copy_mapped_wide(BYTE *dst, const BYTE *src, size_t bytes)
{
	for (; bytes; dst += 32, src += 32, bytes -= 32)
		_mm256_storeu_si256((__m256i*)dst, _mm256_stream_load_si256((const __m256i*)src));
	_mm256_zeroupper();
}

// What a thread does of something large: the part from one place to another
typedef void (*CopyJob)(void *context, size_t from, size_t to);

// The threads that take the parts of a large copy. They are kept: starting
// one in a game takes about as long as the copy it is for. Whoever copies has
// the lock of dx12/Bridge.h, so there is one copy at a time.
static struct CopyWorker {
	HANDLE thread, start, done;
	CopyJob job;
	void *context;
	size_t from, to;
} copy_workers[COPY_THREADS - 1];

static DWORD WINAPI copy_worker(void *argument)
{
	CopyWorker *worker = (CopyWorker*)argument;

	for (;;) {
		WaitForSingleObject(worker->start, INFINITE);
		worker->job(worker->context, worker->from, worker->to);
		SetEvent(worker->done);
	}
}

static bool start_workers(CopyWorker *workers, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++) {
		workers[i].start = CreateEvent(NULL, FALSE, FALSE, NULL);
		workers[i].done = CreateEvent(NULL, FALSE, FALSE, NULL);
		workers[i].thread = workers[i].start && workers[i].done ? CreateThread(NULL, 0, copy_worker, &workers[i], 0, NULL) : NULL;
		// Those started stay idle
		if (!workers[i].thread)
			return false;
	}
	return true;
}

static bool start_copy_workers()
{
	static bool tried, started;

	if (!tried) {
		tried = true;
		started = start_workers(copy_workers, ARRAYSIZE(copy_workers));
	}
	return started;
}

// Splits [first, first + count) at multiples of unit relative to first.
static void run_in_parts(CopyJob job, void *context, size_t count, size_t unit, size_t first = 0)
{
	size_t part = count / COPY_THREADS / unit * unit, i;

	if (!part || !start_copy_workers()) {
		job(context, first, first + count);
		return;
	}
	for (i = 0; i < COPY_THREADS - 1; i++) {
		copy_workers[i].job = job;
		copy_workers[i].context = context;
		copy_workers[i].from = first + i * part;
		copy_workers[i].to = first + (i + 1) * part;
		SetEvent(copy_workers[i].start);
	}
	job(context, first + i * part, first + count);
	for (CopyWorker &worker : copy_workers)
		WaitForSingleObject(worker.done, INFINITE);
}

struct WideCopy {
	BYTE *dst;
	const BYTE *src;
};

static void wide_copy_job(void *context, size_t from, size_t to)
{
	const WideCopy *copy = (const WideCopy*)context;

	copy_mapped_wide(copy->dst + from, copy->src + from, to - from);
}

// The memory a device lets be mapped is write combined as a rule, which takes
// hundreds of times as long to read the ordinary way as it does like this.
// Memory of the GPU itself is slower still, and what is read of that is the
// largest there is to read: several megabytes of bones every frame. Wider
// loads and more threads each make up for a part of it.
static void copy_mapped(BYTE *dst, const BYTE *src, size_t bytes)
{
	static const bool wide = !!IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE);
	size_t head = min(bytes, (32 - ((size_t)src & 31)) & 31);
	WideCopy copy;
	size_t body;

	if (!wide) {
		head = min(bytes, (16 - ((size_t)src & 15)) & 15);
		memcpy(dst, src, head);
		for (dst += head, src += head, bytes -= head; bytes >= 16; dst += 16, src += 16, bytes -= 16)
			_mm_storeu_si128((__m128i*)dst, _mm_stream_load_si128((__m128i*)src));
		memcpy(dst, src, bytes);
		return;
	}

	memcpy(dst, src, head);
	dst += head;
	src += head;
	bytes -= head;
	body = bytes & ~(size_t)31;

	if (body >= COPY_THREAD_BYTES * 2) {
		copy = { dst, src };
		run_in_parts(wide_copy_job, &copy, body, 32);
	} else {
		copy_mapped_wide(dst, src, body);
	}
	memcpy(dst + body, src + body, bytes - body);
}

// What the game has there now, zeroes if it no longer has it mapped. With the
// lock of dx12/Bridge.h held, as everything is that runs the engine.
static void read_constants(BYTE *dst, VkBuffer buffer, VkDeviceSize offset, size_t bytes)
{
	Profiling::Spike::Scope spike(Profiling::Spike::VK_CONSTANT_READ);
	UINT64 start = G->vk_dump_hashes ? ticks() : 0;
	const BYTE *data;

	AcquireSRWLockShared(&memory_lock);
	data = mapped_bytes(buffer, offset, bytes);
	if (data) {
		copy_mapped(dst, data, bytes);
		spike.add_bytes(bytes);
	} else
		memset(dst, 0, bytes);
	ReleaseSRWLockShared(&memory_lock);

	stats.constants_read++;
	stats.constants_bytes += bytes;
	if (start)
		stats.constants_ticks += ticks() - start;
}

void VkScopeFillShadow(ShimResource *resource, UINT64 offset, UINT64 size)
{
	ConstantsSource *source;
	UINT bytes, page, start;
	bool read = false;

	VkScopeFinishRefresh(resource);
	auto found = constants_sources.find(resource);
	if (found == constants_sources.end()) {
		resource->shadow_pending = false;
		return;
	}
	Profiling::Spike::Scope spike(Profiling::Spike::VK_SHADOW_FILL);
	source = &found->second;
	bytes = std::get<2>(source->key);
	const UINT block = std::get<3>(source->key) ? SHADOW_PAGE : 256;
	if (!size || offset >= bytes)
		return;
	size = min(size, bytes - offset);

	for (page = (UINT)(offset / block); (UINT64)page * block < offset + size;) {
		if (source->pages[page]) {
			page++;
			continue;
		}
		// With those after it in one go: a large read is a faster one
		start = page * block;
		for (; (UINT64)page * block < offset + size && !source->pages[page]; page++) {
			source->pages[page] = true;
			source->pages_left--;
		}
		UINT end = min(page * block, bytes);
		read_constants(resource->shadow.data() + start, std::get<0>(source->key), std::get<1>(source->key) + start,
			end - start);
		if (!source->stale.empty())
			memset(&source->stale[start / SHADOW_PAGE], 1, (end + SHADOW_PAGE - 1) / SHADOW_PAGE - start / SHADOW_PAGE);
		read = true;
	}
	if (read)
		resource->version++;
	if (!source->pages_left)
		resource->shadow_pending = false;
}

// The bones of everything the game draws are megabytes that a shader of a mod
// reads a few of, where nothing tells which. The resource of the D3D12 device
// that shader reads has what it was given the frame before, and most of that
// is what the game still has: so the pages are compared with the shadow as
// they are read, and the resource is given those that are not the same.

// The pages given to the resource in one piece at most. A larger piece has
// Dx12ShimUpload make a buffer for it alone.
const UINT UPLOAD_RUN_PAGES = 256;
// Up to this many pages that are as they were go along with those around them
// that are not, for fewer pieces
const UINT UPLOAD_GAP_PAGES = 4;

struct Refresh {
	BYTE *shadow;
	const BYTE *data;
	UINT bytes;
	const std::vector<bool> *read;
	BYTE *stale;
};

// For the pages from one to another that have not been read this frame
static void refresh_job(void *context, size_t from, size_t to)
{
	Profiling::Spike::Scope spike(Profiling::Spike::VK_REFRESH);
	const Refresh *refresh = (const Refresh*)context;
	__declspec(align(32)) BYTE now[SHADOW_PAGE];
	size_t page, start, size;

	for (page = from; page < to; page++) {
		if ((*refresh->read)[page])
			continue;
		start = page * SHADOW_PAGE;
		size = min((size_t)SHADOW_PAGE, refresh->bytes - start);
		copy_mapped(now, refresh->data + start, size);
		spike.add_bytes(size);
		if (!memcmp(now, refresh->shadow + start, size))
			continue;
		memcpy(refresh->shadow + start, now, size);
		refresh->stale[page] = 1;
	}
}

// Workers retain mapped pages when a GPU copy is unavailable. D3D12 needs
// the changed pages on its early list.
static struct Refreshing {
	ShimResource *resource;
	// What it had, and the state it starts the submission in
	ID3D12Resource *target;
	D3D12_RESOURCE_STATES state;
	ConstantsKey key;
	UINT bytes, pages;
	// The pages that had been read this frame before, which are not read again
	std::vector<bool> read;
	BYTE *stale;
	// The workers whose done event was taken, from the first
	size_t finished;
} refreshing;
static CopyWorker refresh_workers[COPY_THREADS];

// Waits at most timeout for each
static bool refresh_workers_done(DWORD timeout)
{
	while (refreshing.finished < ARRAYSIZE(refresh_workers)
	    && WaitForSingleObject(refresh_workers[refreshing.finished].done, timeout) == WAIT_OBJECT_0)
		refreshing.finished++;
	return refreshing.finished == ARRAYSIZE(refresh_workers);
}

// The pages read with memory_lock held at a time: the game's threads that
// create buffers or map memory wait for it
const size_t REFRESH_LOCKED_PAGES = 16;

static void refresh_part(void *context, size_t from, size_t to)
{
	Refresh refresh = { refreshing.resource->shadow.data(), NULL, refreshing.bytes, &refreshing.read, refreshing.stale };
	size_t page, end;

	for (; from < to; from = end) {
		end = min(to, from + REFRESH_LOCKED_PAGES);
		AcquireSRWLockShared(&memory_lock);
		refresh.data = mapped_bytes(std::get<0>(refreshing.key), std::get<1>(refreshing.key), refreshing.bytes);
		if (refresh.data) {
			refresh_job(&refresh, from, end);
		} else {
			for (page = from; page < end; page++) {
				if (refreshing.read[page])
					continue;
				memset(refresh.shadow + page * SHADOW_PAGE, 0, min((size_t)SHADOW_PAGE, (size_t)refreshing.bytes - page * SHADOW_PAGE));
				refreshing.stale[page] = 1;
			}
		}
		ReleaseSRWLockShared(&memory_lock);
	}
}

static bool refresh_later(ShimResource *resource, ConstantsSource *source, const std::vector<bool> &read, UINT bytes, UINT pages)
{
	static bool tried, started;
	size_t part, i;

	if (refreshing.resource || (!resource->vk && (!resource->resource || resource->touched_epoch == dx12_shim_epoch))
	    || bytes < COPY_THREAD_BYTES * 2 || pages < ARRAYSIZE(refresh_workers))
		return false;
	if (!tried) {
		tried = true;
		started = start_workers(refresh_workers, ARRAYSIZE(refresh_workers));
		Dx12ShimBeforeSubmit(VkScopeFinishRefresh);
	}
	if (!started)
		return false;

	if (!resource->vk) {
		// An early upload must not precede older deferred writes.
		if (!Dx12ShimEarlyList() || !resource->deferred_writes.empty() || !Dx12ShimUseResource(resource))
			return false;
		refreshing.target = resource->resource;
		refreshing.target->AddRef();
		refreshing.state = resource->state;
	}
	refreshing.resource = resource;
	refreshing.key = source->key;
	refreshing.bytes = bytes;
	refreshing.pages = pages;
	refreshing.read = read;
	refreshing.stale = source->stale.data();
	refreshing.finished = 0;

	part = pages / ARRAYSIZE(refresh_workers);
	for (i = 0; i < ARRAYSIZE(refresh_workers); i++) {
		refresh_workers[i].job = refresh_part;
		refresh_workers[i].context = NULL;
		refresh_workers[i].from = i * part;
		refresh_workers[i].to = i + 1 == ARRAYSIZE(refresh_workers) ? pages : (i + 1) * part;
		SetEvent(refresh_workers[i].start);
	}
	// ShimReadShadow must wait for the workers.
	resource->shadow_pending = true;
	return true;
}

void VkScopeFinishRefresh()
{
	ShimResource *resource = refreshing.resource;
	ConstantsSource *source;
	D3D12_RESOURCE_BARRIER barrier = {};
	ID3D12GraphicsCommandList *list;
	ID3D12Resource *upload_buffer;
	UINT64 upload_offset, start_ticks;
	UINT page, first, last, start, size;
	bool copied = false;
	BYTE *upload;

	if (!resource)
		return;
	start_ticks = G->vk_dump_hashes ? ticks() : 0;
	{
		Profiling::Spike::Scope spike(Profiling::Spike::VK_REFRESH_WAIT);
		refresh_workers_done(INFINITE);
	}
	refreshing.resource = NULL;
	resource->shadow_pending = false;
	if (start_ticks)
		stats.refresh_wait_ticks += ticks() - start_ticks;
	if (!refreshing.target)
		return;
	Profiling::Spike::Scope spike(Profiling::Spike::VK_REFRESH_UPLOAD);

	list = Dx12ShimEarlyList();
	resource->upload_pending = !list;
	source = &constants_sources[resource];
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = refreshing.target;
	barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	barrier.Transition.StateBefore = refreshing.state;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;

	for (page = 0; list && page < refreshing.pages;) {
		if (!source->stale[page]) {
			page++;
			continue;
		}
		first = last = page;
		for (; page < refreshing.pages && page - first < UPLOAD_RUN_PAGES && page - last <= UPLOAD_GAP_PAGES; page++) {
			if (source->stale[page])
				last = page;
		}
		page = last + 1;
		start = first * SHADOW_PAGE;
		size = min(page * SHADOW_PAGE, refreshing.bytes) - start;
		// The rest is left for the next time it is asked for
		upload = Dx12ShimUpload(size, 16, &upload_buffer, &upload_offset, NULL);
		if (!upload) {
			resource->upload_pending = true;
			break;
		}
		memcpy(upload, resource->shadow.data() + start, size);
		if (!copied && barrier.Transition.StateBefore != barrier.Transition.StateAfter)
			list->ResourceBarrier(1, &barrier);
		copied = true;
		list->CopyBufferRegion(refreshing.target, start, upload_buffer, upload_offset, size);
		spike.add_bytes(size);
		memset(&source->stale[first], 0, page - first);
		stats.uploaded_bytes += size;
	}
	if (copied && barrier.Transition.StateBefore != barrier.Transition.StateAfter) {
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->ResourceBarrier(1, &barrier);
	}
	Dx12ShimDeferRelease(refreshing.target);
	refreshing.target->Release();
	refreshing.target = NULL;
}

// For what may use the shadow of the resource
void VkScopeFinishRefresh(const ShimResource *resource)
{
	if (resource == refreshing.resource)
		VkScopeFinishRefresh();
}

static bool upload_published_shadow(ShimResource *resource, ConstantsSource *source, UINT64 offset, UINT64 size_bytes, bool prefetch)
{
	UINT64 start_ticks = G->vk_dump_hashes ? ticks() : 0, read_ticks = 0;
	UINT bytes, pages, page, first, last, start, size, left;
	Refresh refresh;
	std::vector<bool> whole_pages;

	Profiling::Spike::Scope spike(Profiling::Spike::VK_SHADOW_UPLOAD);
	bytes = (UINT)min((UINT64)std::get<2>(source->key), min((UINT64)resource->shadow.size(), resource->desc.Width));
	pages = (bytes + SHADOW_PAGE - 1) / SHADOW_PAGE;
	if (!size_bytes || offset >= bytes)
		return true;
	UINT first_page = (UINT)(offset / SHADOW_PAGE);
	UINT64 end = offset + min(size_bytes, bytes - offset);
	UINT end_page = (UINT)((end + SHADOW_PAGE - 1) / SHADOW_PAGE);
	const bool partial = first_page != 0 || end_page != pages;
	const UINT blocks_per_page = std::get<3>(source->key) ? 1 : SHADOW_PAGE / 256;
	const UINT first_block = first_page * blocks_per_page;
	const UINT end_block = min(end_page * blocks_per_page, (UINT)source->pages.size());
	const std::vector<bool> *read = &source->pages;
	left = source->pages_left;
	if (partial && left)
		left = (UINT)std::count(read->begin() + first_block, read->begin() + end_block, false);
	const UINT unread_blocks = left;
	if (prefetch && resource->vk && !partial && left == pages && bytes >= COPY_THREAD_BYTES * 2) {
		VkBuffer buffer;
		VkDeviceSize at, range;
		if (VkModsGameBuffer(resource, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &buffer, &at, &range)
				&& range == bytes && VkShimRetainBuffer(resource, buffer, at)) {
			// The GPU copy supersedes any page comparisons with the old CPU shadow.
			source->stale.clear();
			resource->upload_pending = false;
			resource->shadow_pending = false;
			spike.add_bytes(bytes);
			return true;
		}
	}
	// What was read of constants is in blocks of 256 bytes: here a page is
	// read once all of its blocks are, and the rest of it is compared
	if (blocks_per_page > 1 && left) {
		whole_pages.assign(pages, true);
		for (UINT block = first_block; block < end_block; block++)
			whole_pages[block / blocks_per_page] = whole_pages[block / blocks_per_page] && source->pages[block];
		left = (UINT)std::count(whole_pages.begin() + first_page, whole_pages.begin() + end_page, false);
		read = &whole_pages;
	}
	// All of it the first time. Sized as VkScopeFillShadow marks it.
	if (source->stale.empty())
		source->stale.assign((std::get<2>(source->key) + SHADOW_PAGE - 1) / SHADOW_PAGE, 1);

	if (prefetch && left && !partial && refresh_later(resource, source, *read, bytes, pages)) {
		stats.refreshed_apart++;
		stats.constants_read++;
		stats.constants_bytes += (UINT64)left * SHADOW_PAGE;
		stats.compared_bytes += (UINT64)left * SHADOW_PAGE;
		source->pages.assign(source->pages.size(), true);
		source->pages_left = 0;
		return true;
	}

	if (left) {
		AcquireSRWLockShared(&memory_lock);
		refresh = { resource->shadow.data(), mapped_bytes(std::get<0>(source->key), std::get<1>(source->key), bytes),
			bytes, read, source->stale.data() };
		if (!refresh.data) {
			for (page = first_page; page < end_page; page++) {
				if ((*read)[page])
					continue;
				memset(refresh.shadow + page * SHADOW_PAGE, 0, min(SHADOW_PAGE, bytes - page * SHADOW_PAGE));
				source->stale[page] = 1;
			}
		} else if ((end_page - first_page) * (UINT64)SHADOW_PAGE >= COPY_THREAD_BYTES * 2) {
			run_in_parts(refresh_job, &refresh, end_page - first_page, 1, first_page);
		} else {
			refresh_job(&refresh, first_page, end_page);
		}
		ReleaseSRWLockShared(&memory_lock);

		stats.constants_read++;
		stats.constants_bytes += (UINT64)left * SHADOW_PAGE;
		stats.compared_bytes += (UINT64)left * SHADOW_PAGE;
		std::fill(source->pages.begin() + first_block, source->pages.begin() + end_block, true);
		source->pages_left -= unread_blocks;
		if (start_ticks) {
			read_ticks = ticks();
			stats.constants_ticks += read_ticks - start_ticks;
		}
	}
	resource->shadow_pending = source->pages_left != 0;
	// Pages outside this view can still need uploading even after a CPU read filled them.
	resource->upload_pending = partial;

	{
		Profiling::Spike::Scope upload_spike(Profiling::Spike::VK_REFRESH_UPLOAD);
		for (page = first_page; page < end_page;) {
			if (!source->stale[page]) {
				page++;
				continue;
			}
			first = last = page;
			for (; page < end_page && page - first < UPLOAD_RUN_PAGES && page - last <= UPLOAD_GAP_PAGES; page++) {
				if (source->stale[page])
					last = page;
			}
			page = last + 1;
			start = first * SHADOW_PAGE;
			size = min(page * SHADOW_PAGE, bytes) - start;
			// The rest is left for the next time it is asked for
			if (!ShimWriteBuffer(resource, start, resource->shadow.data() + start, size)) {
				resource->upload_pending = true;
				return false;
			}
			upload_spike.add_bytes(size);
			memset(&source->stale[first], 0, page - first);
			stats.uploaded_bytes += size;
		}
	}
	if (start_ticks)
		stats.upload_ticks += ticks() - (read_ticks ? read_ticks : start_ticks);
	return true;
}

bool VkScopeUploadShadow(ShimResource *resource, UINT64 offset, UINT64 size)
{
	if (resource == refreshing.resource) {
		if (refreshing.target)
			return true;
		VkScopeFinishRefresh();
	}
	if (!resource->upload_pending)
		return true;
	auto found = constants_sources.find(resource);
	if (found != constants_sources.end())
		return upload_published_shadow(resource, &found->second, offset, size, false);

	// The source has expired. Its retained shadow is complete and has no per-page upload map.
	resource->upload_pending = !ShimWriteBuffer(resource, 0, resource->shadow.data(),
			min((UINT64)resource->shadow.size(), resource->desc.Width));
	return !resource->upload_pending;
}

static bool published_this_frame(const ConstantsKey &key)
{
	auto entry = published_constants.find(key);
	return entry != published_constants.end() && entry->second.shown && entry->second.used_frame == mods_frame;
}

UINT64 VkModsGameBuffer(ShimResource *resource, VkBufferUsageFlags usage, VkBuffer *buffer, VkDeviceSize *offset, VkDeviceSize *bytes)
{
	auto source = constants_sources.find(resource);
	if (source == constants_sources.end())
		return 0;
	const ConstantsKey &key = source->second.key;
	// The shader reads the buffer when it runs, in the frame it was published
	// for. Read in a later one, as by a mod that kept it, it has to have what
	// the game had then, from the retained copy.
	if (!published_this_frame(key))
		return 0;
	AcquireSRWLockShared(&memory_lock);
	auto info = buffers.find(std::get<0>(key));
	const UINT64 serial = info != buffers.end() && (info->second.usage & usage) == usage ? info->second.serial : 0;
	ReleaseSRWLockShared(&memory_lock);
	if (!serial)
		return 0;
	*buffer = std::get<0>(key);
	*offset = std::get<1>(key);
	*bytes = std::get<2>(key);
	stats.constants_direct++;
	return serial;
}

std::shared_ptr<VkBufferBinding> VkScopeRetainBuffer(ID3D11Resource *resource)
{
	ShimResource *buffer = ShimResourceOf(resource);
	auto found = constants_sources.find(buffer);
	if (found == constants_sources.end() || !std::get<3>(found->second.key))
		return {};

	ConstantsSource &source = found->second;
	auto binding = source.binding.lock();
	if (!binding) {
		binding = std::make_shared<VkBufferBinding>();
		source.binding = binding;
		if (buffer->upload_pending && buffer != refreshing.resource)
			upload_published_shadow(buffer, &source, 0, UINT64_MAX, true);
	}
	return binding;
}

static D3D11_BUFFER_DESC constant_buffer_desc(UINT bytes)
{
	D3D11_BUFFER_DESC desc = {};
	desc.ByteWidth = (bytes + 15) & ~15u;
	desc.Usage = D3D11_USAGE_DYNAMIC;
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	return desc;
}

static PublishedConstants* publish_constants(VkBuffer buffer, VkDeviceSize offset, UINT bytes, UINT stride)
{
	Profiling::Spike::Scope spike(Profiling::Spike::VK_BUFFER_PUBLISH);
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_VK_PUBLISH);
	ConstantsKey key = std::make_tuple(buffer, offset, bytes, stride);
	auto found = published_constants.end();
	D3D11_SHADER_RESOURCE_VIEW_DESC view_desc = {};
	ID3D11ShaderResourceView *srv = NULL;
	ID3D11Buffer *created = NULL;
	ShimBuffer *object;
	bool mapped;

	{
		Profiling::Spike::SelfTime lookup_time(Profiling::Spike::CL_PUBLISH_LOOKUP);
		found = published_constants.find(key);
	}
	if (found != published_constants.end() && found->second.shown && found->second.used_frame == mods_frame) {
		stats.constants_shown++;
		return &found->second;
	}

	{
		Profiling::Spike::SelfTime mapped_time(Profiling::Spike::CL_PUBLISH_MAPPED);
		AcquireSRWLockShared(&memory_lock);
		mapped = !!mapped_bytes(buffer, offset, bytes);
		any_published = true;
		ReleaseSRWLockShared(&memory_lock);
	}
	if (!mapped) {
		stats.constants_unmapped++;
		if (stride)
			return NULL;
	}

	const bool descriptor_only = !mapped;
	if (found != published_constants.end() && found->second.object->r.foreign != descriptor_only) {
		forget_constants(&found, true);
		found = published_constants.end();
	}
	if (mapped && found == published_constants.end()) {
		Profiling::Spike::SelfTime create_time(Profiling::Spike::CL_PUBLISH_CREATE);
		auto pool = constants_pool.find(std::make_pair(bytes, stride));

		if (pool != constants_pool.end()) {
			PooledConstants pooled = pool->second.back();

			pool->second.pop_back();
			if (pool->second.empty())
				constants_pool.erase(pool);
			found = published_constants.emplace(key, PublishedConstants{ pooled.object, pooled.srv, 0, false }).first;
			constants_sources[&pooled.object->r].key = key;
			stats.constants_reused++;
		}
	}
	if (found == published_constants.end()) {
		Profiling::Spike::SelfTime create_time(Profiling::Spike::CL_PUBLISH_CREATE);
		auto desc = constant_buffer_desc(bytes);
		if (stride) {
			// With a resource: what reads it is a shader of a mod
			desc.ByteWidth = bytes;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = stride;
		}
		if (mapped) {
			if (FAILED(ShimCreateBuffer(&desc, NULL, &created, stride && bytes >= COPY_THREAD_BYTES * 2)))
				return NULL;
			object = static_cast<ShimBuffer*>(created);
		} else {
			// Saving and rebinding a uniform buffer needs its descriptor range, not a CPU mapping.
			object = new_game_buffer(bytes, desc);
		}
		if (stride) {
			view_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			view_desc.Buffer.NumElements = bytes / stride;
			if (FAILED(dx12_shim->shim_device->CreateShaderResourceView(object, &view_desc, &srv))) {
				object->Release();
				return NULL;
			}
		}
		// What a D3D11 game's buffer of the size would have for its hash
		register_buffer(object, crc32c_hw(0, &desc, sizeof(desc)));
		found = published_constants.emplace(key, PublishedConstants{ object, srv, 0, false }).first;
		stats.constants_made++;
		constants_sources[&object->r].key = key;
	}
	object = found->second.object;
	found->second.used_frame = mods_frame;
	found->second.shown = true;
	stats.constants_shown++;
	if (!mapped)
		return &found->second;

	// Other contents than the frame before, as far as anyone knows
	{
		Profiling::Spike::SelfTime source_time(Profiling::Spike::CL_PUBLISH_SOURCE);
		VkScopeFinishRefresh(&object->r);
		ConstantsSource *source = &constants_sources[&object->r];
		const UINT block = stride ? SHADOW_PAGE : 256;
		source->pages.assign((bytes + block - 1) / block, false);
		source->pages_left = (UINT)source->pages.size();
		if (object->r.vk && stride)
			object->r.readback_pending = false;
		object->r.shadow_pending = true;
		object->r.upload_pending = !object->r.cpu_only;
		object->r.version++;
		if (!source->binding.expired() && object->r.upload_pending)
			upload_published_shadow(&object->r, source, 0, UINT64_MAX, true);
	}
	// A storage buffer is large, and nothing has asked for values of one
	if (stride)
		return &found->second;

	EnterCriticalSectionPretty(&G->mCriticalSection);
	ResourceHandleInfo *handle;
	{
		Profiling::Spike::SelfTime handle_time(Profiling::Spike::CL_PUBLISH_HANDLE);
		handle = GetResourceHandleInfo(object);
	}
	if (handle) {
		Profiling::Spike::SelfTime lazy_time(Profiling::Spike::CL_PUBLISH_LAZY);
		handle->SetLazyDataCache(bytes, [buffer, offset](uint8_t *dst, size_t at, size_t size) {
			read_constants(dst, buffer, offset + at, size);
		});
	}
	LeaveCriticalSection(&G->mCriticalSection);
	return &found->second;
}

// -----------------------------------------------------------------------------
// The buffers of the mods
//
// A buffer a mod draws with is a D3D11 one of the shim. What the game's
// command buffer can be given is a buffer of the game's device, so that is
// what the contents are copied to, for as long as they are known here: read
// from a file or written by the engine, not by a shader.
//
// All of this with the lock of dx12/Bridge.h held.

static VkDevice mods_device;
// What the loader has at the start of everything of the device
static void *mods_device_key;
static VkModsApi api;
static VkPhysicalDeviceLimits device_limits;
// See VkModsNullDescriptor
static bool null_descriptor;
static bool fragment_stores;
static bool independent_blend;
struct RenderPass {
	std::shared_ptr<BlendTargets> targets;
	std::vector<VkAttachmentDescription> attachments;
	std::vector<VkAttachmentReference> colors;
	std::optional<VkAttachmentReference> depth;
	std::vector<VkSubpassDependency> dependencies;
	VkRenderPass handle = VK_NULL_HANDLE;
	bool restartable = false;

	void prepare_restart(const VkRenderPassCreateInfo &info)
	{
		const auto &subpass = info.pSubpasses[0];
		if (subpass.flags || subpass.inputAttachmentCount || subpass.preserveAttachmentCount ||
		    subpass.pResolveAttachments || subpass.pipelineBindPoint != VK_PIPELINE_BIND_POINT_GRAPHICS)
			return;
		auto descriptions = std::span(info.pAttachments, info.attachmentCount);
		for (const auto &attachment : descriptions) {
			if (attachment.flags || attachment.storeOp != VK_ATTACHMENT_STORE_OP_STORE)
				return;
			if ((attachment.format == VK_FORMAT_S8_UINT || attachment.format == VK_FORMAT_D16_UNORM_S8_UINT ||
			     attachment.format == VK_FORMAT_D24_UNORM_S8_UINT || attachment.format == VK_FORMAT_D32_SFLOAT_S8_UINT)
			    && attachment.stencilStoreOp != VK_ATTACHMENT_STORE_OP_STORE)
				return;
		}
		attachments.assign_range(descriptions);
		for (auto &attachment : attachments) {
			attachment.initialLayout = attachment.finalLayout;
			attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
			if (attachment.stencilStoreOp == VK_ATTACHMENT_STORE_OP_STORE)
				attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
		}
		dependencies.assign_range(std::span(info.pDependencies, info.dependencyCount));
		restartable = true;
	}

	VkRenderPass load_pass()
	{
		if (!restartable)
			return VK_NULL_HANDLE;
		if (handle)
			return handle;
		VkSubpassDescription subpass = {};
		subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
		subpass.colorAttachmentCount = static_cast<uint32_t>(colors.size());
		subpass.pColorAttachments = colors.data();
		subpass.pDepthStencilAttachment = depth ? &*depth : nullptr;
		VkRenderPassCreateInfo info = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
		info.subpassCount = 1;
		info.pSubpasses = &subpass;
		info.attachmentCount = static_cast<uint32_t>(attachments.size());
		info.pAttachments = attachments.data();
		info.dependencyCount = static_cast<uint32_t>(dependencies.size());
		info.pDependencies = dependencies.data();
		if (api.CreateRenderPass(mods_device, &info, nullptr, &handle) != VK_SUCCESS)
			handle = VK_NULL_HANDLE;
		return handle;
	}
};
static std::unordered_map<VkRenderPass, RenderPass> render_passes;

// A compatible pass can outlive the one used to create the pipeline. Registry
// mutations take both locks so pipeline creation needs only registry_lock.
static std::shared_ptr<BlendTargets> pipeline_targets(VkRenderPass pass)
{
	auto found = render_passes.find(pass);
	return found == render_passes.end() ? nullptr : found->second.targets;
}
static std::unordered_map<VkFramebuffer, std::vector<VkImageView>> framebuffers;

void VkModsFramebuffer(VkDevice device, VkFramebuffer framebuffer, const VkFramebufferCreateInfo *info)
{
	Dx12ShimLock();
	if (device == mods_device) {
		if (info)
			framebuffers[framebuffer].assign_range(std::span(info->pAttachments, info->attachmentCount));
		else
			framebuffers.erase(framebuffer);
	}
	Dx12ShimUnlock();
}

void VkModsRenderPass(VkDevice device, VkRenderPass pass, const VkRenderPassCreateInfo &info)
{
	if (info.pNext || info.flags || info.subpassCount != 1)
		return;
	const auto &subpass = info.pSubpasses[0];
	RenderPass description;
	description.colors.assign_range(std::span(subpass.pColorAttachments, subpass.colorAttachmentCount));
	if (subpass.colorAttachmentCount && subpass.colorAttachmentCount <= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT) {
		description.targets = std::make_shared<BlendTargets>();
		description.targets->count = subpass.colorAttachmentCount;
		for (UINT i = 0; i < subpass.colorAttachmentCount; ++i) {
			auto index = description.colors[i].attachment;
			if (index != VK_ATTACHMENT_UNUSED)
				description.targets->formats[i] = info.pAttachments[index].format;
		}
	}
	if (subpass.pDepthStencilAttachment)
		description.depth = *subpass.pDepthStencilAttachment;
	Dx12ShimLock();
	if (device == mods_device) {
		if (fragment_stores || G->hunting)
			description.prepare_restart(info);
		AcquireSRWLockExclusive(&registry_lock);
		render_passes.emplace(pass, std::move(description));
		ReleaseSRWLockExclusive(&registry_lock);
	}
	Dx12ShimUnlock();
}

void VkModsForgetRenderPass(VkDevice device, VkRenderPass pass)
{
	Dx12ShimLock();
	if (device == mods_device) {
		AcquireSRWLockExclusive(&registry_lock);
		auto load = render_passes.extract(pass);
		ReleaseSRWLockExclusive(&registry_lock);
		if (load && load.mapped().handle)
			api.DestroyRenderPass(device, load.mapped().handle, nullptr);
	}
	Dx12ShimUnlock();
}
static VkPhysicalDeviceMemoryProperties memory_properties;
static VkPhysicalDevice mods_physical_device;
// The game enabled VK_EXT_memory_budget
static bool budget_known;

static bool memory_budget(VkPhysicalDeviceMemoryProperties2 *properties, VkPhysicalDeviceMemoryBudgetPropertiesEXT *budget)
{
	static PFN_vkGetPhysicalDeviceMemoryProperties2 get_properties = (PFN_vkGetPhysicalDeviceMemoryProperties2)
		GetProcAddress(GetModuleHandleW(L"vulkan-1.dll"), "vkGetPhysicalDeviceMemoryProperties2");

	if (!budget_known || !get_properties || !mods_physical_device)
		return false;
	*budget = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
	*properties = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, budget };
	get_properties(mods_physical_device, properties);
	return true;
}

// Whether the process would use more of the memory of the GPU than it is
// given with that many more bytes of it
static bool over_budget(VkDeviceSize more)
{
	VkPhysicalDeviceMemoryBudgetPropertiesEXT budget;
	VkPhysicalDeviceMemoryProperties2 properties;

	if (!memory_budget(&properties, &budget))
		return false;
	for (uint32_t heap = 0; heap < properties.memoryProperties.memoryHeapCount; heap++) {
		if ((properties.memoryProperties.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
		    && budget.heapUsage[heap] + more > budget.heapBudget[heap])
			return true;
	}
	return false;
}

bool VkModsLocalMemory(UINT64 *usage, UINT64 *limit)
{
	VkPhysicalDeviceMemoryBudgetPropertiesEXT budget;
	VkPhysicalDeviceMemoryProperties2 properties;
	if (!memory_budget(&properties, &budget))
		return false;
	*usage = *limit = 0;
	for (uint32_t i = 0; i < properties.memoryProperties.memoryHeapCount; ++i) {
		if (properties.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
			*usage += budget.heapUsage[i];
			*limit += budget.heapBudget[i];
		}
	}
	return *limit != 0;
}

// With vk_dump_hashes: how much of the memory of the GPU the process uses, of
// what it is given, as VK_EXT_memory_budget tells it
static void note_memory(const char *when)
{
	VkPhysicalDeviceMemoryBudgetPropertiesEXT budget;
	VkPhysicalDeviceMemoryProperties2 properties;

	if (!G->vk_dump_hashes || !memory_budget(&properties, &budget))
		return;
	for (uint32_t heap = 0; heap < properties.memoryProperties.memoryHeapCount; heap++) {
		if (!(properties.memoryProperties.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT))
			continue;
		VkDumpNote("  %s: heap %u of the GPU's memory (%llu MB): %llu MB used by the process, which it was given %llu MB of\n",
			when, heap, properties.memoryProperties.memoryHeaps[heap].size >> 20, budget.heapUsage[heap] >> 20,
			budget.heapBudget[heap] >> 20);
	}
}

// A device only allows so many allocations, and rounds each up
const VkDeviceSize MIRROR_BLOCK_BYTES = 32 << 20;
// Frames a block of memory with nothing in it is kept for. One made for more
// than a block holds goes as soon as it is empty.
const UINT BLOCK_KEEP_FRAMES = 600;

struct MirrorBlock {
	VkDeviceMemory memory;
	BYTE *data;
	uint32_t type;
	VkDeviceSize size;
	BlockSpace space;
	// When it was last left empty
	UINT emptied;
};

struct Mirror {
	VkBuffer buffer;
	bool writable;
	VkShimResourceState *native;
	MirrorBlock *block;
	// The part of the block the buffer has
	VkDeviceSize block_offset, block_bytes;
	// Where in the buffer the contents start
	VkDeviceSize offset;
	VkDeviceSize size;
	// ShimResource::version of the contents
	UINT64 version;
	// In a buffer that is shared with the D3D12 device (share_from_gpu),
	// which is only the place of these contents for the frame
	bool shared;
	UINT frame;
	// The last a draw had it
	UINT used;
	// The value the D3D12 fence reaches once the copy to the shared buffer is done
	UINT64 fence;
};

struct RetiredMirror {
	VkBuffer buffer;
	MirrorBlock *block;
	VkDeviceSize block_offset, block_bytes;
	UINT frame;
	VkShimResourceState *native;
	bool writable;
};

// Frames before this one gave out nothing for mods that a command buffer of
// the game may still read, as far as the fences of VkModsSubmitted tell
static UINT done_frame;

// What was given out for the draws of a frame is given out again once the GPU
// is done with them, and anyway this many frames later: a command buffer the
// game recorded and never handed to a queue holds done_frame back, as does
// one handed to a queue again before it was done.
const UINT MIRROR_KEEP_FRAMES = 8;

static bool reusable(UINT frame)
{
	return (int)(done_frame - frame) > 0 || mods_frame - frame > MIRROR_KEEP_FRAMES;
}

static std::vector<MirrorBlock*> mirror_blocks;
static std::unordered_map<ShimResource*, Mirror> mirrors;
static std::vector<RetiredMirror> retired_mirrors;

static bool update_done_frame();

static MirrorBlock* new_mirror_block(const VkMemoryRequirements *needed)
{
	const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	// Memory of the GPU that can be written from here, where there is such
	const VkMemoryPropertyFlags wanted[] = { host | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, host };
	VkMemoryAllocateInfo info = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	VkDeviceMemory memory;
	MirrorBlock *block;
	void *data;
	uint32_t type;

	Profiling::Spike::Scope spike(Profiling::Spike::VK_MEMORY, L"buffer block bytes", max(MIRROR_BLOCK_BYTES, needed->size));

	info.allocationSize = max(MIRROR_BLOCK_BYTES, needed->size);
	for (VkMemoryPropertyFlags flags : wanted) {
		for (type = 0; type < memory_properties.memoryTypeCount; type++) {
			if (!(needed->memoryTypeBits & 1u << type)
			    || (memory_properties.memoryTypes[type].propertyFlags & (flags | VK_MEMORY_PROPERTY_PROTECTED_BIT)) != flags)
				continue;

			info.memoryTypeIndex = type;
			if (api.AllocateMemory(mods_device, &info, NULL, &memory) != VK_SUCCESS)
				continue;
			if (api.MapMemory(mods_device, memory, 0, VK_WHOLE_SIZE, 0, &data) != VK_SUCCESS) {
				api.FreeMemory(mods_device, memory, NULL);
				continue;
			}

			block = new MirrorBlock();
			block->memory = memory;
			block->data = (BYTE*)data;
			block->type = type;
			block->size = info.allocationSize;
			block->space.init(block->size);
			mirror_blocks.push_back(block);
			VkDumpNote("Mods: %llu MB of memory type %u (flags 0x%x) for the buffers of the mods, block %Iu\n",
				block->size >> 20, type, memory_properties.memoryTypes[type].propertyFlags, mirror_blocks.size());
			return block;
		}
	}
	return NULL;
}

static bool place_mirror(Mirror *mirror, const VkMemoryRequirements *needed, VkDeviceSize *offset)
{
	VkDeviceSize alignment = max(needed->alignment, (VkDeviceSize)1);
	MirrorBlock *block = NULL;

	for (MirrorBlock *candidate : mirror_blocks) {
		if ((needed->memoryTypeBits & 1u << candidate->type) && candidate->space.take(needed->size, alignment, offset)) {
			block = candidate;
			break;
		}
	}
	if (!block) {
		block = new_mirror_block(needed);
		if (!block || !block->space.take(needed->size, alignment, offset))
			return false;
	}

	mirror->block = block;
	mirror->block_offset = *offset;
	mirror->block_bytes = needed->size;
	return true;
}

static void unplace(MirrorBlock *block, VkDeviceSize offset, VkDeviceSize bytes)
{
	block->space.give_back(offset, bytes);
	if (!block->space.taken)
		block->emptied = mods_frame;
}

static void retire_mirror(const Mirror *mirror)
{
	if (!mirror->shared)
		retired_mirrors.push_back({ mirror->buffer, mirror->block, mirror->block_offset, mirror->block_bytes, mods_frame, mirror->native, mirror->writable });
}

static void release_patch_sets(VkBuffer gone);

static void destroy_retired_mirrors(bool all)
{
	size_t kept = 0;

	for (const RetiredMirror &retired : retired_mirrors) {
		if (!all && !reusable(retired.frame)) {
			retired_mirrors[kept++] = retired;
			continue;
		}
		if (!all && retired.writable)
			release_patch_sets(retired.buffer);
		if (retired.native)
			VkShimReleaseResource(retired.native);
		else {
			api.DestroyBuffer(mods_device, retired.buffer, NULL);
			unplace(retired.block, retired.block_offset, retired.block_bytes);
		}
	}
	retired_mirrors.resize(kept);
}

// NULL if what the buffer holds is not known here
static const BYTE* buffer_contents(const ShimResource *resource)
{
	VkScopeFinishRefresh(resource);
	if (resource->shadow.empty() || resource->readback_pending || resource->readback_lost)
		return NULL;
	if (!resource->cpu_only && resource->shadow_version != resource->version)
		return NULL;
	return resource->shadow.data();
}

static bool transfer_from_gpu(ShimResource *resource, UINT64 offset, UINT64 bytes, BYTE *dst);
static bool share_from_gpu(ShimResource *resource, UINT64 offset, UINT64 bytes, UINT64 reach, VkBuffer *buffer, VkDeviceSize *at);
static void reads_shim(UINT64 fence);

// Vertices a shader of the mod wrote are only where that left them, and are
// copied from there like what a shader of the game is to read (see below)
static Mirror* mirror_of(ShimBuffer *buffer, bool writable = false)
{
	VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	ShimResource *resource = &buffer->r;
	const BYTE *data = buffer_contents(resource);
	VkMemoryRequirements needed;
	VkDeviceSize offset;
	Mirror mirror = {};

	if (!data && ((ShimNative() ? !resource->vk : !resource->resource) || resource->cpu_only))
		return NULL;

	auto found = mirrors.find(resource);
	if (found != mirrors.end()) {
		if (found->second.version == resource->version && (!writable || found->second.writable) &&
		    (!found->second.shared || found->second.frame == mods_frame)) {
			found->second.used = mods_frame;
			if (found->second.shared)
				reads_shim(found->second.fence);
			return &found->second;
		}
		// The command buffers recorded so far draw what it held then
		retire_mirror(&found->second);
		mirrors.erase(found);
	}

	info.size = data ? min((size_t)buffer->mDesc.ByteWidth, resource->shadow.size()) : buffer->mDesc.ByteWidth;
	if (!writable && ShimNative() && (mirror.native = VkShimAcquireFileBuffer(mods_device, resource, &mirror.buffer))) {
		mirror.size = info.size;
		mirror.version = resource->version;
		mirror.used = mods_frame;
		resource->mirrored = true;
		stats.direct_buffers++;
		return &(mirrors[resource] = mirror);
	}
	if (!data && !ShimNative() && share_from_gpu(resource, 0, info.size, info.size, &mirror.buffer, &mirror.offset)) {
		mirror.size = info.size;
		mirror.version = resource->version;
		mirror.shared = true;
		mirror.frame = mods_frame;
		mirror.used = mods_frame;
		mirror.fence = Dx12ShimPendingFence();
		reads_shim(mirror.fence);
		resource->mirrored = true;
		stats.mirrored++;
		stats.mirrored_from_gpu++;
		stats.mirrored_bytes += info.size;
		return &(mirrors[resource] = mirror);
	}

	info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	if (writable) {
		info.usage |= VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT;
		mirror.writable = true;
	}
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (api.CreateBuffer(mods_device, &info, NULL, &mirror.buffer) != VK_SUCCESS)
		return NULL;

	api.GetBufferMemoryRequirements(mods_device, mirror.buffer, &needed);
	if (!place_mirror(&mirror, &needed, &offset)) {
		api.DestroyBuffer(mods_device, mirror.buffer, NULL);
		return NULL;
	}
	if (api.BindBufferMemory(mods_device, mirror.buffer, mirror.block->memory, offset) != VK_SUCCESS) {
		unplace(mirror.block, mirror.block_offset, mirror.block_bytes);
		api.DestroyBuffer(mods_device, mirror.buffer, NULL);
		return NULL;
	}

	if (data) {
		memcpy(mirror.block->data + offset, data, (size_t)info.size);
	} else {
		if (ShimNative() ? !VkShimCopyOut(resource, 0, info.size, mirror.buffer, 0)
		    : !transfer_from_gpu(resource, 0, info.size, mirror.block->data + offset)) {
			unplace(mirror.block, mirror.block_offset, mirror.block_bytes);
			api.DestroyBuffer(mods_device, mirror.buffer, NULL);
			return NULL;
		}
		stats.mirrored_from_gpu++;
	}
	mirror.used = mods_frame;
	mirror.size = info.size;
	mirror.version = resource->version;
	resource->mirrored = true;
	stats.mirrored++;
	stats.mirrored_bytes += info.size;
	return &(mirrors[resource] = mirror);
}

// -----------------------------------------------------------------------------
// What a mod has a shader of the game read
//
// Constants a mod set for the vertex shader, or a buffer with the bones of a
// skeleton it put together, in place of a buffer of the game. Those are other
// contents for every draw, and as a rule ones the GPU wrote: with a shader of
// the mod, which runs on the D3D12 device. So each gets a place of its own in
// a buffer of the game's device, given out again some frames later, and what
// is not known here is copied out of the D3D12 resource where the list of the
// shim has got to. That copy is there once the list has been executed, which
// the game's handing its command buffers to a queue waits for
// (VkModsBeforeSubmit).

const VkDeviceSize TRANSIENT_BYTES = 4 << 20;
// More than a device asks a view of a buffer to be aligned to
const VkDeviceSize TRANSIENT_ALIGNMENT = 256;

struct Transient {
	VkBuffer buffer;
	MirrorBlock *block;
	VkDeviceSize block_offset, block_bytes;
	BYTE *data;
	VkDeviceSize size, used;
	// The last it had anything given out
	UINT frame;
};

static std::vector<Transient> transients;
static VkBuffer zero_constants;

static Transient create_mapped_buffer(VkDeviceSize size)
{
	VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	VkMemoryRequirements needed;
	Transient transient = {};
	VkDeviceSize offset;
	Mirror placed = {};

	info.size = size;
	info.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
		| VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (api.CreateBuffer(mods_device, &info, NULL, &transient.buffer) != VK_SUCCESS)
		return {};

	api.GetBufferMemoryRequirements(mods_device, transient.buffer, &needed);
	if (!place_mirror(&placed, &needed, &offset)) {
		api.DestroyBuffer(mods_device, transient.buffer, NULL);
		return {};
	}
	if (api.BindBufferMemory(mods_device, transient.buffer, placed.block->memory, offset) != VK_SUCCESS) {
		unplace(placed.block, placed.block_offset, placed.block_bytes);
		api.DestroyBuffer(mods_device, transient.buffer, NULL);
		return {};
	}

	transient.block = placed.block;
	transient.block_offset = placed.block_offset;
	transient.block_bytes = placed.block_bytes;
	transient.data = placed.block->data + offset;
	transient.size = info.size;
	transient.frame = mods_frame;
	return transient;
}

// Memory of a buffer for what the draws recorded this frame read. reach is
// how far from its start a shader may be told it can read, which is then
// within the buffer.
static BYTE* transient_bytes(VkDeviceSize bytes, VkDeviceSize reach, VkBuffer *buffer, VkDeviceSize *offset)
{
	Transient *found = NULL;
	VkDeviceSize start = 0;
	UINT frame = mods_frame;

	for (Transient &transient : transients) {
		if (transient.frame != frame) {
			if (!reusable(transient.frame))
				continue;
			transient.frame = frame;
			transient.used = 0;
		}
		start = (transient.used + TRANSIENT_ALIGNMENT - 1) & ~(TRANSIENT_ALIGNMENT - 1);
		if (start + reach <= transient.size) {
			found = &transient;
			break;
		}
	}
	if (!found && update_done_frame())
		return transient_bytes(bytes, reach, buffer, offset);
	if (!found) {
		auto transient = create_mapped_buffer(max(reach, TRANSIENT_BYTES));
		if (!transient.buffer)
			return NULL;
		found = &transients.emplace_back(transient);
		start = 0;
	}

	found->used = start + bytes;
	*buffer = found->buffer;
	*offset = start;
	return found->data + start;
}


// One made for the contents of a texture is of no use to what a draw reads
// once the GPU is done with it, and one of the usual size goes once there
// have been that many frames without anything given out of it
static void destroy_idle_transients()
{
	size_t kept = 0;

	for (const Transient &transient : transients) {
		if (transient.size <= TRANSIENT_BYTES ? mods_frame - transient.frame <= BLOCK_KEEP_FRAMES : !reusable(transient.frame)) {
			transients[kept++] = transient;
			continue;
		}
		release_patch_sets(transient.buffer);
		api.DestroyBuffer(mods_device, transient.buffer, NULL);
		unplace(transient.block, transient.block_offset, transient.block_bytes);
	}
	transients.resize(kept);
}

// A mesh of a mod that has not been drawn for this many frames goes, and is
// copied again if it is drawn again
const UINT MIRROR_IDLE_FRAMES = 1800;

static void forget_idle_mirrors()
{
	for (auto i = mirrors.begin(); i != mirrors.end();) {
		if ((i->second.writable && i->first->version == i->second.version) || mods_frame - i->second.used <= MIRROR_IDLE_FRAMES) {
			++i;
			continue;
		}
		retire_mirror(&i->second);
		i = mirrors.erase(i);
	}
}

static void free_empty_mirror_blocks()
{
	size_t kept = 0;

	for (MirrorBlock *block : mirror_blocks) {
		if (block->space.taken || (block->size <= MIRROR_BLOCK_BYTES && mods_frame - block->emptied <= BLOCK_KEEP_FRAMES)) {
			mirror_blocks[kept++] = block;
			continue;
		}
		api.FreeMemory(mods_device, block->memory, NULL);
		delete block;
	}
	mirror_blocks.resize(kept);
}

struct Readback {
	ID3D12Resource *resource;
	const BYTE *data;
	UINT64 size, used;
};

struct Transfer {
	const BYTE *src;
	BYTE *dst;
	size_t bytes;
	// Of the submission of the shim that copies to src
	UINT64 fence;
};

const UINT64 READBACK_BYTES = 1 << 20;
// Making one took 10-20 ms for 16-64 MB textures. They are kept for the next
// characters loaded in the same burst, like the upload buffers of
// dx12/Bridge.cpp, and are this much apart in size above it.
const UINT64 READBACK_STEP = 16 << 20;
const UINT64 READBACK_KEPT = 256 << 20;
const ULONGLONG READBACK_IDLE_MS = 15000;

static std::vector<Readback> readbacks;
static ULONGLONG readbacks_used;
static bool readback_not_zeroed_refused;
static std::vector<Transfer> transfers;
// Read without the lock by the threads handing command buffers to a queue
static volatile bool transfers_pending;

// Where a list of the shim can copy to for it to be read here once the list
// has been executed
static Readback* readback_space(UINT64 bytes, UINT64 *offset)
{
	D3D12_HEAP_PROPERTIES heap = {};
	D3D12_RESOURCE_DESC desc = {};
	Readback *found = NULL;
	Readback created = {};
	HRESULT hr = E_FAIL;

	for (Readback &readback : readbacks) {
		*offset = ShimAlign(readback.used, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
		if (*offset + bytes <= readback.size) {
			found = &readback;
			break;
		}
	}
	if (!found) {
		desc.Width = READBACK_BYTES;
		while (desc.Width < bytes && desc.Width < READBACK_STEP)
			desc.Width *= 2;
		if (desc.Width < bytes)
			desc.Width = ShimAlign(bytes, READBACK_STEP);
		Profiling::Spike::Scope spike(Profiling::Spike::VK_MEMORY, L"readback bytes", desc.Width);

		heap.Type = D3D12_HEAP_TYPE_READBACK;
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		// Only what a copy wrote is read. Windows before 10 2004 refuses
		// the flag.
		if (!readback_not_zeroed_refused) {
			hr = dx12_shim->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_CREATE_NOT_ZEROED, &desc,
				D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&created.resource));
			if (FAILED(hr))
				readback_not_zeroed_refused = true;
		}
		if (FAILED(hr) && FAILED(dx12_shim->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
				D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&created.resource))))
			return NULL;
		if (FAILED(created.resource->Map(0, NULL, (void**)&created.data))) {
			created.resource->Release();
			return NULL;
		}
		created.size = desc.Width;
		readbacks.push_back(created);
		found = &readbacks.back();
		*offset = 0;
	}

	found->used = *offset + bytes;
	readbacks_used = GetTickCount64();
	return found;
}

static bool transfer_from_gpu(ShimResource *resource, UINT64 offset, UINT64 bytes, BYTE *dst)
{
	Readback *readback;
	UINT64 start;

	if (!resource->resource || offset + bytes > resource->desc.Width)
		return false;
	readback = readback_space(bytes, &start);
	if (!readback)
		return false;

	if (!Dx12ShimTransition(resource, D3D12_RESOURCE_STATE_COPY_SOURCE))
		return false;
	Dx12ShimList()->CopyBufferRegion(readback->resource, start, resource->resource, offset, bytes);
	transfers.push_back({ readback->data + start, dst, (size_t)bytes, Dx12ShimPendingFence() });
	transfers_pending = true;
	return true;
}

// With no copy to them pending
static void release_idle_readbacks()
{
	UINT64 total = 0;
	size_t i, biggest;

	if (readbacks.empty())
		return;
	if (GetTickCount64() - readbacks_used >= READBACK_IDLE_MS) {
		for (Readback &readback : readbacks)
			readback.resource->Release();
		readbacks.clear();
		return;
	}
	for (const Readback &readback : readbacks)
		total += readback.size;
	while (total > READBACK_KEPT) {
		biggest = 0;
		for (i = 1; i < readbacks.size(); i++) {
			if (readbacks[i].size > readbacks[biggest].size)
				biggest = i;
		}
		total -= readbacks[biggest].size;
		readbacks[biggest].resource->Release();
		readbacks.erase(readbacks.begin() + biggest);
	}
}

// Bringing what a shader of a mod wrote past the CPU is two copies of all of
// it, one of them out of the memory of the GPU, and a skeleton is megabytes
// for every part of a mesh. Where the game's device takes the memory of
// another for its own, the copy is one the GPU makes for itself: to a buffer
// of the D3D12 device that the game's device has a buffer of in the same
// place. Like the transients, one is given out again some frames later.

const VkDeviceSize SHARED_BYTES = 16 << 20;
// Frames one is kept for without anything given out
const UINT SHARED_KEEP_FRAMES = 600;
// A buffer the D3D12 device makes while the process uses more of the memory of
// the GPU than it is given is one the game's device faults on reading, which
// loses the device: the picture stops. Instead of one more then, one is given
// out again after this many frames rather than MIRROR_KEEP_FRAMES, which the
// game should have drawn by; failing that, the bytes go by the CPU.
const UINT SHARED_TIGHT_FRAMES = 3;
// Room left for what the game allocates meanwhile
const VkDeviceSize SHARED_BUDGET_MARGIN = 64 << 20;

struct SharedBuffer {
	ID3D12Resource *resource;
	VkBuffer buffer;
	VkDeviceMemory memory;
	VkDeviceSize size, used;
	// The last it had anything given out
	UINT frame;
};

static std::vector<SharedBuffer> shared_buffers;

// A copy of the shim to a shared buffer, for the draws of the game's next
// submission
struct SharedCopy {
	VkBuffer buffer;
	VkDeviceSize at, fill_bytes;
	UINT64 fence;
};
static std::vector<SharedCopy> shared_copies;
// Those whose submission failed to close, see finish_transfers
static std::vector<SharedCopy> zero_fills;
static PFN_vkGetMemoryWin32HandlePropertiesKHR handle_properties;
// Once making one did not work, as when the GPU's memory ran out, no other
// is tried until sharing_retry_frame, which is SHARING_RETRY_FRAMES later and
// twice as far each time it fails again, up to SHARING_RETRY_FRAMES_MAX for a
// device that cannot share memory at all. Those already made are still given
// out meanwhile.
const UINT SHARING_RETRY_FRAMES = 120;
const UINT SHARING_RETRY_FRAMES_MAX = SHARING_RETRY_FRAMES << 6;
static UINT sharing_retry_frames;
static UINT sharing_retry_frame;
// A list of the shim has copies to shared buffers that the game's command
// buffers read
static bool copies_pending;

static VkDeviceSize shared_bytes_total()
{
	VkDeviceSize total = 0;

	for (const SharedBuffer &shared : shared_buffers)
		total += shared.size;
	return total;
}

static SharedBuffer* new_shared_buffer(VkDeviceSize size)
{
	const VkExternalMemoryHandleTypeFlagBits type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT;
	VkExternalMemoryBufferCreateInfo external = { VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO };
	VkBufferCreateInfo info = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
	VkMemoryWin32HandlePropertiesKHR properties = { VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR };
	VkMemoryDedicatedAllocateInfo dedicated = { VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO };
	VkImportMemoryWin32HandleInfoKHR import = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR };
	VkMemoryAllocateInfo allocate = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	D3D12_HEAP_PROPERTIES heap = {};
	D3D12_RESOURCE_DESC desc = {};
	VkMemoryRequirements needed;
	SharedBuffer shared = {};
	HANDLE handle = NULL;
	unsigned long index;
	bool made = false;

	heap.Type = D3D12_HEAP_TYPE_DEFAULT;
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = max(size, SHARED_BYTES);
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	// In the common state, which a buffer leaves by itself for a copy and
	// is back in once the list has been executed
	if (FAILED(dx12_shim->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc,
			D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(&shared.resource))))
		return NULL;
	if (FAILED(dx12_shim->device->CreateSharedHandle(shared.resource, NULL, GENERIC_ALL, NULL, &handle))) {
		shared.resource->Release();
		return NULL;
	}

	external.handleTypes = type;
	info.pNext = &external;
	info.size = desc.Width;
	// Filled with zeros where a copy to it was discarded, see finish_transfers;
	// the source of the images of mod textures, see fill_image
	info.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
		| VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
		| VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (api.CreateBuffer(mods_device, &info, NULL, &shared.buffer) == VK_SUCCESS) {
		api.GetBufferMemoryRequirements(mods_device, shared.buffer, &needed);
		if (handle_properties(mods_device, type, handle, &properties) == VK_SUCCESS
		    && _BitScanForward(&index, needed.memoryTypeBits & properties.memoryTypeBits)) {
			dedicated.buffer = shared.buffer;
			import.pNext = &dedicated;
			import.handleType = type;
			import.handle = handle;
			allocate.pNext = &import;
			allocate.allocationSize = needed.size;
			allocate.memoryTypeIndex = index;
			made = api.AllocateMemory(mods_device, &allocate, NULL, &shared.memory) == VK_SUCCESS;
			if (made && api.BindBufferMemory(mods_device, shared.buffer, shared.memory, 0) != VK_SUCCESS) {
				api.FreeMemory(mods_device, shared.memory, NULL);
				made = false;
			}
		}
		if (!made)
			api.DestroyBuffer(mods_device, shared.buffer, NULL);
	}
	// The memory is the resource's, which the handle was only the name of
	CloseHandle(handle);
	if (!made) {
		shared.resource->Release();
		return NULL;
	}

	shared.size = desc.Width;
	shared.frame = mods_frame;
	shared_buffers.push_back(shared);
	if (G->vk_dump_hashes) {
		VkDumpNote("Mods: frame %u: %llu MB shared with the D3D12 device, %zu buffers\n", mods_frame,
			shared_bytes_total() >> 20, shared_buffers.size());
		note_memory("Then");
	}
	return &shared_buffers.back();
}

// The frame there was found to be no memory for another shared buffer in
static UINT over_budget_frame = UINT_MAX;

// As transient_bytes gives out memory, of a buffer a list of the shim writes
static SharedBuffer* shared_bytes(VkDeviceSize bytes, VkDeviceSize reach, VkDeviceSize *offset)
{
	SharedBuffer *found = NULL;
	VkDeviceSize start = 0;
	UINT frame = mods_frame;

	if (!handle_properties || !dx12_shim)
		return NULL;

	for (SharedBuffer &shared : shared_buffers) {
		if (shared.frame != frame) {
			if (!reusable(shared.frame))
				continue;
			shared.frame = frame;
			shared.used = 0;
		}
		start = (shared.used + TRANSIENT_ALIGNMENT - 1) & ~(TRANSIENT_ALIGNMENT - 1);
		if (start + reach <= shared.size) {
			found = &shared;
			break;
		}
	}
	if (!found && update_done_frame())
		return shared_bytes(bytes, reach, offset);
	// Not asked again in a frame it was found in: it is a call to the kernel
	if (!found && (over_budget_frame == frame || over_budget(max(reach, SHARED_BYTES) + SHARED_BUDGET_MARGIN))) {
		over_budget_frame = frame;
		stats.shared_over_budget++;
		for (SharedBuffer &shared : shared_buffers) {
			if (shared.frame != frame && frame - shared.frame > SHARED_TIGHT_FRAMES && reach <= shared.size) {
				shared.frame = frame;
				shared.used = bytes;
				*offset = 0;
				stats.shared_tight++;
				return &shared;
			}
		}
		return NULL;
	}
	if (!found) {
		if (sharing_retry_frames && (int)(frame - sharing_retry_frame) < 0)
			return NULL;
		found = new_shared_buffer(reach);
		start = 0;
		if (!found) {
			if (!sharing_retry_frames) {
				VkDumpNote("*** Mods: the D3D12 device and the game's could not be given a buffer in the same memory. "
					"What the shaders of mods write is brought to the game's device by the CPU until one can be made.\n");
			}
			sharing_retry_frames = sharing_retry_frames ? min(sharing_retry_frames * 2, SHARING_RETRY_FRAMES_MAX) : SHARING_RETRY_FRAMES;
			sharing_retry_frame = frame + sharing_retry_frames;
			return NULL;
		}
		sharing_retry_frames = 0;
	}

	found->used = start + bytes;
	*offset = start;
	return found;
}

// False if the two devices share no memory, and the bytes have to be brought
// another way
static bool share_from_gpu(ShimResource *resource, UINT64 offset, UINT64 bytes, UINT64 reach, VkBuffer *buffer, VkDeviceSize *at)
{
	SharedBuffer *shared;

	if (!resource->resource || offset + bytes > resource->desc.Width)
		return false;
	shared = shared_bytes(bytes, max(reach, bytes), at);
	if (!shared)
		return false;

	if (!Dx12ShimTransition(resource, D3D12_RESOURCE_STATE_COPY_SOURCE))
		return false;
	Dx12ShimList()->CopyBufferRegion(shared->resource, *at, resource->resource, offset, bytes);
	// A fill is of whole words, or to the end
	shared_copies.push_back({ shared->buffer, *at,
		*at + ShimAlign(bytes, 4) <= shared->size ? ShimAlign(bytes, 4) : VK_WHOLE_SIZE, Dx12ShimPendingFence() });
	*buffer = shared->buffer;
	copies_pending = true;
	transfers_pending = true;
	stats.shared++;
	stats.shared_bytes += bytes;
	return true;
}

static void destroy_shared_buffers(bool all)
{
	size_t kept = 0;

	for (const SharedBuffer &shared : shared_buffers) {
		if (!all && mods_frame - shared.frame <= SHARED_KEEP_FRAMES) {
			shared_buffers[kept++] = shared;
			continue;
		}
		release_patch_sets(shared.buffer);
		api.DestroyBuffer(mods_device, shared.buffer, NULL);
		api.FreeMemory(mods_device, shared.memory, NULL);
		shared.resource->Release();
	}
	shared_buffers.resize(kept);
}

static void submit_uploads(VkQueue queue, VkSemaphore semaphore, UINT64 value);

// What the D3D12 device copies to a shared buffer has to be there before the
// game's command buffers read it. Waiting for that here is a wait for the GPU
// on the thread the game renders with, every frame. The fence the shim's queue
// signals can be a semaphore of the game's device instead, which the
// submission of the game waits for on the GPU.

struct ShimSemaphore {
	ID3D12Fence *fence;
	VkSemaphore semaphore;
};

// More than one only if the shim was made again: the one before may still be
// waited for
static std::vector<ShimSemaphore> shim_semaphores;
static PFN_vkImportSemaphoreWin32HandleKHR import_semaphore;
static bool chaining_failed;

static VkSemaphore shim_semaphore(ID3D12Fence *fence)
{
	VkImportSemaphoreWin32HandleInfoKHR import = { VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR };
	VkSemaphoreCreateInfo info = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
	ShimSemaphore made = { fence };
	HANDLE handle = NULL;

	if (chaining_failed || !import_semaphore || !fence)
		return VK_NULL_HANDLE;
	if (!shim_semaphores.empty() && shim_semaphores.back().fence == fence)
		return shim_semaphores.back().semaphore;

	if (SUCCEEDED(dx12_shim->device->CreateSharedHandle(fence, NULL, GENERIC_ALL, NULL, &handle))
	    && api.CreateSemaphore(mods_device, &info, NULL, &made.semaphore) == VK_SUCCESS) {
		import.semaphore = made.semaphore;
		import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
		import.handle = handle;
		if (import_semaphore(mods_device, &import) != VK_SUCCESS) {
			api.DestroySemaphore(mods_device, made.semaphore, NULL);
			made.semaphore = VK_NULL_HANDLE;
		}
	}
	if (handle)
		CloseHandle(handle);
	if (!made.semaphore) {
		chaining_failed = true;
		VkDumpNote("*** Mods: the game's device could not be given the fence of the D3D12 device to wait for. "
			"The thread that submits waits for it.\n");
		return VK_NULL_HANDLE;
	}
	// Kept for as long as the device is: one is only made when another
	// shim is, and that fence is not released for a fence of the same address
	fence->AddRef();
	shim_semaphores.push_back(made);
	return made.semaphore;
}

static void destroy_shim_semaphores()
{
	for (const ShimSemaphore &made : shim_semaphores) {
		api.DestroySemaphore(mods_device, made.semaphore, NULL);
		made.fence->Release();
	}
	shim_semaphores.clear();
}

// The value of the fence of the D3D12 device that the last submission given
// it waits for on the GPU, for VkModsDeviceLost
static UINT64 chained_value;

// With the lock of dx12/Bridge.h held
static VkSemaphore finish_transfers(VkQueue queue, UINT64 *value)
{
	VkSemaphore semaphore = VK_NULL_HANDLE;
	UINT64 start;

	if (!transfers_pending)
		return VK_NULL_HANDLE;

	Profiling::Spike::Scope spike(Profiling::Spike::VK_TRANSFERS, L"copies on the CPU", transfers.size());
	start = ticks();
	// Nothing the CPU has to copy once the GPU is done
	if (value && dx12_shim && transfers.empty() && copies_pending) {
		semaphore = shim_semaphore(Dx12ShimFence(value));
		if (semaphore) {
			Dx12ShimSubmit();
			Dx12ShimFence(value);
			chained_value = *value;
			copies_pending = false;
			stats.submits_chained++;
		}
	}
	if (dx12_shim && (!transfers.empty() || copies_pending)) {
		ULONGLONG waited = GetTickCount64();

		Dx12ShimSubmitAndWait();
		waited = GetTickCount64() - waited;
		// A GPU that has stopped, which a lost device follows
		if (waited >= 500)
			VkDumpNote("*** Frame %u: the D3D12 device took %llu ms to get through the copies for mods\n", vk_frame, waited);
		// What a submission that failed to close was to copy is not
		// there, and the draws of the game reading it have been recorded:
		// zeros keep their indices within the vertices
		for (const Transfer &transfer : transfers) {
			if (Dx12ShimSubmissionDiscarded(transfer.fence))
				memset(transfer.dst, 0, transfer.bytes);
			else
				memcpy(transfer.dst, transfer.src, transfer.bytes);
		}
	}
	for (const SharedCopy &copy : shared_copies) {
		if (dx12_shim && Dx12ShimSubmissionDiscarded(copy.fence))
			zero_fills.push_back(copy);
	}
	shared_copies.clear();
	// The fence the game's submission was chained to does not order the
	// fills, which go to a queue before it: copies of earlier submissions to
	// the same buffers, chained for other queues, may still be running
	if (semaphore && !zero_fills.empty())
		Dx12ShimSubmitAndWait();
	transfers.clear();
	copies_pending = false;
	for (Readback &readback : readbacks)
		readback.used = 0;
	submit_uploads(queue, semaphore, semaphore ? *value : 0);
	transfers_pending = false;

	stats.submits_waited += !semaphore;
	stats.submit_ticks += ticks() - start;
	return semaphore;
}

// The D3D12 fence value that the copies to shared buffers are known to be done
// by, so that submissions reading no later ones need not take the lock. Read
// without it, written with it.
static volatile UINT64 copies_reached;

// With the lock of dx12/Bridge.h held: for command buffers recorded before
// another submission had finish_transfers hand the copies they read to the
// D3D12 device. The wait of that submission does not order them.
static VkSemaphore wait_for_earlier_copies(UINT64 needed, UINT64 *value)
{
	VkSemaphore semaphore;
	UINT64 signalled;

	stats.submits_rewaited++;
	Dx12ShimFence(&signalled);
	if (signalled < needed) {
		Dx12ShimSubmit();
		Dx12ShimFence(&signalled);
	}
	if (value) {
		semaphore = shim_semaphore(Dx12ShimFence(NULL));
		if (semaphore) {
			// Less than needed only for a value of a device before
			*value = min(needed, signalled);
			chained_value = *value;
			return semaphore;
		}
	}
	if (SUCCEEDED(Dx12ShimWait(needed, L"for copies a Vulkan submission reads")) && needed > copies_reached)
		copies_reached = needed;
	return VK_NULL_HANDLE;
}

VkSemaphore VkModsBeforeSubmit(VkQueue queue, UINT64 *value, bool shown, UINT64 needed)
{
	VkSemaphore semaphore;
	UINT64 signalled;

	if (ShimNative()) {
		VkShimBeforeSubmit(queue, needed);
		return VK_NULL_HANDLE;
	}
	if (!transfers_pending && needed <= copies_reached)
		return VK_NULL_HANDLE;
	// Frame generation submits work of its own while the game records, to
	// a queue of its own: the wait would be that submission's, and the
	// game's draws left to read what is not there yet
	if (!shown) {
		InterlockedIncrement(&submits_apart);
		return VK_NULL_HANDLE;
	}

	Dx12ShimLock();
	if (needed && dx12_shim && (Dx12ShimFence(&signalled), needed <= signalled))
		stats.submits_after_copies++;
	semaphore = finish_transfers(queue, value);
	if (!semaphore && needed && dx12_shim) {
		if (!Dx12ShimFenceReached(needed))
			semaphore = wait_for_earlier_copies(needed, value);
		else if (needed > copies_reached)
			copies_reached = needed;
	}
	Dx12ShimUnlock();
	return semaphore;
}

// Where a shader of the game is to read from, and how far
struct ModBuffer {
	VkBuffer buffer;
	VkDeviceSize offset, range;
	auto operator<=>(const ModBuffer &) const = default;
};

struct Brought {
	// ShimResource::version of the contents
	UINT64 version;
	ModBuffer buffer;
	// The value the D3D12 fence reaches once the copy to a shared buffer is done, 0 if
	// the contents are not in one
	UINT64 fence;
};

// Those of this frame, by resource, offset and size: a mesh is drawn in parts
// with the same of everything, and a skeleton is put together once for all
// the meshes it moves
static std::map<std::tuple<ShimResource*, UINT64, UINT64>, Brought> brought;

static bool bring_buffer_copy(ShimResource *resource, UINT64 offset, UINT64 bytes, UINT64 reach, ModBuffer *buffer,
		ShimResource *copy_source = nullptr)
{
	auto key = std::make_tuple(resource, offset, bytes);
	const BYTE *data;
	BYTE *dst;

	if (!ShimUploadShadow(resource, offset, bytes))
		return false;

	auto found = brought.find(key);
	if (found != brought.end() && found->second.version == resource->version) {
		*buffer = found->second.buffer;
		if (found->second.fence)
			reads_shim(found->second.fence);
		return true;
	}
	UINT64 fence = 0;

	reach = max(reach, bytes);
	buffer->range = reach;

	data = buffer_contents(resource);
	if (data && offset + bytes > resource->shadow.size())
		data = NULL;
	if (!data && !ShimNative() && ((copy_source && share_from_gpu(copy_source, offset, bytes, reach, &buffer->buffer, &buffer->offset))
			|| share_from_gpu(resource, offset, bytes, reach, &buffer->buffer, &buffer->offset))) {
		stats.brought_from_gpu++;
		fence = Dx12ShimPendingFence();
		reads_shim(fence);
	} else {
		dst = transient_bytes(bytes, reach, &buffer->buffer, &buffer->offset);
		if (!dst)
			return false;
		if (data) {
			memcpy(dst, data + offset, (size_t)bytes);
		} else {
			if (ShimNative() ? !VkShimCopyOut(resource, offset, bytes, buffer->buffer, buffer->offset)
			    : !transfer_from_gpu(resource, offset, bytes, dst))
				return false;
			stats.brought_from_gpu++;
		}
	}
	stats.brought++;
	stats.brought_bytes += bytes;

	resource->mirrored = true;
	brought[key] = { resource->version, *buffer, fence };
	return true;
}

static bool bring_buffer(ShimResource *resource, UINT64 offset, UINT64 bytes, UINT64 reach, ModBuffer *buffer,
		ShimResource *copy_source = nullptr)
{
	// A retained SRV can outlive both the draw and its entry in constants_sources.
	auto source = constants_sources.find(resource);
	if (resource->foreign && source == constants_sources.end())
		return false;
	if (source == constants_sources.end() || (std::get<3>(source->second.key) && !published_this_frame(source->second.key)))
		return bring_buffer_copy(resource, offset, bytes, reach, buffer, copy_source);
	const ConstantsKey &game = source->second.key;
	if (offset >= std::get<2>(game))
		return false;
	buffer->buffer = std::get<0>(game);
	buffer->offset = std::get<1>(game) + offset;
	buffer->range = min(bytes, std::get<2>(game) - offset);
	return true;
}

// -----------------------------------------------------------------------------
// The textures of the mods
//
// A texture a mod sets for the pixel shader is one of the D3D12 device, where
// the engine put what it read from a file. The shader of the game samples an
// image of the game's device, so one is made for each, and filled with what
// is copied out of the D3D12 resource the way the contents of a buffer are.
// From there to the image takes commands of our own, which go to the queue
// the game is about to hand its own to.

static const struct {
	DXGI_FORMAT dxgi;
	VkFormat vk;
} texture_formats[] = {
	{ DXGI_FORMAT_R8G8B8A8_TYPELESS, VK_FORMAT_R8G8B8A8_UNORM },
	{ DXGI_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM },
	{ DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, VK_FORMAT_R8G8B8A8_SRGB },
	{ DXGI_FORMAT_B8G8R8A8_TYPELESS, VK_FORMAT_B8G8R8A8_UNORM },
	{ DXGI_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM },
	{ DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, VK_FORMAT_B8G8R8A8_SRGB },
	{ DXGI_FORMAT_R8_UNORM, VK_FORMAT_R8_UNORM },
	{ DXGI_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_UNORM },
	{ DXGI_FORMAT_R16_UNORM, VK_FORMAT_R16_UNORM },
	{ DXGI_FORMAT_R16_FLOAT, VK_FORMAT_R16_SFLOAT },
	{ DXGI_FORMAT_R16G16_FLOAT, VK_FORMAT_R16G16_SFLOAT },
	{ DXGI_FORMAT_R32_FLOAT, VK_FORMAT_R32_SFLOAT },
	{ DXGI_FORMAT_R10G10B10A2_UNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32 },
	{ DXGI_FORMAT_R11G11B10_FLOAT, VK_FORMAT_B10G11R11_UFLOAT_PACK32 },
	{ DXGI_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16B16A16_UNORM },
	{ DXGI_FORMAT_R16G16B16A16_FLOAT, VK_FORMAT_R16G16B16A16_SFLOAT },
	{ DXGI_FORMAT_R32G32B32A32_FLOAT, VK_FORMAT_R32G32B32A32_SFLOAT },
	{ DXGI_FORMAT_BC1_TYPELESS, VK_FORMAT_BC1_RGBA_UNORM_BLOCK },
	{ DXGI_FORMAT_BC1_UNORM, VK_FORMAT_BC1_RGBA_UNORM_BLOCK },
	{ DXGI_FORMAT_BC1_UNORM_SRGB, VK_FORMAT_BC1_RGBA_SRGB_BLOCK },
	{ DXGI_FORMAT_BC2_TYPELESS, VK_FORMAT_BC2_UNORM_BLOCK },
	{ DXGI_FORMAT_BC2_UNORM, VK_FORMAT_BC2_UNORM_BLOCK },
	{ DXGI_FORMAT_BC2_UNORM_SRGB, VK_FORMAT_BC2_SRGB_BLOCK },
	{ DXGI_FORMAT_BC3_TYPELESS, VK_FORMAT_BC3_UNORM_BLOCK },
	{ DXGI_FORMAT_BC3_UNORM, VK_FORMAT_BC3_UNORM_BLOCK },
	{ DXGI_FORMAT_BC3_UNORM_SRGB, VK_FORMAT_BC3_SRGB_BLOCK },
	{ DXGI_FORMAT_BC4_TYPELESS, VK_FORMAT_BC4_UNORM_BLOCK },
	{ DXGI_FORMAT_BC4_UNORM, VK_FORMAT_BC4_UNORM_BLOCK },
	{ DXGI_FORMAT_BC4_SNORM, VK_FORMAT_BC4_SNORM_BLOCK },
	{ DXGI_FORMAT_BC5_TYPELESS, VK_FORMAT_BC5_UNORM_BLOCK },
	{ DXGI_FORMAT_BC5_UNORM, VK_FORMAT_BC5_UNORM_BLOCK },
	{ DXGI_FORMAT_BC5_SNORM, VK_FORMAT_BC5_SNORM_BLOCK },
	{ DXGI_FORMAT_BC6H_TYPELESS, VK_FORMAT_BC6H_UFLOAT_BLOCK },
	{ DXGI_FORMAT_BC6H_UF16, VK_FORMAT_BC6H_UFLOAT_BLOCK },
	{ DXGI_FORMAT_BC6H_SF16, VK_FORMAT_BC6H_SFLOAT_BLOCK },
	{ DXGI_FORMAT_BC7_TYPELESS, VK_FORMAT_BC7_UNORM_BLOCK },
	{ DXGI_FORMAT_BC7_UNORM, VK_FORMAT_BC7_UNORM_BLOCK },
	{ DXGI_FORMAT_BC7_UNORM_SRGB, VK_FORMAT_BC7_SRGB_BLOCK },
};

static VkFormat vk_texture_format(DXGI_FORMAT format)
{
	for (const auto &known : texture_formats) {
		if (known.dxgi == format)
			return known.vk;
	}
	return VK_FORMAT_UNDEFINED;
}

const VkDeviceSize IMAGE_BLOCK_BYTES = 64 << 20;

struct ImageBlock {
	VkDeviceMemory memory;
	uint32_t type;
	VkDeviceSize size;
	BlockSpace space;
	// When it was last left empty
	UINT emptied;
};

struct ModTexture {
	// None if one could not be made, which is not tried for every draw
	VkImage image;
	VkImageView view;
	VkImageViewType view_type;
	VkShimResourceState *native;
	VkFormat format;
	ImageBlock *block;
	VkDeviceSize block_offset, block_bytes;
	// ShimResource::version of the contents
	UINT64 version;
	// It has had contents before, which is the layout it is in
	bool filled;
};

struct RetiredTexture {
	ModTexture texture;
	UINT frame;
};

// The contents of an image, where they are in a buffer of the game's device
// by the time the transfers are done
struct Upload {
	VkBuffer buffer;
	bool filled;
	UINT mips, layers;
	std::vector<VkBufferImageCopy> regions;
};

struct UploadCommands {
	VkCommandPool pool;
	VkCommandBuffer cmd;
	UINT frame;
};

static std::vector<ImageBlock*> image_blocks;
static std::unordered_map<ShimResource*, ModTexture> mod_textures;
static std::vector<RetiredTexture> retired_textures;
static std::unordered_map<VkImage, Upload> uploads;
static std::vector<UploadCommands> upload_commands;
static std::unordered_map<VkQueue, uint32_t> queue_families;
static std::unordered_map<uint32_t, VkCommandPool> upload_pools;

const UINT64 TEXTURE_BYTES_PER_FRAME = 64 << 20;
static UINT64 texture_frame_bytes;
static UINT texture_frame;

void VkModsQueue(VkDevice device, VkQueue queue, uint32_t family)
{
	Dx12ShimLock();
	if (device == mods_device)
		queue_families[queue] = family;
	Dx12ShimUnlock();
}

static ImageBlock* place_image(const VkMemoryRequirements *needed, VkDeviceSize *offset)
{
	const VkMemoryPropertyFlags wanted[] = { VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0 };
	VkMemoryAllocateInfo info = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
	VkDeviceSize alignment = max(needed->alignment, (VkDeviceSize)1);
	ImageBlock *block;
	uint32_t type;

	for (ImageBlock *candidate : image_blocks) {
		if ((needed->memoryTypeBits & 1u << candidate->type) && candidate->space.take(needed->size, alignment, offset))
			return candidate;
	}

	Profiling::Spike::Scope spike(Profiling::Spike::VK_MEMORY, L"image block bytes", max(IMAGE_BLOCK_BYTES, needed->size));

	info.allocationSize = max(IMAGE_BLOCK_BYTES, needed->size);
	for (VkMemoryPropertyFlags flags : wanted) {
		for (type = 0; type < memory_properties.memoryTypeCount; type++) {
			VkMemoryPropertyFlags has = memory_properties.memoryTypes[type].propertyFlags;

			if (!(needed->memoryTypeBits & 1u << type) || (has & VK_MEMORY_PROPERTY_PROTECTED_BIT) || (has & flags) != flags)
				continue;

			block = new ImageBlock();
			info.memoryTypeIndex = type;
			if (api.AllocateMemory(mods_device, &info, NULL, &block->memory) != VK_SUCCESS) {
				delete block;
				continue;
			}
			block->type = type;
			block->size = info.allocationSize;
			block->space.init(block->size);
			block->space.take(needed->size, 1, offset);
			image_blocks.push_back(block);
			VkDumpNote("Mods: %llu MB of memory type %u (flags 0x%x) for the textures of the mods, block %Iu\n",
				block->size >> 20, type, has, image_blocks.size());
			return block;
		}
	}
	return NULL;
}

static void destroy_texture(const ModTexture *texture)
{
	if (texture->view)
		api.DestroyImageView(mods_device, texture->view, NULL);
	if (texture->native)
		VkShimReleaseResource(texture->native);
	if (texture->image)
		api.DestroyImage(mods_device, texture->image, NULL);
	if (texture->block) {
		texture->block->space.give_back(texture->block_offset, texture->block_bytes);
		if (!texture->block->space.taken)
			texture->block->emptied = mods_frame;
	}
}

static void free_empty_image_blocks()
{
	size_t kept = 0;

	for (ImageBlock *block : image_blocks) {
		if (block->space.taken || (block->size <= IMAGE_BLOCK_BYTES && mods_frame - block->emptied <= BLOCK_KEEP_FRAMES)) {
			image_blocks[kept++] = block;
			continue;
		}
		api.FreeMemory(mods_device, block->memory, NULL);
		delete block;
	}
	image_blocks.resize(kept);
}

// A descriptor set made with the view of one is held for as long as a buffer
// is after its last draw, and the view has to be there for longer than that
// set: a view made after it may get its handle
static void destroy_retired_textures(bool all)
{
	size_t kept = 0;

	for (const RetiredTexture &retired : retired_textures) {
		if (!all && mods_frame - retired.frame < MIRROR_KEEP_FRAMES + 4) {
			retired_textures[kept++] = retired;
			continue;
		}
		destroy_texture(&retired.texture);
	}
	retired_textures.resize(kept);

	kept = 0;
	for (const UploadCommands &commands : upload_commands) {
		if (!all && mods_frame - commands.frame < MIRROR_KEEP_FRAMES) {
			upload_commands[kept++] = commands;
			continue;
		}
		api.FreeCommandBuffers(mods_device, commands.pool, 1, &commands.cmd);
	}
	upload_commands.resize(kept);
}

static bool make_image(ModTexture *texture, const D3D12_RESOURCE_DESC *desc, VkFormat format, const SpirvBinding *slot)
{
	VkImageCreateInfo info = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	VkImageViewCreateInfo view_info = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
	VkMemoryRequirements needed;
	VkDeviceSize offset;
	Profiling::Spike::Scope spike(Profiling::Spike::VK_TEXTURE_IMAGE, L"texels wide", desc->Width);

	// What the shader of the game samples there
	if (slot->dim == 1) {
		texture->view_type = slot->arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
	} else if (slot->dim == 3 && !slot->arrayed && desc->DepthOrArraySize >= 6 && desc->Width == desc->Height) {
		texture->view_type = VK_IMAGE_VIEW_TYPE_CUBE;
		info.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
	} else {
		return false;
	}

	info.imageType = VK_IMAGE_TYPE_2D;
	info.format = format;
	info.extent.width = (uint32_t)desc->Width;
	info.extent.height = desc->Height;
	info.extent.depth = 1;
	info.mipLevels = desc->MipLevels;
	info.arrayLayers = desc->DepthOrArraySize;
	info.samples = VK_SAMPLE_COUNT_1_BIT;
	info.tiling = VK_IMAGE_TILING_OPTIMAL;
	info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (api.CreateImage(mods_device, &info, NULL, &texture->image) != VK_SUCCESS) {
		texture->image = VK_NULL_HANDLE;
		return false;
	}

	api.GetImageMemoryRequirements(mods_device, texture->image, &needed);
	texture->block = place_image(&needed, &offset);
	if (!texture->block)
		return false;
	texture->block_offset = offset;
	texture->block_bytes = needed.size;
	if (api.BindImageMemory(mods_device, texture->image, texture->block->memory, offset) != VK_SUCCESS)
		return false;

	view_info.image = texture->image;
	view_info.viewType = texture->view_type;
	view_info.format = format;
	view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	view_info.subresourceRange.levelCount = info.mipLevels;
	view_info.subresourceRange.layerCount = texture->view_type == VK_IMAGE_VIEW_TYPE_CUBE ? 6
		: texture->view_type == VK_IMAGE_VIEW_TYPE_2D ? 1 : info.arrayLayers;
	if (api.CreateImageView(mods_device, &view_info, NULL, &texture->view) != VK_SUCCESS) {
		texture->view = VK_NULL_HANDLE;
		return false;
	}

	stats.textures_made++;
	return true;
}

// Has a list of the shim copy what the resource holds to a shared buffer, which
// the image is filled from on the GPU once the fence of the shim is reached:
// finish_transfers has the game's queue wait for it, or waits for it itself
// when it cannot. With the readback of fill_image, a texture a mod writes every
// frame has the thread that submits wait for the D3D12 device every frame.
static bool fill_image_shared(Upload &upload, ShimResource *resource, const D3D12_RESOURCE_DESC *desc,
	const std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> &layouts, const std::vector<UINT64> &row_sizes,
	const std::vector<UINT> &rows, UINT64 total)
{
	const UINT64 align = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
	D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
	SharedBuffer *shared;
	VkDeviceSize at;
	UINT64 start;
	UINT count = (UINT)layouts.size(), i;

	for (i = 0; i < count; i++) {
		const D3D12_SUBRESOURCE_FOOTPRINT &footprint = layouts[i].Footprint;
		// Texels a block of the format is wide and high: 4 for BC formats
		UINT block = rows[i] ? footprint.Height / rows[i] : 0;
		UINT64 block_bytes = block && footprint.Width >= block ? row_sizes[i] / (footprint.Width / block) : 0;

		if (!block || !block_bytes || footprint.RowPitch % block_bytes)
			return false;
	}

	shared = shared_bytes(total + align, total + align, &at);
	if (!shared)
		return false;
	start = ShimAlign(at, align);

	if (!Dx12ShimTransition(resource, D3D12_RESOURCE_STATE_COPY_SOURCE))
		return false;
	src.pResource = resource->resource;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	dst.pResource = shared->resource;
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;

	for (i = 0; i < count; i++) {
		const D3D12_SUBRESOURCE_FOOTPRINT &footprint = layouts[i].Footprint;
		UINT block = footprint.Height / rows[i];
		UINT64 block_bytes = row_sizes[i] / (footprint.Width / block);
		UINT mip = i % desc->MipLevels;
		VkBufferImageCopy region = {};

		src.SubresourceIndex = i;
		dst.PlacedFootprint = layouts[i];
		dst.PlacedFootprint.Offset += start;
		Dx12ShimList()->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);

		region.bufferOffset = start + layouts[i].Offset;
		region.bufferRowLength = (uint32_t)(footprint.RowPitch / block_bytes * block);
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.imageSubresource.mipLevel = mip;
		region.imageSubresource.baseArrayLayer = i / desc->MipLevels;
		region.imageSubresource.layerCount = 1;
		region.imageExtent.width = max((uint32_t)desc->Width >> mip, 1u);
		region.imageExtent.height = max(desc->Height >> mip, 1u);
		region.imageExtent.depth = 1;
		upload.regions.push_back(region);
	}

	shared_copies.push_back({ shared->buffer, start,
		start + ShimAlign(total, 4) <= shared->size ? ShimAlign(total, 4) : VK_WHOLE_SIZE, Dx12ShimPendingFence() });
	upload.buffer = shared->buffer;
	copies_pending = true;
	transfers_pending = true;
	stats.textures_shared++;
	return true;
}

static void queue_upload(ModTexture *texture, Upload &&upload)
{
	// Every upload replaces all mips and layers before any game draw can read
	// them. Only the last source and the layout before the first upload matter.
	Upload &pending = uploads[texture->image];
	upload.filled = pending.buffer ? pending.filled : texture->filled;
	pending = std::move(upload);
	texture->filled = true;
}

// Has a list of the shim copy what the resource holds to where it can be read,
// and from there it goes to a buffer of the game's device for the image
static bool fill_image(ModTexture *texture, ShimResource *resource, const D3D12_RESOURCE_DESC *desc)
{
	UINT count = desc->MipLevels * desc->DepthOrArraySize, i, y;
	std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(count);
	std::vector<UINT64> row_sizes(count);
	std::vector<UINT> rows(count);
	D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
	UINT64 total = 0, start, bytes = 0;
	VkDeviceSize staging_offset;
	Readback *readback;
	Upload upload = {};
	BYTE *staging;
	Profiling::Spike::Scope spike(Profiling::Spike::VK_TEXTURE_COPY, L"texels wide", desc->Width);

	dx12_shim->device->GetCopyableFootprints(desc, 0, count, 0, layouts.data(), rows.data(), row_sizes.data(), &total);
	if (!total || total == UINT64_MAX)
		return false;

	upload.mips = desc->MipLevels;
	upload.layers = desc->DepthOrArraySize;
	if (fill_image_shared(upload, resource, desc, layouts, row_sizes, rows, total)) {
		queue_upload(texture, std::move(upload));
		texture->version = resource->version;
		for (i = 0; i < count; i++)
			stats.textures_bytes += row_sizes[i] * rows[i];
		return true;
	}
	// A row takes no more here than there, and a subresource starts at a
	// multiple of the size of any block of texels
	for (i = 0; i < count; i++)
		bytes = ShimAlign(bytes, 16) + row_sizes[i] * rows[i];

	staging = transient_bytes(bytes, bytes, &upload.buffer, &staging_offset);
	readback = staging ? readback_space(total, &start) : NULL;
	if (!readback)
		return false;

	// After this, so that what the engine has yet to write is written
	if (!Dx12ShimTransition(resource, D3D12_RESOURCE_STATE_COPY_SOURCE))
		return false;
	src.pResource = resource->resource;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	dst.pResource = readback->resource;
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;

	bytes = 0;
	for (i = 0; i < count; i++) {
		const BYTE *from = readback->data + start + layouts[i].Offset;
		UINT mip = i % desc->MipLevels;
		VkBufferImageCopy region = {};

		src.SubresourceIndex = i;
		dst.PlacedFootprint = layouts[i];
		dst.PlacedFootprint.Offset += start;
		Dx12ShimList()->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);

		bytes = ShimAlign(bytes, 16);
		if (layouts[i].Footprint.RowPitch == row_sizes[i]) {
			transfers.push_back({ from, staging + bytes, (size_t)(row_sizes[i] * rows[i]), Dx12ShimPendingFence() });
		} else {
			for (y = 0; y < rows[i]; y++) {
				transfers.push_back({ from + (size_t)y * layouts[i].Footprint.RowPitch,
					staging + bytes + y * row_sizes[i], (size_t)row_sizes[i], Dx12ShimPendingFence() });
			}
		}

		region.bufferOffset = staging_offset + bytes;
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.imageSubresource.mipLevel = mip;
		region.imageSubresource.baseArrayLayer = i / desc->MipLevels;
		region.imageSubresource.layerCount = 1;
		region.imageExtent.width = max((uint32_t)desc->Width >> mip, 1u);
		region.imageExtent.height = max(desc->Height >> mip, 1u);
		region.imageExtent.depth = 1;
		upload.regions.push_back(region);
		bytes += row_sizes[i] * rows[i];
	}

	queue_upload(texture, std::move(upload));
	transfers_pending = true;

	texture->version = resource->version;
	stats.textures_bytes += bytes;
	return true;
}

// The image for what a mod has set where the shader of the game samples a
// texture, none if there cannot be one
static VkImageView bring_texture(const ShimView *view, const SpirvBinding *slot)
{
	ShimResource *resource = view->resource;
	D3D12_RESOURCE_DESC desc;
	ModTexture *texture;
	VkFormat format = vk_texture_format(view->format);
	UINT64 copied;

	if ((ShimNative() ? !resource->vk : !resource->resource) || queue_families.empty())
		return VK_NULL_HANDLE;

	const bool direct = ShimNative() && resource->read_only_file && format && slot->dim == 1 && !slot->arrayed
		&& resource->dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D && resource->desc.SampleDesc.Count == 1
		&& resource->desc.DepthOrArraySize == 1 && !view->range.mip && view->range.mips == resource->desc.MipLevels;
	auto found = mod_textures.find(resource);
	if (found != mod_textures.end() && found->second.native && (!direct || found->second.version != resource->version
			|| resource->write_pending || found->second.format != format)) {
		retired_textures.push_back({ found->second, mods_frame });
		mod_textures.erase(found);
		found = mod_textures.end();
	}
	if (found != mod_textures.end()) {
		texture = &found->second;
		const auto expected = slot->dim == 3 ? VK_IMAGE_VIEW_TYPE_CUBE :
			slot->arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
		if (!texture->view || texture->view_type != expected)
			return VK_NULL_HANDLE;
		if (texture->filled && texture->version == resource->version && !resource->write_pending)
			return texture->view;
	} else {
		desc = ShimNative() ? resource->desc : resource->resource->GetDesc();
		if (!format)
			format = vk_texture_format(desc.Format);

		texture = &mod_textures[resource];
		resource->mirrored = true;
		if (direct && (texture->native = VkShimAcquireFileImage(mods_device, resource, format, &texture->view))) {
			texture->view_type = VK_IMAGE_VIEW_TYPE_2D;
			texture->version = resource->version;
			texture->format = format;
			texture->filled = true;
			stats.direct_images++;
			return texture->view;
		}
		if (resource->dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 || !format
		    || !make_image(texture, &desc, format, slot)) {
			destroy_texture(texture);
			*texture = {};
			stats.textures_failed++;
			return VK_NULL_HANDLE;
		}
	}

	// The rest of what a mod has just had loaded is there some frames
	// later, rather than all of it after one frame that takes that long
	if (texture_frame != mods_frame) {
		texture_frame = mods_frame;
		texture_frame_bytes = 0;
	}
	copied = stats.textures_bytes;
	if (ShimNative()) {
		if (!VkShimCopyImageOut(resource, texture->image, texture->filled))
			return texture->filled ? texture->view : VK_NULL_HANDLE;
		texture->filled = true;
		texture->version = resource->version;
		return texture->view;
	}
	desc = resource->resource->GetDesc();
	if (texture_frame_bytes >= TEXTURE_BYTES_PER_FRAME || !fill_image(texture, resource, &desc))
		return texture->filled ? texture->view : VK_NULL_HANDLE;
	texture_frame_bytes += stats.textures_bytes - copied;
	return texture->view;
}

// With the lock of dx12/Bridge.h held, by the one using the queue. semaphore,
// at value, is signalled once the copies of the shim to shared buffers the
// uploads read from are done; none if they were waited for here.
static void submit_uploads(VkQueue queue, VkSemaphore semaphore, UINT64 value)
{
	VkCommandPoolCreateInfo pool_info = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
	VkCommandBufferAllocateInfo cmd_info = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
	VkCommandBufferBeginInfo begin = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
	VkSubmitInfo submit = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
	VkD3D12FenceSubmitInfoKHR fence_values = { VK_STRUCTURE_TYPE_D3D12_FENCE_SUBMIT_INFO_KHR };
	const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	VkCommandBuffer cmd;
	VkCommandPool *pool;

	if ((uploads.empty() && zero_fills.empty()) || !mods_device)
		return;

	auto family = queue_families.find(queue);
	if (!dx12_shim || family == queue_families.end()) {
		// Nothing can be done for them later either: the buffers they
		// are in are given out again
		uploads.clear();
		zero_fills.clear();
		return;
	}

	pool = &upload_pools[family->second];
	pool_info.queueFamilyIndex = family->second;
	cmd_info.commandBufferCount = 1;
	cmd_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	if ((!*pool && api.CreateCommandPool(mods_device, &pool_info, NULL, pool) != VK_SUCCESS)
	    || (cmd_info.commandPool = *pool, api.AllocateCommandBuffers(mods_device, &cmd_info, &cmd) != VK_SUCCESS)) {
		uploads.clear();
		zero_fills.clear();
		return;
	}
	upload_commands.push_back({ *pool, cmd, mods_frame });

	if (api.BeginCommandBuffer(cmd, &begin) != VK_SUCCESS) {
		uploads.clear();
		zero_fills.clear();
		return;
	}
	if (!zero_fills.empty()) {
		VkMemoryBarrier barrier = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };

		for (const SharedCopy &fill : zero_fills)
			api.CmdFillBuffer(cmd, fill.buffer, fill.at, fill.fill_bytes, 0);
		zero_fills.clear();
		barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
		api.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
			1, &barrier, 0, NULL, 0, NULL);
	}
	if (!uploads.empty()) {
		std::vector<VkImageMemoryBarrier> barriers;
		barriers.reserve(uploads.size());
		for (const auto &[image, upload] : uploads) {
			VkImageMemoryBarrier barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };

			barrier.srcAccessMask = upload.filled ? VK_ACCESS_SHADER_READ_BIT : 0;
			barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			barrier.oldLayout = upload.filled ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
			barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.image = image;
			barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
			barrier.subresourceRange.levelCount = upload.mips;
			barrier.subresourceRange.layerCount = upload.layers;
			barriers.push_back(barrier);
		}
		api.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
			0, NULL, 0, NULL, (uint32_t)barriers.size(), barriers.data());

		for (const auto &[image, upload] : uploads)
			api.CmdCopyBufferToImage(cmd, upload.buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				(uint32_t)upload.regions.size(), upload.regions.data());

		for (auto &barrier : barriers) {
			barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
			barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		}
		api.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
			0, NULL, 0, NULL, (uint32_t)barriers.size(), barriers.data());
	}
	uploads.clear();
	if (api.EndCommandBuffer(cmd) != VK_SUCCESS)
		return;

	submit.commandBufferCount = 1;
	submit.pCommandBuffers = &cmd;
	if (semaphore) {
		fence_values.waitSemaphoreValuesCount = 1;
		fence_values.pWaitSemaphoreValues = &value;
		submit.pNext = &fence_values;
		submit.waitSemaphoreCount = 1;
		submit.pWaitSemaphores = &semaphore;
		submit.pWaitDstStageMask = &wait_stage;
	}
	api.QueueSubmit(queue, 1, VkGpuTimingSubmit(queue, 1, &submit, semaphore != VK_NULL_HANDLE,
		semaphore && !Dx12ShimFenceReached(value), true), VK_NULL_HANDLE);
}

void VkScopeForgetResource(ShimResource *resource)
{
	auto found = mirrors.find(resource);
	auto texture = mod_textures.find(resource);

	if (texture != mod_textures.end()) {
		retired_textures.push_back({ texture->second, mods_frame });
		mod_textures.erase(texture);
	}
	auto first = brought.lower_bound(std::make_tuple(resource, (UINT64)0, (UINT64)0));
	auto last = first;

	// Its address may be that of another before the frame is over
	while (last != brought.end() && std::get<0>(last->first) == resource)
		++last;
	brought.erase(first, last);

	if (found == mirrors.end())
		return;
	retire_mirror(&found->second);
	mirrors.erase(found);
}

static void destroy_mod_sets();
static void destroy_variants(bool all);
static void destroy_fences();
static void forget_patching();

static void configure_pipeline_cache()
{
	vk_mod_pipeline_cache.configure(G->CACHE_SHADERS && G->vk_cache_pipelines ? G->SHADER_CACHE_PATH : nullptr);
}

void VkModsDevice(VkDevice device, VkPhysicalDevice physical_device, const VkModsApi *functions, bool stores, bool independent,
		PFN_vkGetMemoryWin32HandlePropertiesKHR handle_properties_function, PFN_vkImportSemaphoreWin32HandleKHR import_semaphore_function)
{
	const void *const *function = (const void *const *)functions;
	size_t i;

	for (i = 0; i < sizeof(*functions) / sizeof(void*); i++) {
		if (!function[i]) {
			VkDumpNote("*** Mods: a function of the Vulkan device was not found, mods cannot draw\n");
			return;
		}
	}

	Dx12ShimLock();
	// The first there is: the buffers are of one device
	if (!mods_device) {
		VkPhysicalDeviceProperties properties;

		api = *functions;
		api.GetPhysicalDeviceMemoryProperties(physical_device, &memory_properties);
		api.GetPhysicalDeviceProperties(physical_device, &properties);
		device_limits = properties.limits;
		vk_mod_pipeline_cache.attach(device, api.GetDeviceProcAddr, properties);
		configure_pipeline_cache();
		null_descriptor = false;
		fragment_stores = stores;
		independent_blend = independent;
		mods_physical_device = physical_device;
		mods_device_key = *(void**)device;
		mods_device = device;
		device_lost = false;
		shader_recovery = std::make_shared<ShaderRecovery::Queue>();
		handle_properties = handle_properties_function;
		sharing_retry_frames = 0;
		import_semaphore = import_semaphore_function;
		chaining_failed = false;
	}
	Dx12ShimUnlock();
}

static void reset_frame_submission();
static void forget_device_descriptors(VkDevice device);

void VkModsForgetDevice(VkDevice device)
{
	// Before the lock of dx12/Bridge.h, as VkModsRetirePipelineObject
	AcquireSRWLockExclusive(&vk_variant_build_lock);
	Dx12ShimLock();
	if (device == mods_device) {
		shader_recovery->lost = true;
		vk_mod_pipeline_cache.detach(device_lost);
		forget_patching();
		for (const auto &[pass, load] : render_passes)
			if (load.handle)
				api.DestroyRenderPass(device, load.handle, nullptr);
		AcquireSRWLockExclusive(&registry_lock);
		render_passes.clear();
		ReleaseSRWLockExclusive(&registry_lock);
		framebuffers.clear();
		for (auto &mirror : mirrors) {
			mirror.first->mirrored = false;
			if (mirror.second.native)
				VkShimReleaseResource(mirror.second.native);
			else if (!mirror.second.shared)
				api.DestroyBuffer(mods_device, mirror.second.buffer, NULL);
		}
		mirrors.clear();
		destroy_retired_mirrors(true);
		destroy_shared_buffers(true);
		destroy_shim_semaphores();
		destroy_fences();
		copies_pending = false;
		copies_reached = 0;
		destroy_mod_sets();
		destroy_variants(true);
		// What is still to be copied would be copied to memory that goes
		transfers.clear();
		uploads.clear();
		transfers_pending = false;
		for (auto &texture : mod_textures) {
			texture.first->mirrored = false;
			destroy_texture(&texture.second);
		}
		mod_textures.clear();
		destroy_retired_textures(true);
		for (auto &pool : upload_pools)
			api.DestroyCommandPool(mods_device, pool.second, NULL);
		upload_pools.clear();
		queue_families.clear();
		for (ImageBlock *block : image_blocks) {
			api.FreeMemory(mods_device, block->memory, NULL);
			delete block;
		}
		image_blocks.clear();
		brought.clear();
		for (Transient &transient : transients)
			api.DestroyBuffer(mods_device, transient.buffer, NULL);
		transients.clear();
		if (zero_constants) {
			api.DestroyBuffer(mods_device, zero_constants, NULL);
			zero_constants = VK_NULL_HANDLE;
		}
		for (MirrorBlock *block : mirror_blocks) {
			api.FreeMemory(mods_device, block->memory, NULL);
			delete block;
		}
		mirror_blocks.clear();
		forget_unused_constants(true);
		reset_frame_submission();
		mods_device = NULL;
		mods_device_key = NULL;
	}
	Dx12ShimUnlock();
	ReleaseSRWLockExclusive(&vk_variant_build_lock);
	forget_device_descriptors(device);
}

// -----------------------------------------------------------------------------
// Descriptor sets: the buffers the game has at the bindings its shaders read

const UINT MAX_DYNAMIC = 16;
const UINT MAX_BINDINGS = 256;

struct SetBinding {
	bool buffer, dynamic;
	// Not what a set can be given from another: a sampler the layout has
	// for good
	bool fixed;
	VkDescriptorType type;
	UINT count;
	// Of its first descriptor among those of the set that are buffers, and
	// among those that are bound with an offset
	UINT first, first_dynamic;
	// A texture a shader samples, and its first among those of the set
	bool image, update_after_bind;
	UINT first_image;
};

struct DescriptorLayout {
	// By binding number
	std::vector<SetBinding> bindings;
	std::vector<UINT> active_bindings;
	UINT buffers, dynamic, images;
	// What a pool needs for a set of it. None if a set like one of the
	// game's cannot be made here.
	std::vector<VkDescriptorPoolSize> pool_sizes;
};

struct SetBuffer {
	VkBuffer buffer;
	VkDeviceSize offset, range;
	unsigned stamp{};

	bool operator==(const SetBuffer &) const = default;
};

struct SetImage {
	VkImageView view{};
	VkImageLayout layout{};
	unsigned stamp{};

	bool operator==(const SetImage &) const = default;
};

struct DescriptorPool {
	// Sets allocated before the last reset or destruction of the pool are gone
	UINT64 resets = 0;
};

struct DescriptorSet {
	std::shared_ptr<const DescriptorLayout> layout;
	VkDevice device;
	const DescriptorPool *pool;
	UINT64 pool_resets;
	VkDescriptorSetLayout layout_handle;
	std::vector<SetBuffer> buffers;
	std::vector<SetImage> images;
	UINT64 generation;
	// Copies and templates may include descriptors we could not observe.
	bool compare_writes = true;
};

// With descriptor_lock held: the image a shader samples at the binding
static VkImageView bound_image(const DescriptorSet *set, UINT binding)
{
	if (!set || binding >= set->layout->bindings.size())
		return VK_NULL_HANDLE;
	const SetBinding &bound = set->layout->bindings[binding];
	return bound.image && bound.count ? set->images[bound.first_image].view : VK_NULL_HANDLE;
}

static SRWLOCK descriptor_lock = SRWLOCK_INIT;
static std::unordered_map<VkDescriptorSetLayout, std::shared_ptr<const DescriptorLayout>> set_layouts;
static std::unordered_map<VkDescriptorSet, DescriptorSet> descriptor_sets;
// Never freed, as sets of a pool destroyed point to it: one destroyed is given
// to the next pool made, its count of resets going on
static std::deque<DescriptorPool> descriptor_pool_storage;
static std::vector<DescriptorPool*> free_descriptor_pools;
static std::map<std::pair<VkDevice, VkDescriptorPool>, DescriptorPool*> descriptor_pools;
static UINT64 descriptor_set_generation;

// For the report, with descriptor_lock held: sets allocated, and updates of
// buffers by vkUpdateDescriptorSets and by a template
static unsigned sets_allocated, sets_written, sets_written_by_template;
static volatile LONG set_layouts_kept;

static bool is_buffer_descriptor(VkDescriptorType type)
{
	return type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC
		|| type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}

static bool is_image_descriptor(VkDescriptorType type)
{
	return type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
		type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
}

void VkModsSetLayout(VkDescriptorSetLayout handle, const VkDescriptorSetLayoutCreateInfo *info)
{
	std::shared_ptr<DescriptorLayout> layout = std::make_shared<DescriptorLayout>();
	const VkDescriptorSetLayoutBindingFlagsCreateInfo *flags = (const VkDescriptorSetLayoutBindingFlagsCreateInfo*)
		find_in_chain(info->pNext, VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO);
	// Sets of the kinds that take a pool or an allocation of their kind
	bool plain = !info->flags;
	uint32_t i, counts[VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT + 1] = {};

	layout->buffers = 0;
	layout->dynamic = 0;
	layout->images = 0;
	for (i = 0; info->pBindings && i < info->bindingCount; i++) {
		const VkDescriptorSetLayoutBinding *described = &info->pBindings[i];
		SetBinding *binding;

		if (flags && i < flags->bindingCount && (flags->pBindingFlags[i]
				& (VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT)))
			plain = false;
		if (described->binding >= MAX_BINDINGS || described->descriptorType > VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
			plain = false;
			continue;
		}
		counts[described->descriptorType] += described->descriptorCount;

		if (layout->bindings.size() <= described->binding)
			layout->bindings.resize(described->binding + 1);
		binding = &layout->bindings[described->binding];
		binding->buffer = is_buffer_descriptor(described->descriptorType);
		binding->image = is_image_descriptor(described->descriptorType);
		binding->update_after_bind = flags && i < flags->bindingCount && (flags->pBindingFlags[i] & VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT);
		binding->dynamic = described->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC
			|| described->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
		binding->fixed = described->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER && described->pImmutableSamplers;
		binding->type = described->descriptorType;
		binding->count = described->descriptorCount;
	}
	for (i = 0; plain && i < ARRAYSIZE(counts); i++) {
		if (counts[i])
			layout->pool_sizes.push_back({ (VkDescriptorType)i, counts[i] });
	}
	// The offsets a set is bound with are in the order of its bindings
	for (i = 0; i < layout->bindings.size(); i++) {
		SetBinding &binding = layout->bindings[i];
		if (binding.count)
			layout->active_bindings.push_back(i);
		if (binding.image) {
			binding.first_image = layout->images;
			layout->images += binding.count;
		}
		if (!binding.buffer)
			continue;
		binding.first = layout->buffers;
		layout->buffers += binding.count;
		if (!binding.dynamic)
			continue;
		binding.first_dynamic = layout->dynamic;
		layout->dynamic += binding.count;
	}

	AcquireSRWLockExclusive(&descriptor_lock);
	set_layouts[handle] = layout;
	ReleaseSRWLockExclusive(&descriptor_lock);
}

void VkModsSetLayoutKept()
{
	InterlockedIncrement(&set_layouts_kept);
}

void VkModsForgetSetLayout(VkDescriptorSetLayout layout)
{
	Dx12ShimLock();
	AcquireSRWLockExclusive(&descriptor_lock);
	set_layouts.erase(layout);
	ReleaseSRWLockExclusive(&descriptor_lock);
	Dx12ShimUnlock();
}

void VkModsSetsAllocated(VkDevice device, const VkDescriptorSetAllocateInfo *info, const VkDescriptorSet *sets)
{
	AcquireSRWLockExclusive(&descriptor_lock);
	sets_allocated += info->descriptorSetCount;
	DescriptorPool *&pool = descriptor_pools[{ device, info->descriptorPool }];
	if (!pool && free_descriptor_pools.empty()) {
		pool = &descriptor_pool_storage.emplace_back();
	} else if (!pool) {
		pool = free_descriptor_pools.back();
		free_descriptor_pools.pop_back();
	}
	for (uint32_t i = 0; i < info->descriptorSetCount; i++) {
		auto &set = descriptor_sets[sets[i]];
		set.device = device;
		set.pool = pool;
		set.pool_resets = pool->resets;
		auto layout = set_layouts.find(info->pSetLayouts[i]);
		set.layout = layout != set_layouts.end() ? layout->second : nullptr;
		set.layout_handle = info->pSetLayouts[i];
		set.generation = ++descriptor_set_generation;
		set.compare_writes = true;
		set.buffers.assign(set.layout ? set.layout->buffers : 0, SetBuffer{});
		set.images.assign(set.layout ? set.layout->images : 0, SetImage{});
	}
	ReleaseSRWLockExclusive(&descriptor_lock);
}

void VkModsFreeDescriptorSets(VkDevice device, VkDescriptorPool pool, uint32_t count, const VkDescriptorSet *sets)
{
	AcquireSRWLockExclusive(&descriptor_lock);
	auto owner = descriptor_pools.find({ device, pool });
	for (uint32_t i = 0; owner != descriptor_pools.end() && i < count; i++) {
		auto found = descriptor_sets.find(sets[i]);
		if (found != descriptor_sets.end() && found->second.pool == owner->second)
			found->second.layout.reset();
	}
	ReleaseSRWLockExclusive(&descriptor_lock);
}

void VkModsDescriptorPoolReset(VkDevice device, VkDescriptorPool pool)
{
	AcquireSRWLockExclusive(&descriptor_lock);
	auto found = descriptor_pools.find({ device, pool });
	if (found != descriptor_pools.end())
		found->second->resets++;
	ReleaseSRWLockExclusive(&descriptor_lock);
}

// With descriptor_lock held
static void free_descriptor_pool(DescriptorPool *pool)
{
	pool->resets++;
	free_descriptor_pools.push_back(pool);
}

void VkModsForgetDescriptorPool(VkDevice device, VkDescriptorPool pool)
{
	AcquireSRWLockExclusive(&descriptor_lock);
	auto found = descriptor_pools.find({ device, pool });
	if (found != descriptor_pools.end()) {
		free_descriptor_pool(found->second);
		descriptor_pools.erase(found);
	}
	ReleaseSRWLockExclusive(&descriptor_lock);
}

// The descriptor a write or a copy has got to, which goes on into the bindings
// after the one it started at. With descriptor_lock held. False past the last
// of the set; buffer is NULL for one that is no buffer, image for one that is
// no texture.
static bool next_descriptor(DescriptorSet *set, uint32_t *binding, uint32_t *element, SetBuffer **buffer, SetImage **image)
{
	const std::vector<SetBinding> &bindings = set->layout->bindings;

	while (*binding < bindings.size() && *element >= bindings[*binding].count) {
		*element = 0;
		++*binding;
	}
	if (*binding >= bindings.size())
		return false;

	*buffer = bindings[*binding].buffer ? &set->buffers[bindings[*binding].first + *element] : NULL;
	*image = bindings[*binding].image ? &set->images[bindings[*binding].first_image + *element] : NULL;
	++*element;
	return true;
}

static DescriptorSet* find_set(VkDescriptorSet handle)
{
	auto found = descriptor_sets.find(handle);

	if (found == descriptor_sets.end() || !found->second.layout || found->second.pool_resets != found->second.pool->resets)
		return nullptr;
	return &found->second;
}

void VkModsSetsUpdated(uint32_t write_count, const VkWriteDescriptorSet *writes, uint32_t copy_count, const VkCopyDescriptorSet *copies)
{
	uint32_t i, j, binding, element, src_binding, src_element;
	SetBuffer *buffer, *src_buffer;
	SetImage *image, *src_image;
	DescriptorSet *set, *src;
	bool any = copy_count != 0;

	for (i = 0; i < write_count && !any; i++)
		any = is_buffer_descriptor(writes[i].descriptorType) && writes[i].pBufferInfo;

	AcquireSRWLockExclusive(&descriptor_lock);
	sets_written += any;

	for (i = 0; i < write_count; i++) {
		const VkWriteDescriptorSet *write = &writes[i];
		bool buffers = is_buffer_descriptor(write->descriptorType) && write->pBufferInfo;
		bool images = is_image_descriptor(write->descriptorType) && write->pImageInfo;

		if (!(set = find_set(write->dstSet)))
			continue;
		if (!buffers && !images) {
			set->generation = ++descriptor_set_generation;
			continue;
		}
		if (write->pNext)
			set->compare_writes = false;
		const bool compare = set->compare_writes && (buffers || write->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
		bool changed = !compare;
		binding = write->dstBinding;
		element = write->dstArrayElement;
		for (j = 0; j < write->descriptorCount && next_descriptor(set, &binding, &element, &buffer, &image); j++) {
			if (buffer && buffers) {
				const auto &info = write->pBufferInfo[j];
				const auto stamp = compare ? resource_stamp((uintptr_t)info.buffer).load(std::memory_order_acquire) : 0;
				const SetBuffer next{info.buffer, info.offset, info.range, stamp};
				changed = changed || !info.buffer || *buffer != next;
				*buffer = next;
			} else if (image && images) {
				const auto &info = write->pImageInfo[j];
				const auto stamp = compare ? resource_stamp((uintptr_t)info.imageView).load(std::memory_order_acquire) : 0;
				const SetImage next{info.imageView, info.imageLayout, stamp};
				changed = changed || !info.imageView || *image != next;
				*image = next;
			} else {
				changed = true;
			}
		}
		if (changed || j != write->descriptorCount)
			set->generation = ++descriptor_set_generation;
	}

	for (i = 0; i < copy_count; i++) {
		const VkCopyDescriptorSet *copy = &copies[i];

		if (!(set = find_set(copy->dstSet)))
			continue;
		set->generation = ++descriptor_set_generation;
		set->compare_writes = false;
		if (!(src = find_set(copy->srcSet)))
			continue;
		binding = copy->dstBinding;
		element = copy->dstArrayElement;
		src_binding = copy->srcBinding;
		src_element = copy->srcArrayElement;
		for (j = 0; j < copy->descriptorCount && next_descriptor(set, &binding, &element, &buffer, &image)
				&& next_descriptor(src, &src_binding, &src_element, &src_buffer, &src_image); j++) {
			if (buffer && src_buffer)
				*buffer = *src_buffer;
			if (image && src_image)
				*image = *src_image;
		}
	}

	ReleaseSRWLockExclusive(&descriptor_lock);
}

// Of a template for updating a set, the entries that are for buffers or for
// textures
struct DescriptorTemplate {
	VkDevice device;
	std::vector<VkDescriptorUpdateTemplateEntry> entries;
	std::optional<VkPipelineBindPoint> push_bind_point;
};
static std::unordered_map<VkDescriptorUpdateTemplate, DescriptorTemplate> descriptor_templates;

void VkModsUpdateTemplate(VkDevice device, VkDescriptorUpdateTemplate handle, const VkDescriptorUpdateTemplateCreateInfo *info)
{
	DescriptorTemplate descriptor_template{ device, {}, std::nullopt };
	uint32_t i;

	// One for push descriptors is of no set
	for (i = 0; info->templateType == VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET && i < info->descriptorUpdateEntryCount; i++) {
		if (is_buffer_descriptor(info->pDescriptorUpdateEntries[i].descriptorType)
		    || is_image_descriptor(info->pDescriptorUpdateEntries[i].descriptorType))
			descriptor_template.entries.push_back(info->pDescriptorUpdateEntries[i]);
	}

	if (info->templateType == VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR)
		descriptor_template.push_bind_point = info->pipelineBindPoint;

	AcquireSRWLockExclusive(&descriptor_lock);
	descriptor_templates.insert_or_assign(handle, std::move(descriptor_template));
	ReleaseSRWLockExclusive(&descriptor_lock);
}

void VkModsForgetDescriptorTemplate(VkDevice device, VkDescriptorUpdateTemplate handle)
{
	AcquireSRWLockExclusive(&descriptor_lock);
	auto found = descriptor_templates.find(handle);
	if (found != descriptor_templates.end() && found->second.device == device)
		descriptor_templates.erase(found);
	ReleaseSRWLockExclusive(&descriptor_lock);
}

static void forget_device_descriptors(VkDevice device)
{
	AcquireSRWLockExclusive(&descriptor_lock);
	std::erase_if(descriptor_sets, [device](const auto &entry) { return entry.second.device == device; });
	for (auto pool = descriptor_pools.begin(); pool != descriptor_pools.end();) {
		if (pool->first.first == device) {
			free_descriptor_pool(pool->second);
			pool = descriptor_pools.erase(pool);
		} else {
			++pool;
		}
	}
	std::erase_if(descriptor_templates, [device](const auto &entry) { return entry.second.device == device; });
	ReleaseSRWLockExclusive(&descriptor_lock);
}

void VkModsSetUpdatedWithTemplate(VkDescriptorSet handle, VkDescriptorUpdateTemplate update_template, const void *data)
{
	uint32_t j, binding, element;
	DescriptorSet *set;
	SetImage *image;
	SetBuffer *buffer;

	if (!data)
		return;

	AcquireSRWLockExclusive(&descriptor_lock);
	auto found = descriptor_templates.find(update_template);
	set = find_set(handle);
	if (set) {
		set->generation = ++descriptor_set_generation;
		set->compare_writes = false;
	}
	if (found != descriptor_templates.end() && !found->second.entries.empty() && set) {
		sets_written_by_template++;
		for (const VkDescriptorUpdateTemplateEntry &entry : found->second.entries) {
			bool buffers = is_buffer_descriptor(entry.descriptorType);

			binding = entry.dstBinding;
			element = entry.dstArrayElement;
			for (j = 0; j < entry.descriptorCount && next_descriptor(set, &binding, &element, &buffer, &image); j++) {
				const BYTE *at = (const BYTE*)data + entry.offset + j * entry.stride;

				if (buffer && buffers) {
					const VkDescriptorBufferInfo *info = (const VkDescriptorBufferInfo*)at;

					*buffer = { info->buffer, info->offset, info->range };
				} else if (image && !buffers) {
					*image = {((const VkDescriptorImageInfo*)at)->imageView, ((const VkDescriptorImageInfo*)at)->imageLayout};
				}
			}
		}
	}
	ReleaseSRWLockExclusive(&descriptor_lock);
}

// -----------------------------------------------------------------------------
// The textures of the game
//
// A mod names a texture of the game by the hash 3DMigoto has of the D3D11
// one: of its description and of the start of its first mip level, as it was
// when the game created it. The game fills its Vulkan image with the same
// bytes, out of a buffer it has mapped, so the hash can be had from those.
//
// A texture whose larger levels are not loaded yet is a smaller texture under
// D3D11, which the game replaces when they are. Here it is the one image all
// along: its hash is that of the largest level filled so far, with the
// description of a texture that starts there.

struct GameFormat {
	VkFormat vk;
	DXGI_FORMAT dxgi;
	// Of a block of 4x4 texels, or of a texel where there are no blocks
	UINT block_bytes, texel_bytes;
};

static const GameFormat game_formats[] = {
	{ VK_FORMAT_BC1_RGB_UNORM_BLOCK, DXGI_FORMAT_BC1_UNORM, 8 }, { VK_FORMAT_BC1_RGB_SRGB_BLOCK, DXGI_FORMAT_BC1_UNORM_SRGB, 8 },
	{ VK_FORMAT_BC1_RGBA_UNORM_BLOCK, DXGI_FORMAT_BC1_UNORM, 8 }, { VK_FORMAT_BC1_RGBA_SRGB_BLOCK, DXGI_FORMAT_BC1_UNORM_SRGB, 8 },
	{ VK_FORMAT_BC2_UNORM_BLOCK, DXGI_FORMAT_BC2_UNORM, 16 }, { VK_FORMAT_BC2_SRGB_BLOCK, DXGI_FORMAT_BC2_UNORM_SRGB, 16 },
	{ VK_FORMAT_BC3_UNORM_BLOCK, DXGI_FORMAT_BC3_UNORM, 16 }, { VK_FORMAT_BC3_SRGB_BLOCK, DXGI_FORMAT_BC3_UNORM_SRGB, 16 },
	{ VK_FORMAT_BC4_UNORM_BLOCK, DXGI_FORMAT_BC4_UNORM, 8 }, { VK_FORMAT_BC4_SNORM_BLOCK, DXGI_FORMAT_BC4_SNORM, 8 },
	{ VK_FORMAT_BC5_UNORM_BLOCK, DXGI_FORMAT_BC5_UNORM, 16 }, { VK_FORMAT_BC5_SNORM_BLOCK, DXGI_FORMAT_BC5_SNORM, 16 },
	{ VK_FORMAT_BC6H_UFLOAT_BLOCK, DXGI_FORMAT_BC6H_UF16, 16 }, { VK_FORMAT_BC6H_SFLOAT_BLOCK, DXGI_FORMAT_BC6H_SF16, 16 },
	{ VK_FORMAT_BC7_UNORM_BLOCK, DXGI_FORMAT_BC7_UNORM, 16 }, { VK_FORMAT_BC7_SRGB_BLOCK, DXGI_FORMAT_BC7_UNORM_SRGB, 16 },
	{ VK_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, 0, 1 }, { VK_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UNORM, 0, 2 },
	{ VK_FORMAT_R16_UNORM, DXGI_FORMAT_R16_UNORM, 0, 2 }, { VK_FORMAT_R16_SFLOAT, DXGI_FORMAT_R16_FLOAT, 0, 2 },
	{ VK_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 4 }, { VK_FORMAT_R8G8B8A8_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 0, 4 },
	{ VK_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, 0, 4 }, { VK_FORMAT_B8G8R8A8_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, 0, 4 },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 8 },
	{ VK_FORMAT_D16_UNORM, DXGI_FORMAT_D16_UNORM, 0, 2 },
	{ VK_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_D24_UNORM_S8_UINT, 0, 4 },
	{ VK_FORMAT_D32_SFLOAT, DXGI_FORMAT_D32_FLOAT, 0, 4 },
	{ VK_FORMAT_D32_SFLOAT_S8_UINT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 0, 8 },
	{ VK_FORMAT_A2B10G10R10_UNORM_PACK32, DXGI_FORMAT_R10G10B10A2_UNORM, 0, 4 },
	{ VK_FORMAT_B10G11R11_UFLOAT_PACK32, DXGI_FORMAT_R11G11B10_FLOAT, 0, 4 },
};

struct GameImage {
	uint64_t capture_id;
	VkImage handle;
	bool transfer_source;
	const GameFormat *format;
	UINT bind_flags;
	ShimRenderTargetView *rtv;
	ShimDepthStencilView *dsv;
	uint32_t width, height, mips, layers;
	bool cube;
	// The level the hash is of
	uint32_t level;
	bool hashed;
	uint32_t hash, data_hash;
	// Publishing is serialized by the bridge lock. Uploads invalidate metadata under image_lock.
	ShimTexture2D *object;
	ShimShaderResourceView *srv;
	bool published;
	bool used_by_format;
};

static SRWLOCK image_lock = SRWLOCK_INIT;
static std::unordered_map<VkImage, std::unique_ptr<GameImage>> game_images;
struct GameView {
	VkImage image;
	GameImage *source;
	bool used;
	UINT mip;
	D3D11_SHADER_RESOURCE_VIEW_DESC desc;
	Microsoft::WRL::ComPtr<ShimShaderResourceView> srv;
};
static std::unordered_map<VkImageView, std::unique_ptr<GameView>> game_views;
static std::vector<std::unique_ptr<GameView>> retired_views;
// Draw scopes borrow these records under the bridge lock, even when the SRV
// has yet to be created. Release retired records between draws.
static std::vector<std::unique_ptr<GameImage>> retired_images;
static volatile LONG images_hashed, images_not_mapped;
// Of the uploads hashed through a mapping of ours, see hash_unmapped
struct MappedHere {
	volatile LONG done, refused;
	volatile LONG64 bytes, ticks, longest;
};
static MappedHere images_mapped_here;
// Odd during changes to the bindings reported by note_game_views.
static volatile LONG image_epoch;

static void images_changing()
{
	InterlockedIncrement(&image_epoch);
}

static void images_changed()
{
	InterlockedIncrement(&image_epoch);
}

static void retire_image(std::unique_ptr<GameImage> &image)
{
	if (image && (image->srv || image->used_by_format))
		retired_images.push_back(std::move(image));
}

void VkModsImageCreated(VkImage image, const VkImageCreateInfo *info)
{
	GameImage created = {};

	if (info->imageType != VK_IMAGE_TYPE_2D || info->samples != VK_SAMPLE_COUNT_1_BIT
	    || (info->usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT))
		return;
	if (info->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
		created.bind_flags |= D3D11_BIND_RENDER_TARGET;
	if (info->usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
		created.bind_flags |= D3D11_BIND_DEPTH_STENCIL;
	if (G->hunting && (info->usage & VK_IMAGE_USAGE_STORAGE_BIT))
		created.bind_flags |= D3D11_BIND_UNORDERED_ACCESS;
	if (!created.bind_flags && (!(info->usage & VK_IMAGE_USAGE_SAMPLED_BIT) || !(info->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)))
		return;
	if (info->usage & VK_IMAGE_USAGE_SAMPLED_BIT)
		created.bind_flags |= D3D11_BIND_SHADER_RESOURCE;
	for (const GameFormat &format : game_formats) {
		if (format.vk == info->format)
			created.format = &format;
	}
	if (!created.format)
		return;
	created.handle = image;
	created.transfer_source = (info->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
	created.width = info->extent.width;
	created.height = info->extent.height;
	created.mips = info->mipLevels;
	created.layers = info->arrayLayers;
	created.cube = !!(info->flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) && info->arrayLayers == 6;

	AcquireSRWLockExclusive(&image_lock);
	images_changing();
	++resource_stamp((uintptr_t)image);
	auto &entry = game_images[image];
	retire_image(entry);
	entry = std::make_unique<GameImage>(created);
	images_changed();
	ReleaseSRWLockExclusive(&image_lock);
}

void VkModsForgetImage(VkImage image)
{
	AcquireSRWLockExclusive(&image_lock);
	auto found = game_images.find(image);
	if (found != game_images.end()) {
		images_changing();
		++resource_stamp((uintptr_t)image);
		retire_image(found->second);
		game_images.erase(found);
		images_changed();
	}
	ReleaseSRWLockExclusive(&image_lock);
}

void VkModsImageView(VkImageView view, const VkImageViewCreateInfo *info)
{
	AcquireSRWLockExclusive(&image_lock);
	++resource_stamp((uintptr_t)view);
	auto found = game_images.find(info->image);
	if (found != game_images.end()) {
		images_changing();
		auto &image = *found->second;
		const auto &range = info->subresourceRange;
		auto &record = game_views[view];
		if (record && record->used)
			retired_views.push_back(std::move(record));
		record = std::make_unique<GameView>();
		auto &entry = *record;
		entry.source = &image;
		entry.image = info->image;
		entry.mip = range.baseMipLevel;
		auto &desc = entry.desc;
		const UINT levels = range.levelCount == VK_REMAINING_MIP_LEVELS ? image.mips - entry.mip : range.levelCount;
		const UINT layers = range.layerCount == VK_REMAINING_ARRAY_LAYERS ? image.layers - range.baseArrayLayer : range.layerCount;
		if (info->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY || (info->viewType == VK_IMAGE_VIEW_TYPE_2D && image.layers > 1)) {
			desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			desc.Texture2DArray = {entry.mip, levels, range.baseArrayLayer, layers};
		} else if (info->viewType == VK_IMAGE_VIEW_TYPE_CUBE || info->viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) {
			if (info->viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY || range.baseArrayLayer) {
				desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
				desc.TextureCubeArray = {entry.mip, levels, range.baseArrayLayer, layers / 6};
			} else {
				desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
				desc.TextureCube = {entry.mip, levels};
			}
		} else {
			desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			desc.Texture2D = {entry.mip, levels};
		}
		for (const auto &format : game_formats)
			if (format.vk == info->format) {
				desc.Format = format.dxgi;
				VkDHashViewCreated(view, *info, format.dxgi);
				break;
			}
		images_changed();
	}
	ReleaseSRWLockExclusive(&image_lock);
}

void VkModsForgetImageView(VkImageView view)
{
	AcquireSRWLockExclusive(&image_lock);
	auto found = game_views.find(view);
	if (found != game_views.end()) {
		images_changing();
		++resource_stamp((uintptr_t)view);
		if (found->second->used)
			retired_views.push_back(std::move(found->second));
		game_views.erase(found);
		images_changed();
	}
	ReleaseSRWLockExclusive(&image_lock);
}

// With the lock of dx12/Bridge.h held
static void release_retired_images()
{
	std::vector<std::unique_ptr<GameImage>> gone;
	decltype(retired_views) views;

	AcquireSRWLockExclusive(&image_lock);
	gone.swap(retired_images);
	views.swap(retired_views);
	ReleaseSRWLockExclusive(&image_lock);
	for (const auto &image : gone) {
		if (image->rtv)
			image->rtv->Release();
		if (image->dsv)
			image->dsv->Release();
		if (image->srv)
			image->srv->Release();
		if (image->object)
			image->object->Release();
	}
}

// With vk_dump_hashes, for the report: once for each image, level and outcome
static bool upload_note_wanted(VkImage image, uint32_t level, int outcome)
{
	static SRWLOCK lock = SRWLOCK_INIT;
	static std::unordered_set<UINT64> noted;
	bool wanted;

	AcquireSRWLockExclusive(&lock);
	wanted = noted.size() < 4000 && noted.insert(((UINT64)(uintptr_t)image * 131 + level) * 131 + outcome).second;
	ReleaseSRWLockExclusive(&lock);
	return wanted;
}

// The game may unmap the memory it filled the buffer through before it records
// the copy. Mapped here for as long as it is read, with the lock the hooks take
// around the game's map, unmap and free of it held throughout. Only for a
// buffer the GPU does not write (GPU_READ_ONLY_USAGE) in memory the game has
// mapped before: what it holds is what the CPU wrote, which the CPU reads
// without anything to wait for.
static bool hash_unmapped(VkDeviceMemory memory, VkDeviceSize start, VkDeviceSize bytes, uint32_t *data_hash, const char **why,
		MappedHere *counted)
{
	SRWLOCK *lock = VkModsMapLock(memory);
	UINT64 started, took, longest;
	void *data = NULL;
	bool ok = false;

	AcquireSRWLockExclusive(lock);
	AcquireSRWLockShared(&memory_lock);
	auto allocation = allocations.find(memory);
	if (allocation == allocations.end())
		*why = "the memory of the buffer is not mapped, and its allocation was not seen";
	else if (mappings.count(memory))
		*why = "the game has the memory of the buffer mapped again, or failed to unmap it";
	else if (!allocation->second.mapped)
		*why = "the memory of the buffer is not mapped, and never was by the game: the CPU did not fill it";
	else if (allocation->second.device != mods_device || allocation->second.type >= memory_properties.memoryTypeCount
	    || !(memory_properties.memoryTypes[allocation->second.type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
		*why = "the memory of the buffer is not mapped, and cannot be mapped here";
	else if (start + bytes > allocation->second.size)
		*why = "the level would run past the end of the memory";
	else
		ok = true;
	ReleaseSRWLockShared(&memory_lock);

	if (ok) {
		started = ticks();
		ok = api.MapMemory(mods_device, memory, start, bytes, 0, &data) == VK_SUCCESS;
		if (ok && data)
			*data_hash = Dx12Crc32cWriteCombined(0, (const BYTE*)data, (size_t)bytes);
		if (ok)
			api.UnmapMemory(mods_device, memory);
		ok = ok && data;
		if (!ok)
			*why = "the memory of the buffer is not mapped, and mapping it here failed";
		took = ticks() - started;
		InterlockedAdd64(&counted->ticks, took);
		InterlockedAdd64(&counted->bytes, bytes);
		for (longest = counted->longest; took > longest; longest = counted->longest)
			InterlockedCompareExchange64(&counted->longest, took, longest);
	}
	ReleaseSRWLockExclusive(lock);

	InterlockedIncrement(ok ? &counted->done : &counted->refused);
	return ok;
}

void VkModsCopyBufferToImage(VkBuffer src, VkImage dst, uint32_t count, const VkBufferImageCopy *regions)
{
	const VkBufferImageCopy *top = NULL;
	D3D11_TEXTURE2D_DESC desc = {};
	VkDeviceSize start, bytes, level_bytes;
	uint32_t data_hash, level, r;
	bool known = false, diag = G->vk_dump_hashes;
	const char *why = NULL;
	GameImage image;

	for (r = 0; r < count; r++) {
		if (regions[r].imageSubresource.baseArrayLayer || regions[r].imageOffset.x || regions[r].imageOffset.y
		    || regions[r].imageOffset.z || regions[r].bufferRowLength || regions[r].bufferImageHeight)
			continue;
		if (!top || regions[r].imageSubresource.mipLevel < top->imageSubresource.mipLevel)
			top = &regions[r];
	}
	if (!top) {
		if (!diag || !count)
			return;
		AcquireSRWLockShared(&image_lock);
		auto found = game_images.find(dst);
		if (found != game_images.end()) {
			image = *found->second;
			known = true;
		}
		ReleaseSRWLockShared(&image_lock);
		if (known && upload_note_wanted(dst, regions[0].imageSubresource.mipLevel, 0)) {
			VkDumpNote("Mods: upload to image %p (%d/%ux%u, %u mips) not hashed: none of its %u regions starts a level; "
				"the first: level %u layer %u at %d,%d %ux%u, buffer offset %llu row length %u image height %u\n",
				dst, image.format->dxgi, image.width, image.height, image.mips, count,
				regions[0].imageSubresource.mipLevel, regions[0].imageSubresource.baseArrayLayer,
				regions[0].imageOffset.x, regions[0].imageOffset.y, regions[0].imageExtent.width, regions[0].imageExtent.height,
				(unsigned long long)regions[0].bufferOffset, regions[0].bufferRowLength, regions[0].bufferImageHeight);
		}
		return;
	}
	level = top->imageSubresource.mipLevel;

	// With vk_dump_hashes a level that would not change the hash is hashed
	// too, to tell what it would have been
	AcquireSRWLockShared(&image_lock);
	auto found = game_images.find(dst);
	if (found != game_images.end() && level < found->second->mips
	    && (!found->second->hashed || level < found->second->level || diag)) {
		image = *found->second;
		known = true;
	}
	ReleaseSRWLockShared(&image_lock);
	if (!known)
		return;

	desc.Width = max(image.width >> level, 1u);
	desc.Height = max(image.height >> level, 1u);
	desc.MipLevels = image.mips - level;
	desc.ArraySize = image.layers;
	desc.Format = image.format->dxgi;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	desc.MiscFlags = image.cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;

	// As CalcTexture2DDataHash has it without texture_hash: as many bytes
	// as the level has texels, or the level if that is less
	level_bytes = image.format->block_bytes
		? (VkDeviceSize)((desc.Width + 3) / 4) * ((desc.Height + 3) / 4) * image.format->block_bytes
		: (VkDeviceSize)desc.Width * desc.Height * image.format->texel_bytes;
	bytes = min((VkDeviceSize)desc.Width * desc.Height * desc.ArraySize, level_bytes);

	bool update = !image.hashed || level < image.level;
	// Only images the size of the textures of characters, and only once
	// for what would not change a hash
	diag = diag && max(image.width, image.height) >= 512;
	if (!update && (!diag || !upload_note_wanted(dst, level, 3)))
		return;

	VkDeviceMemory unmapped = VK_NULL_HANDLE;
	bool mapped_here = false;

	AcquireSRWLockShared(&memory_lock);
	auto from = buffers.find(src);
	auto mapping = from != buffers.end() ? mappings.find(from->second.memory) : mappings.end();
	known = mapping != mappings.end() && mapping->second.data && top->bufferOffset + bytes <= from->second.size;
	if (known) {
		start = from->second.memory_offset + top->bufferOffset;
		known = start >= mapping->second.offset
			&& (mapping->second.size == VK_WHOLE_SIZE || start + bytes <= mapping->second.offset + mapping->second.size);
	}
	if (known) {
		data_hash = Dx12Crc32cWriteCombined(0, mapping->second.data + (start - mapping->second.offset), (size_t)bytes);
	} else if (from != buffers.end() && from->second.memory && (mapping == mappings.end() || !mapping->second.data)
	    && top->bufferOffset + bytes <= from->second.size && !(from->second.usage & ~GPU_READ_ONLY_USAGE)) {
		unmapped = from->second.memory;
		start = from->second.memory_offset + top->bufferOffset;
	} else {
		// Of one the GPU may write, what it holds before the commands
		// recorded so far have run is not what the copy reads
		why = from == buffers.end() ? "the buffer was not seen created"
			: !from->second.memory ? "no memory was seen bound to the buffer"
			: top->bufferOffset + bytes > from->second.size ? "the level would run past the end of the buffer"
			: mapping == mappings.end() || !mapping->second.data
				? "the memory of the buffer is not mapped, and the GPU may write the buffer"
			: "the level is outside the mapped range of the memory";
	}
	ReleaseSRWLockShared(&memory_lock);
	if (unmapped)
		known = mapped_here = hash_unmapped(unmapped, start, bytes, &data_hash, &why, &images_mapped_here);
	if (!known) {
		if (update)
			InterlockedIncrement(&images_not_mapped);
		if (diag && upload_note_wanted(dst, level, 1)) {
			VkDumpNote("Mods: upload to image %p (%d/%ux%u, %u mips) not hashed: level %u (%ux%u, %llu bytes from region "
				"%ux%u at buffer offset %llu of %u regions): %s\n", dst, desc.Format, image.width, image.height, image.mips,
				level, desc.Width, desc.Height, (unsigned long long)bytes, top->imageExtent.width, top->imageExtent.height,
				(unsigned long long)top->bufferOffset, count, why);
		}
		return;
	}

	uint32_t hash = CalcTexture2DDescHash(data_hash, &desc);
	uint32_t kept_hash = 0, kept_level = 0;
	bool had = false;
	char before[64];

	AcquireSRWLockExclusive(&image_lock);
	found = game_images.find(dst);
	if (found != game_images.end()) {
		had = found->second->hashed;
		kept_hash = found->second->hash;
		kept_level = found->second->level;
		update = !found->second->hashed || level < found->second->level;
		if (update) {
			images_changing();
			std::atomic_ref(found->second->published).store(false, std::memory_order_release);
			found->second->level = level;
			found->second->hashed = true;
			found->second->data_hash = data_hash;
			found->second->hash = hash;
			images_changed();
			InterlockedIncrement(&images_hashed);
		}
	}
	ReleaseSRWLockExclusive(&image_lock);

	if (diag && (!update || upload_note_wanted(dst, level, 2))) {
		if (had)
			_snprintf_s(before, _TRUNCATE, "%s %08x of level %u", update ? "was" : "it keeps", kept_hash, kept_level);
		else
			_snprintf_s(before, _TRUNCATE, "its first hash");
		VkDumpNote("Mods: image %p (%d/%ux%u, %u mips): level %u (%ux%u, region %ux%u of %u%s) %s %08x (data %08x); %s\n",
			dst, desc.Format, image.width, image.height, image.mips, level, desc.Width, desc.Height,
			top->imageExtent.width, top->imageExtent.height, count, mapped_here ? ", memory mapped here" : "",
			update ? "hashes to" : "would hash to", hash, data_hash, before);
	}
}

// What track_texture_updates has D3D11 and D3D12 do for a copy that replaces
// the top mip (PropagateResourceHash, propagate_hash): the image takes the data
// hash of the one copied from, whichever of its levels the copy read, which
// lets match_lower_mip_textures find what a streaming copy is of
void VkModsCopyImage(VkImage src, VkImage dst, uint32_t count, const VkImageCopy *regions)
{
	D3D11_TEXTURE2D_DESC desc = {};
	uint32_t width = 0, height = 0, r;

	if (G->track_texture_updates != 1 || src == dst)
		return;

	AcquireSRWLockShared(&image_lock);
	auto to = game_images.find(dst);
	bool known = to != game_images.end() && game_images.count(src);
	if (known) {
		width = to->second->width;
		height = to->second->height;
	}
	ReleaseSRWLockShared(&image_lock);
	if (!known)
		return;

	for (r = 0; r < count; r++) {
		const VkImageCopy &region = regions[r];
		if (!region.dstSubresource.mipLevel && !region.dstSubresource.baseArrayLayer
		    && !region.dstOffset.x && !region.dstOffset.y && !region.dstOffset.z
		    && !region.srcOffset.x && !region.srcOffset.y && !region.srcOffset.z
		    && region.extent.width >= width && region.extent.height >= height)
			break;
	}
	if (r == count)
		return;

	AcquireSRWLockExclusive(&image_lock);
	to = game_images.find(dst);
	auto from = game_images.find(src);
	if (to != game_images.end() && from != game_images.end()
	    && (to->second->hashed != from->second->hashed || to->second->data_hash != from->second->data_hash
	        || to->second->level)) {
		desc.Width = to->second->width;
		desc.Height = to->second->height;
		desc.MipLevels = to->second->mips;
		desc.ArraySize = to->second->layers;
		desc.Format = to->second->format->dxgi;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.MiscFlags = to->second->cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;

		images_changing();
		std::atomic_ref(to->second->published).store(false, std::memory_order_release);
		to->second->level = 0;
		to->second->hashed = from->second->hashed;
		to->second->data_hash = from->second->hashed ? from->second->data_hash : 0;
		to->second->hash = from->second->hashed ? CalcTexture2DDescHash(to->second->data_hash, &desc) : 0;
		images_changed();
	}
	ReleaseSRWLockExclusive(&image_lock);
}

// -----------------------------------------------------------------------------
// What is set on a command buffer

struct BoundSets {
	// By set number, and the offsets each was bound with for its dynamic
	// buffers
	VkDescriptorSet sets[MAX_SETS];
	// What each was bound with for the layout of the pipeline, which
	// binding another in its place takes
	VkPipelineLayout layouts[MAX_SETS];
	UINT64 layout_epochs[MAX_SETS];
	BYTE dynamic_count[MAX_SETS];
	uint32_t dynamic[MAX_SETS][MAX_DYNAMIC];
};

struct CmdState : BoundSets {
	uint32_t recording, capture_pass;

	uint64_t capture_boundary() const { return (uint64_t(recording) << 32) | capture_pass; }
	std::shared_ptr<BoundSets> compute_sets;
	VkRenderPassBeginInfo pass;
	VkFramebuffer last_framebuffer;
	std::optional<std::array<float, 4>> blend_constants;
	bool blend_constants_unknown;
	bool restart_disabled;
	Pipeline *pipeline;
	VkPipeline compute_pipeline;
	VkBuffer ib;
	VkDeviceSize ib_offset;
	VkIndexType index_type;
	VkBuffer vbs[MAX_VBS];
	VkDeviceSize vb_offsets[MAX_VBS];
	// The slots the game bound, null buffers included
	UINT vbs_bound;
	// Draws recorded to it, or to those it executes, that were shown to the
	// engine
	unsigned shown;
	unsigned draws;
	// Highest native submission or D3D12 copy fence its draws depend on.
	UINT64 shim_fence;
	// From the first such draw on, what mods were given may be read when
	// it is executed, which is of first_frame or later. See VkModsSubmitted.
	UINT first_frame;
	bool has_mods;
	bool pending;
	// Handed to a queue again before the GPU was known to be done with it
	bool resubmitted;
	// Of the fence after the submission it was last in, none before that
	UINT64 serial;
	// In the order recorded, those of the secondaries it executes included.
	// Made once and kept by the handle: the state is copied for every scope.
	std::vector<IndexWrite> *index_writes;
	std::shared_ptr<LodBatch> lod;
};

// One for every handle there has been, which is what lets a thread remember
// where the one it is recording to is
static SRWLOCK cmd_lock = SRWLOCK_INIT;
static std::unordered_map<VkCommandBuffer, CmdState*> cmd_states;

static CmdState* cmd_state(VkCommandBuffer cmd)
{
	static thread_local VkCommandBuffer last_cmd;
	static thread_local CmdState *last_state;
	CmdState *state = NULL;

	if (last_cmd == cmd && last_state)
		return last_state;

	AcquireSRWLockShared(&cmd_lock);
	auto found = cmd_states.find(cmd);
	if (found != cmd_states.end())
		state = found->second;
	ReleaseSRWLockShared(&cmd_lock);

	if (!state) {
		AcquireSRWLockExclusive(&cmd_lock);
		CmdState **slot = &cmd_states[cmd];
		if (!*slot)
			*slot = new CmdState();
		state = *slot;
		ReleaseSRWLockExclusive(&cmd_lock);
	}

	last_cmd = cmd;
	last_state = state;
	return state;
}

void VkModsBeginPass(VkCommandBuffer cmd, const VkRenderPassBeginInfo &info, VkSubpassContents contents)
{
	auto *state = cmd_state(cmd);
	if (G->analyse_frame)
		++state->capture_pass;
	state->last_framebuffer = info.framebuffer;
	state->restart_disabled = false;
	auto &pass = state->pass;
	pass = {};
	if (!info.pNext && contents == VK_SUBPASS_CONTENTS_INLINE) {
		pass = info;
		pass.clearValueCount = 0;
		pass.pClearValues = nullptr;
	}
}

void VkModsEndPass(VkCommandBuffer cmd)
{
	cmd_state(cmd)->pass = {};
}

void VkModsDisablePassRestart(VkCommandBuffer cmd)
{
	cmd_state(cmd)->restart_disabled = true;
}

static void forget_pending(CmdState *state);

void VkModsBeginCommands(VkCommandBuffer cmd)
{
	CmdState *state = cmd_state(cmd);
	std::vector<IndexWrite> *index_writes = state->index_writes;

	// Which the game may only do once the GPU is done with it. pending is
	// only set on this thread, while it records.
	if (state->pending) {
		Dx12ShimLock();
		forget_pending(state);
		Dx12ShimUnlock();
	}
	const auto recording = state->recording + 1;
	auto lod = std::move(state->lod);
	*state = {};
	if (lod) {
		lod->entries.clear();
		lod->truncated = false;
		state->lod = std::move(lod);
	}
	state->recording = recording;
	// What was recorded before and never submitted is not written
	if (index_writes)
		index_writes->clear();
	state->index_writes = index_writes;
}

static CmdState* known_cmd_state(VkCommandBuffer cmd)
{
	CmdState *state = NULL;

	AcquireSRWLockShared(&cmd_lock);
	auto found = cmd_states.find(cmd);
	if (found != cmd_states.end())
		state = found->second;
	ReleaseSRWLockShared(&cmd_lock);
	return state;
}

static void pass_graphics(const CmdState &state, bool targets_only);

void VkModsRecordDraws(VkCommandBuffer cmd, unsigned draws, bool indexed)
{
	auto *state = cmd_state(cmd);
	state->draws += draws;
	if (G->analyse_frame && state->pipeline) {
		Dx12ShimLock();
		DrawCallInfo call;
		call.type = indexed ? DrawCall::DrawIndexedInstancedIndirect : DrawCall::DrawInstancedIndirect;
		if (auto *session = FrameCapture::RecordIssued("Vulkan", cmd, call, state->pipeline->shaders, state->pipeline->entries)) {
			pass_graphics(*state, false);
			if (session->log)
				fprintf(session->log, "       maximum draws=%u\n", draws);
		}
		Dx12ShimUnlock();
	}
}

unsigned VkModsCommandsShown(VkCommandBuffer cmd, unsigned &render_draws, UINT64 &shim_fence)
{
	CmdState *state = known_cmd_state(cmd);

	if (!state)
		return 0;
	render_draws += state->draws;
	shim_fence = max(shim_fence, state->shim_fence);
	return state->shown;
}

static void make_pending(CmdState *state, UINT first_frame);

void VkModsExecuteCommands(VkCommandBuffer cmd, uint32_t count, const VkCommandBuffer *cmds)
{
	CmdState *primary = cmd_state(cmd), *secondary;
	primary->blend_constants.reset();
	primary->blend_constants_unknown = false;
	uint32_t i;

	for (i = 0; i < count; i++) {
		secondary = known_cmd_state(cmds[i]);
		if (!secondary)
			continue;
		primary->shown += secondary->shown;
		if (secondary->lod && (secondary->lod->truncated || !secondary->lod->entries.empty())) {
			if (!primary->lod)
				primary->lod = std::make_shared<LodBatch>();
			primary->lod->truncated |= secondary->lod->truncated;
			primary->lod->append(secondary->lod->entries);
		}
		primary->draws += secondary->draws;
		primary->shim_fence = max(primary->shim_fence, secondary->shim_fence);
		if (secondary->index_writes && !secondary->index_writes->empty()) {
			if (!primary->index_writes)
				primary->index_writes = new std::vector<IndexWrite>();
			primary->index_writes->insert(primary->index_writes->end(),
				secondary->index_writes->begin(), secondary->index_writes->end());
		}
		// What the secondary was given is read when the primary is
		// executed, which is the one submitted
		if (secondary->has_mods) {
			Dx12ShimLock();
			make_pending(primary, secondary->first_frame);
			if (secondary->pending)
				forget_pending(secondary);
			Dx12ShimUnlock();
		}
	}
}

// The engine counts a frame for every present of the D3D12 device, which is
// the game's frame for as long as the driver presents each once. Frame
// generation has it present more often, and at any time while the game
// records the next: what a mod keeps for "one frame" by FRAME_NUMBER is then
// gone before the game has drawn again. So frames are counted here instead,
// where the game hands the draws of one to a queue, for as long as it does.
static bool frames_by_submission;
// A submission is of another frame than the last only after a present
static bool frame_presented;
static DWORD submit_thread;
// The draws of submit_thread's submissions in the frame counted last, and in
// the one before. Frame generation presents from a thread of its own, and it
// and an overlay that draws over every picture presented record and submit
// there: a few draws, but no frame of the game. A submission of another thread
// with no more than a frame of the game has is taken for such. A game that
// submits a frame in parts has small parts, which a single one would not tell,
// and often has only the last signal a semaphore.
static unsigned owner_frame_draws;
static unsigned owner_last_frame_draws;
static RenderFrameStamp rendered_frame;
static RenderFrameStamp present_ready_frame;
static uint64_t last_render_submit;
// A game that goes on drawing with nothing presented, as after its device was
// lost, would otherwise keep all that was given out for mods since: a frame
// is counted by time then. Counting by submissions would split the frames of
// a game that submits many times per frame, and what is kept for mods for a
// number of frames would be set free while the GPU still reads it.
const uint64_t UNPRESENTED_FRAME_TICKS = PresentTimeline::RECENT_TICKS;
static void frame_over();

static void reset_frame_submission()
{
	frames_by_submission = false;
	frame_presented = false;
	submit_thread = 0;
	owner_frame_draws = 0;
	owner_last_frame_draws = 0;
	present_ready_frame = {};
}

bool VkModsFrameSubmitted(VkQueue queue, unsigned draws, bool signals, bool shown)
{
	ShaderStats::game_draws.add(draws);
	DWORD thread = GetCurrentThreadId();
	bool counted = false;

	Dx12ShimLock();
	if (!mods_device || queue_families.find(queue) == queue_families.end()) {
		Dx12ShimUnlock();
		return false;
	}
	const uint64_t now = GetSystemTicks();
	const bool recent_owner = submit_thread && PresentTimeline::IsRecent(now, last_render_submit);
	if (recent_owner && thread != submit_thread
	    && draws <= (owner_frame_draws > owner_last_frame_draws ? owner_frame_draws : owner_last_frame_draws)) {
		stats.overlay_submits++;
	} else if (!signals && !shown) {
		// Present layers can submit overlay draws on the game's own thread
		// and queue, as separate work without its render-finished
		// semaphore: no start of a frame. The parts of a frame before the
		// engine is shown any of its draws look the same, and only they
		// tell how many draws the game's frame has then.
		if (thread == submit_thread) {
			owner_frame_draws += draws;
		} else if (!recent_owner) {
			submit_thread = thread;
			owner_frame_draws = draws;
		}
		stats.overlay_submits++;
	} else {
		bool presented = frame_presented;

		if (dx12_shim && (presented || !frames_by_submission || now - rendered_frame.ticks >= UNPRESENTED_FRAME_TICKS)) {
			counted = true;

			frame_presented = false;
			if (!presented && frames_by_submission) {
				stats.frames_unpresented++;
				frame_over();
			}
			// frame_time goes with FRAME_NUMBER: a spatial pool lets an
			// object move further between its frames the longer they take
			if (frames_by_submission && rendered_frame.number)
				G->gFrameTime = (now - rendered_frame.ticks) / 1'000'000.0f;
			rendered_frame = {rendered_frame.number + 1, now};
			G->frame_no.fetch_add(1, std::memory_order_relaxed);
			mods_frame++;
			stats.frames_counted++;
			owner_last_frame_draws = owner_frame_draws;
			owner_frame_draws = draws;
		} else if (thread == submit_thread) {
			owner_frame_draws += draws;
		} else {
			owner_frame_draws = draws;
		}
		frames_by_submission = dx12_shim != nullptr;
		last_render_submit = now;
		submit_thread = thread;
		stats.frame_submits++;
	}
	Dx12ShimUnlock();
	return counted;
}

// -----------------------------------------------------------------------------
// When the GPU is done with what mods were given
//
// Nothing of the game says when a command buffer has been executed. A fence of
// ours handed to the queue right after a submission with draws of mods does:
// its signal waits for everything submitted to the queue before it. A command
// buffer is pending from the first draw of it the engine is shown until the
// fence after the last submission it was in has been signalled, or until it
// is recorded again, which the game may only do once the GPU is done with it.
// All with the lock of dx12/Bridge.h held.

struct Submission {
	VkFence fence;
	UINT64 serial;
	bool done;
};

// By serial
static std::vector<Submission> submissions;
static std::vector<VkFence> spare_fences;
static UINT64 last_serial;
static std::vector<CmdState*> pending_cmds;

static bool serial_done(UINT64 serial)
{
	auto found = std::lower_bound(submissions.begin(), submissions.end(), serial,
		[](const Submission &submission, UINT64 value) { return submission.serial < value; });

	// One is let go of once it is done
	return found == submissions.end() || found->serial != serial || found->done;
}

static void forget_pending(CmdState *state)
{
	auto found = std::find(pending_cmds.begin(), pending_cmds.end(), state);

	if (found != pending_cmds.end()) {
		*found = pending_cmds.back();
		pending_cmds.pop_back();
	}
	state->pending = false;
}

static void make_pending(CmdState *state, UINT first_frame)
{
	if (!state->has_mods || (int)(state->first_frame - first_frame) > 0)
		state->first_frame = first_frame;
	state->has_mods = true;
	if (!state->pending) {
		state->pending = true;
		state->resubmitted = false;
		state->serial = 0;
		pending_cmds.push_back(state);
	}
}

// True if done_frame moved on
static bool update_done_frame()
{
	UINT oldest = mods_frame, before = done_frame;
	size_t kept = 0;

	if (!mods_device)
		return false;
	for (Submission &submission : submissions) {
		if (!submission.done)
			submission.done = api.GetFenceStatus(mods_device, submission.fence) != VK_NOT_READY;
	}
	for (CmdState *state : pending_cmds) {
		if (state->serial && !state->resubmitted && serial_done(state->serial)) {
			state->pending = false;
			continue;
		}
		pending_cmds[kept++] = state;
		if ((int)(oldest - state->first_frame) > 0)
			oldest = state->first_frame;
	}
	pending_cmds.resize(kept);

	// No command buffer left goes by those that are done
	kept = 0;
	for (const Submission &submission : submissions) {
		if (!submission.done)
			submissions[kept++] = submission;
		else if (api.ResetFences(mods_device, 1, &submission.fence) == VK_SUCCESS)
			spare_fences.push_back(submission.fence);
		else
			api.DestroyFence(mods_device, submission.fence, NULL);
	}
	submissions.resize(kept);

	done_frame = oldest;
	return done_frame != before;
}

static void destroy_fences()
{
	for (const Submission &submission : submissions)
		api.DestroyFence(mods_device, submission.fence, NULL);
	submissions.clear();
	for (VkFence fence : spare_fences)
		api.DestroyFence(mods_device, fence, NULL);
	spare_fences.clear();
	for (CmdState *state : pending_cmds)
		state->pending = false;
	pending_cmds.clear();
	done_frame = mods_frame;
}

void VkModsSubmitted(VkQueue queue, const VkCommandBuffer *cmds, size_t count)
{
	static thread_local std::vector<CmdState*> states;
	VkFenceCreateInfo info = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	VkFence fence = VK_NULL_HANDLE;
	size_t i, kept = 0;

	states.clear();
	for (i = 0; i < count; i++) {
		CmdState *state = known_cmd_state(cmds[i]);

		if (state && (state->has_mods || (state->lod && !state->lod->entries.empty())))
			states.push_back(state);
	}
	if (states.empty())
		return;

	Dx12ShimLock();
	if (!mods_device || device_lost || queue_families.find(queue) == queue_families.end()) {
		Dx12ShimUnlock();
		return;
	}
	for (CmdState *state : states) {
		if (state->lod && !state->lod->truncated && G->lod_program && dx12_shim)
			G->lod_program->submit(state->lod->entries, uintptr_t(dx12_shim->hacker_device), G->frame_no, uintptr_t(queue));
		if (state->has_mods && state->pending)
			states[kept++] = state;
	}
	states.resize(kept);
	if (states.empty()) {
		Dx12ShimUnlock();
		return;
	}

	if (!spare_fences.empty()) {
		fence = spare_fences.back();
		spare_fences.pop_back();
	} else if (api.CreateFence(mods_device, &info, NULL, &fence) != VK_SUCCESS) {
		fence = VK_NULL_HANDLE;
	}
	if (!fence || api.QueueSubmit(queue, 0, NULL, fence) != VK_SUCCESS) {
		if (fence)
			api.DestroyFence(mods_device, fence, NULL);
		// Left to MIRROR_KEEP_FRAMES, and to being recorded again
		for (CmdState *state : states)
			state->resubmitted = true;
		stats.fences_failed++;
	} else {
		submissions.push_back({ fence, ++last_serial, false });
		for (CmdState *state : states) {
			if (state->serial && !serial_done(state->serial))
				state->resubmitted = true;
			state->serial = last_serial;
		}
	}
	Dx12ShimUnlock();
}

bool VkModsHaveDevice()
{
	return mods_device != NULL;
}

bool VkModsCountsFrames()
{
	return mods_device && !device_lost && frames_by_submission;
}

bool VkModsFramesBySubmission(uint64_t ticks)
{
	if (!VkModsCountsFrames())
		return false;
	if (!PresentTimeline::IsRecent(ticks, last_render_submit)) {
		reset_frame_submission();
		return false;
	}
	return true;
}

void VkModsLatencyMarker(VkDevice device, uint64_t present_id)
{
	Dx12ShimLock();
	if (device == mods_device)
		Dx12FrameBoundary(FrameBoundarySource::VULKAN_LATENCY_MARKER, present_id);
	Dx12ShimUnlock();
}

void VkModsBindPipeline(VkCommandBuffer cmd, VkPipelineBindPoint bind_point, VkPipeline pipeline)
{
	Pipeline *entry = NULL;

	if (bind_point == VK_PIPELINE_BIND_POINT_COMPUTE) {
		cmd_state(cmd)->compute_pipeline = pipeline;
		return;
	}
	if (bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS)
		return;

	AcquireSRWLockShared(&registry_lock);
	auto found = pipelines.find(pipeline);
	if (found != pipelines.end())
		entry = found->second;
	const bool known = entry && entry->recipe;
	const bool dynamic_constants = known && entry->recipe->dynamic_blend_constants;
	ReleaseSRWLockShared(&registry_lock);

	auto *state = cmd_state(cmd);
	state->pipeline = entry;
	if (!dynamic_constants) {
		state->blend_constants.reset();
		state->blend_constants_unknown = !known;
	}
}

void VkModsSetBlendConstants(VkCommandBuffer cmd, const float constants[4])
{
	auto *state = cmd_state(cmd);
	std::copy_n(constants, 4, state->blend_constants.emplace().begin());
	state->blend_constants_unknown = false;
}

bool VkDispatchWanted()
{
	return want_all || (draw_path_active && has_dispatches.load(std::memory_order_relaxed));
}

void VkModsBindVertexBuffers(VkCommandBuffer cmd, uint32_t first, uint32_t count, const VkBuffer *buffers, const VkDeviceSize *offsets)
{
	CmdState *state = cmd_state(cmd);
	uint32_t i;

	for (i = 0; i < count && first + i < MAX_VBS; i++) {
		state->vbs[first + i] = buffers[i];
		state->vb_offsets[first + i] = offsets[i];
		state->vbs_bound |= 1u << (first + i);
	}
}

void VkModsBindIndexBuffer(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset, VkIndexType type)
{
	CmdState *state = cmd_state(cmd);

	state->ib = buffer;
	state->ib_offset = offset;
	state->index_type = type;
}

void VkModsBindDescriptorSets(VkCommandBuffer cmd, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first,
		uint32_t count, const VkDescriptorSet *sets, uint32_t dynamic_count, const uint32_t *dynamic_offsets)
{
	bool locked = false, lost = false;
	uint32_t i, index, dynamic;
	BoundSets *state;
	if (bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS)
		state = cmd_state(cmd);
	else if (bind_point == VK_PIPELINE_BIND_POINT_COMPUTE && G->analyse_frame) {
		auto &sets = cmd_state(cmd)->compute_sets;
		if (!sets)
			sets = std::make_shared<BoundSets>();
		state = sets.get();
	} else
		return;
	UINT64 layout_epoch = 0;
	if (has_retired_layouts) {
		AcquireSRWLockShared(&registry_lock);
		auto retired = retired_layout_epochs.find(layout);
		layout_epoch = retired != retired_layout_epochs.end() ? retired->second : 0;
		ReleaseSRWLockShared(&registry_lock);
	}

	for (i = 0; i < count; i++) {
		index = first + i;
		dynamic = 0;
		// The offsets are those of all the sets, of each as many as its
		// layout has dynamic buffers
		if (dynamic_count && count == 1) {
			dynamic = dynamic_count;
		} else if (dynamic_count && !lost) {
			if (!locked)
				AcquireSRWLockShared(&descriptor_lock);
			locked = true;

			const DescriptorSet *set = find_set(sets[i]);
			if (set)
				dynamic = min(set->layout->dynamic, dynamic_count);
			else
				lost = true;
		}

		if (index < MAX_SETS) {
			state->sets[index] = sets[i];
			state->layouts[index] = layout;
			state->layout_epochs[index] = layout_epoch;
			state->dynamic_count[index] = lost ? 0 : (BYTE)min(dynamic, MAX_DYNAMIC);
			if (state->dynamic_count[index])
				memcpy(state->dynamic[index], dynamic_offsets, state->dynamic_count[index] * sizeof(uint32_t));
		}
		dynamic_offsets += dynamic;
		dynamic_count -= dynamic;
	}

	if (locked)
		ReleaseSRWLockShared(&descriptor_lock);
}

// Pushed descriptors are in no set, so no set like the game's can be made for
// a draw of a mod, and the set bound before at the number is not the game's
// any more: binding it again after the draws of mods would replace them
void VkModsPushDescriptors(VkCommandBuffer cmd, VkPipelineLayout layout, uint32_t set)
{
	CmdState *state;
	UINT64 layout_epoch = 0;

	if (set >= MAX_SETS)
		return;
	if (has_retired_layouts) {
		AcquireSRWLockShared(&registry_lock);
		auto retired = retired_layout_epochs.find(layout);
		layout_epoch = retired != retired_layout_epochs.end() ? retired->second : 0;
		ReleaseSRWLockShared(&registry_lock);
	}
	state = cmd_state(cmd);
	state->sets[set] = VK_NULL_HANDLE;
	state->layouts[set] = layout;
	state->layout_epochs[set] = layout_epoch;
	state->dynamic_count[set] = 0;
}

void VkModsPushDescriptorsWithTemplate(VkCommandBuffer cmd, VkDescriptorUpdateTemplate update_template, VkPipelineLayout layout,
		uint32_t set)
{
	AcquireSRWLockShared(&descriptor_lock);
	auto found = descriptor_templates.find(update_template);
	// One not seen made could be for any bind point
	const bool graphics = found == descriptor_templates.end()
		|| found->second.push_bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;
	ReleaseSRWLockShared(&descriptor_lock);

	if (graphics)
		VkModsPushDescriptors(cmd, layout, set);
}

// Binding shader objects for a stage of the graphics bind point takes the
// bound pipeline away, and draws with them are not shown to the engine
void VkModsBindShaders(VkCommandBuffer cmd, uint32_t count, const VkShaderStageFlagBits *stages)
{
	uint32_t i;

	for (i = 0; stages && i < count; i++) {
		if (stages[i] & VK_SHADER_STAGE_COMPUTE_BIT)
			cmd_state(cmd)->compute_pipeline = VK_NULL_HANDLE;
		if (stages[i] & VK_MODS_GRAPHICS_STAGES)
			cmd_state(cmd)->pipeline = NULL;
	}
}

// -----------------------------------------------------------------------------
// Descriptor sets for the draws of mods
//
// A draw reads a buffer of a mod through a set that is the game's but for
// the binding of that buffer: one of the game's layout, with the rest copied
// from the game's as that is when the draw is recorded. All of this with the
// lock of dx12/Bridge.h held.

const UINT SETS_PER_POOL = 16;

// What a set of the game is, for one like it to be made
struct GameSet {
	VkDescriptorSet set;
	std::shared_ptr<const DescriptorLayout> layout;
	VkDescriptorSetLayout layout_handle;
	UINT64 generation;
};

// Binding, and either buffer, offset and range or the view of an image
typedef std::tuple<UINT, VkBuffer, VkDeviceSize, VkDeviceSize, VkImageView> SetReplacement;
// The set of the game, how often that had been written, and what is other
// than in it
typedef std::tuple<VkDescriptorSet, UINT64, std::vector<SetReplacement>> ModSetKey;

struct ModSet {
	VkDescriptorSet set;
	std::shared_ptr<const DescriptorLayout> layout;
	UINT used_frame;
};

// The sets not in use, of a layout that is kept from going so that its
// address stays its own
struct SpareSets {
	std::shared_ptr<const DescriptorLayout> layout;
	std::vector<VkDescriptorSet> sets;
};

// Looked up by a tuple that refers to the replacements, so that finding a
// set made before copies none of them; the order is ModSetKey's own:
static std::map<ModSetKey, ModSet, std::less<>> mod_sets;
static std::unordered_map<const DescriptorLayout*, SpareSets> spare_sets;
static std::vector<VkDescriptorPool> set_pools;

static VkDescriptorSet spare_set(const GameSet *game)
{
	VkDescriptorPoolCreateInfo pool_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
	VkDescriptorSetAllocateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	SpareSets *spare = &spare_sets[game->layout.get()];
	VkDescriptorSetLayout layouts[SETS_PER_POOL];
	VkDescriptorSet sets[SETS_PER_POOL];
	VkDescriptorPool pool;
	VkDescriptorSet set;
	bool alive;
	UINT i;

	spare->layout = game->layout;
	if (spare->sets.empty()) {
		// More can only be made while the game still has the layout
		AcquireSRWLockShared(&descriptor_lock);
		auto found = set_layouts.find(game->layout_handle);
		alive = found != set_layouts.end() && found->second == game->layout;
		ReleaseSRWLockShared(&descriptor_lock);
		if (!alive || game->layout->pool_sizes.empty())
			return VK_NULL_HANDLE;

		auto sizes = game->layout->pool_sizes;
		for (VkDescriptorPoolSize &size : sizes)
			size.descriptorCount *= SETS_PER_POOL;
		pool_info.maxSets = SETS_PER_POOL;
		pool_info.poolSizeCount = (uint32_t)sizes.size();
		pool_info.pPoolSizes = sizes.data();
		if (api.CreateDescriptorPool(mods_device, &pool_info, NULL, &pool) != VK_SUCCESS)
			return VK_NULL_HANDLE;
		set_pools.push_back(pool);

		for (i = 0; i < SETS_PER_POOL; i++)
			layouts[i] = game->layout_handle;
		info.descriptorPool = pool;
		info.descriptorSetCount = SETS_PER_POOL;
		info.pSetLayouts = layouts;
		if (api.AllocateDescriptorSets(mods_device, &info, sets) != VK_SUCCESS)
			return VK_NULL_HANDLE;
		spare->sets.assign(sets, sets + SETS_PER_POOL);
	}

	set = spare->sets.back();
	spare->sets.pop_back();
	return set;
}

static VkDescriptorSet mod_set(const GameSet *game, const std::vector<SetReplacement> &replacements)
{
	const std::vector<SetBinding> &bindings = game->layout->bindings;
	// Calls are serialized by the shim lock; retain scratch capacity across cache misses.
	static std::vector<VkDescriptorBufferInfo> buffers;
	static std::vector<VkDescriptorImageInfo> images;
	static std::vector<VkWriteDescriptorSet> writes;
	static std::vector<VkCopyDescriptorSet> copies;
	VkDescriptorSet set;

	const auto key = std::forward_as_tuple(game->set, game->generation, replacements);
	const auto found = mod_sets.lower_bound(key);
	if (found != mod_sets.end() && !mod_sets.key_comp()(key, found->first)) {
		found->second.used_frame = mods_frame;
		return found->second.set;
	}

	set = spare_set(game);
	if (!set)
		return VK_NULL_HANDLE;

	buffers.clear();
	images.clear();
	writes.clear();
	copies.clear();
	// Pointed at by the writes
	buffers.reserve(replacements.size());
	images.reserve(replacements.size());
	writes.reserve(replacements.size());
	copies.reserve(game->layout->active_bindings.size());
	for (UINT binding : game->layout->active_bindings) {
		const SetReplacement *replaced = NULL;

		for (const SetReplacement &replacement : replacements) {
			if (std::get<0>(replacement) == binding)
				replaced = &replacement;
		}

		if (replaced) {
			VkWriteDescriptorSet write = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };

			write.dstSet = set;
			write.dstBinding = binding;
			write.descriptorCount = 1;
			write.descriptorType = bindings[binding].type;
			if (std::get<4>(*replaced)) {
				images.push_back({ VK_NULL_HANDLE, std::get<4>(*replaced), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL });
				write.pImageInfo = &images.back();
			} else {
				buffers.push_back({ std::get<1>(*replaced), std::get<2>(*replaced), std::get<3>(*replaced) });
				write.pBufferInfo = &buffers.back();
			}
			writes.push_back(write);
		} else if (!bindings[binding].fixed) {
			VkCopyDescriptorSet copy = { VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET };

			copy.srcSet = game->set;
			copy.srcBinding = binding;
			copy.dstSet = set;
			copy.dstBinding = binding;
			copy.descriptorCount = bindings[binding].count;
			copies.push_back(copy);
		}
	}
	api.UpdateDescriptorSets(mods_device, (uint32_t)writes.size(), writes.data(), (uint32_t)copies.size(), copies.data());

	mod_sets.emplace_hint(found, key, ModSet{ set, game->layout, mods_frame });
	stats.sets_made++;
	return set;
}

// Those the command buffers that were recorded with them are taken to be
// done with, like the buffers of the mods
static void release_unused_mod_sets()
{
	UINT frame = mods_frame;

	for (auto i = mod_sets.begin(); i != mod_sets.end();) {
		if (frame - i->second.used_frame <= MIRROR_KEEP_FRAMES) {
			++i;
			continue;
		}
		spare_sets[i->second.layout.get()].sets.push_back(i->second.set);
		i = mod_sets.erase(i);
	}
}

static void destroy_mod_sets()
{
	for (VkDescriptorPool pool : set_pools)
		api.DestroyDescriptorPool(mods_device, pool, NULL);
	set_pools.clear();
	spare_sets.clear();
	mod_sets.clear();
}

// -----------------------------------------------------------------------------
// Pipelines for the draws of mods
//
// The vertex input is part of a pipeline. A mod whose vertex buffers have
// other strides than the game's, or elements of another format (a skeleton
// with more bones than the indices of the game's vertices can name), draws
// with a pipeline made of what the game's was created from, with that for
// its vertex input. With the lock of dx12/Bridge.h held.

static const struct {
	VkFormat vk;
	DXGI_FORMAT dxgi;
} vertex_formats[] = {
	{ VK_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM },
	{ VK_FORMAT_R8_UINT, DXGI_FORMAT_R8_UINT },
	{ VK_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UNORM },
	{ VK_FORMAT_R8G8_UINT, DXGI_FORMAT_R8G8_UINT },
	{ VK_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM },
	{ VK_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM },
	{ VK_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_UINT },
	{ VK_FORMAT_R8G8B8A8_SINT, DXGI_FORMAT_R8G8B8A8_SINT },
	{ VK_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM },
	{ VK_FORMAT_A2B10G10R10_UNORM_PACK32, DXGI_FORMAT_R10G10B10A2_UNORM },
	{ VK_FORMAT_R16_UNORM, DXGI_FORMAT_R16_UNORM },
	{ VK_FORMAT_R16_UINT, DXGI_FORMAT_R16_UINT },
	{ VK_FORMAT_R16_SFLOAT, DXGI_FORMAT_R16_FLOAT },
	{ VK_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_UNORM },
	{ VK_FORMAT_R16G16_SNORM, DXGI_FORMAT_R16G16_SNORM },
	{ VK_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16_UINT },
	{ VK_FORMAT_R16G16_SINT, DXGI_FORMAT_R16G16_SINT },
	{ VK_FORMAT_R16G16_SFLOAT, DXGI_FORMAT_R16G16_FLOAT },
	{ VK_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM },
	{ VK_FORMAT_R16G16B16A16_SNORM, DXGI_FORMAT_R16G16B16A16_SNORM },
	{ VK_FORMAT_R16G16B16A16_UINT, DXGI_FORMAT_R16G16B16A16_UINT },
	{ VK_FORMAT_R16G16B16A16_SINT, DXGI_FORMAT_R16G16B16A16_SINT },
	{ VK_FORMAT_R16G16B16A16_SFLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT },
	{ VK_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT },
	{ VK_FORMAT_R32_SINT, DXGI_FORMAT_R32_SINT },
	{ VK_FORMAT_R32_SFLOAT, DXGI_FORMAT_R32_FLOAT },
	{ VK_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32_UINT },
	{ VK_FORMAT_R32G32_SINT, DXGI_FORMAT_R32G32_SINT },
	{ VK_FORMAT_R32G32_SFLOAT, DXGI_FORMAT_R32G32_FLOAT },
	{ VK_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32_UINT },
	{ VK_FORMAT_R32G32B32_SINT, DXGI_FORMAT_R32G32B32_SINT },
	{ VK_FORMAT_R32G32B32_SFLOAT, DXGI_FORMAT_R32G32B32_FLOAT },
	{ VK_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_UINT },
	{ VK_FORMAT_R32G32B32A32_SINT, DXGI_FORMAT_R32G32B32A32_SINT },
	{ VK_FORMAT_R32G32B32A32_SFLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT },
};

static DXGI_FORMAT dxgi_format(VkFormat format)
{
	for (const auto &known : vertex_formats) {
		if (known.vk == format)
			return known.dxgi;
	}
	return DXGI_FORMAT_UNKNOWN;
}

static VkFormat vk_format(DXGI_FORMAT format)
{
	for (const auto &known : vertex_formats) {
		if (known.dxgi == format)
			return known.vk;
	}
	return VK_FORMAT_UNDEFINED;
}

// Of an input layout a mod has set
struct InputElement {
	DXGI_FORMAT format;
	UINT offset;
};

static std::vector<InputElement> input_elements(const ShimInputLayout *layout)
{
	std::vector<InputElement> elements;

	for (const D3D12_INPUT_ELEMENT_DESC &element : layout->mElements)
		elements.push_back({ element.Format, element.AlignedByteOffset });
	return elements;
}

// The vertex input for the elements, if any, and the strides, if those are
// given, and any replacement shaders and their layout.
static VkPipeline make_variant(const PipelineRecipe *recipe, const std::vector<InputElement> *elements, const UINT *strides,
		const BlendOverride *blend,
		std::span<const VkShaderModule> modules, VkPipelineLayout layout, bool pink,
		VkResult *result = nullptr, bool clean = false)
{
	if (result)
		*result = VK_ERROR_FEATURE_NOT_PRESENT;
	VkGraphicsPipelineCreateInfo info = recipe->info;
	VkPipelineVertexInputStateCreateInfo input;
	std::vector<VkVertexInputBindingDescription> bindings;
	std::vector<VkVertexInputAttributeDescription> attributes;
	std::vector<VkPipelineShaderStageCreateInfo> stages;
	VkPipelineColorBlendStateCreateInfo colors;
	VkPipelineMultisampleStateCreateInfo samples;
	VkPipelineDynamicStateCreateInfo dynamic = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
	std::vector<VkDynamicState> states;
	VkPipeline variant = VK_NULL_HANDLE;
	size_t i;

	if (blend) {
		colors = *info.pColorBlendState;
		colors.logicOpEnable = blend->logic_op;
		colors.pAttachments = blend->attachments.data();
		info.pColorBlendState = &colors;
		samples = *info.pMultisampleState;
		samples.alphaToCoverageEnable = blend->coverage;
		samples.pSampleMask = &blend->sample_mask;
		info.pMultisampleState = &samples;
		if (blend->constants && !recipe->dynamic_blend_constants) {
			if (info.pDynamicState && info.pDynamicState->dynamicStateCount) {
				dynamic = *info.pDynamicState;
				states.assign(dynamic.pDynamicStates, dynamic.pDynamicStates + dynamic.dynamicStateCount);
			}
			states.push_back(VK_DYNAMIC_STATE_BLEND_CONSTANTS);
			dynamic.dynamicStateCount = (UINT)states.size();
			dynamic.pDynamicStates = states.data();
			info.pDynamicState = &dynamic;
		}
	}

	if (strides) {
		if (!info.pVertexInputState)
			return VK_NULL_HANDLE;
		input = *info.pVertexInputState;
		bindings.assign(input.pVertexBindingDescriptions, input.pVertexBindingDescriptions + input.vertexBindingDescriptionCount);
		attributes.assign(input.pVertexAttributeDescriptions, input.pVertexAttributeDescriptions + input.vertexAttributeDescriptionCount);
		for (VkVertexInputBindingDescription &binding : bindings) {
			if (binding.binding < MAX_VBS)
				binding.stride = strides[binding.binding];
		}

		// Its elements are the attributes in their order, see
		// VkScopeInputElements
		if (elements && elements->size() != attributes.size())
			return VK_NULL_HANDLE;
		for (i = 0; elements && i < attributes.size(); i++) {
			const InputElement *element = &(*elements)[i];

			if (element->format != dxgi_format(attributes[i].format)) {
				attributes[i].format = vk_format(element->format);
				if (!attributes[i].format)
					return VK_NULL_HANDLE;
			}
			if (element->offset != D3D12_APPEND_ALIGNED_ELEMENT)
				attributes[i].offset = element->offset;
		}

		input.pVertexBindingDescriptions = bindings.data();
		input.pVertexAttributeDescriptions = attributes.data();
		info.pVertexInputState = &input;
	}

	if (!modules.empty()) {
		size_t remaining = std::ranges::count_if(modules, [](auto module) { return !!module; });

		stages.assign(info.pStages, info.pStages + info.stageCount);
		for (VkPipelineShaderStageCreateInfo &stage : stages) {
			const auto index = stage_of(stage.stage);
			VkShaderModule module = index >= 0 && size_t(index) < modules.size() ? modules[index] : VK_NULL_HANDLE;

			if (!module)
				continue;
			// One with its code in the chain instead would have to be
			// given ours there
			if (!stage.module)
				return VK_NULL_HANDLE;
			stage.module = module;
			if (pink && stage.stage == VK_SHADER_STAGE_FRAGMENT_BIT) {
				stage.pName = "main";
				stage.pSpecializationInfo = nullptr;
			}
			--remaining;
		}
		if (remaining)
			return VK_NULL_HANDLE;
		info.pStages = stages.data();
		info.layout = layout;
	}

	Profiling::Spike::Scope spike(Profiling::Spike::VK_MOD_PIPELINE, L"vkCreateGraphicsPipelines");
	ShaderStats::Timer timer(ShaderStats::driver);
	RenderTrace::Span driver("Vulkan.DriverPSO", UINT64(recipe));
	auto status = clean ? api.CreateGraphicsPipelines(mods_device, VK_NULL_HANDLE, 1, &info, nullptr, &variant)
		: vk_mod_pipeline_cache.create(api.CreateGraphicsPipelines, mods_device, info, &variant);
	if (result)
		*result = status;
	return status == VK_SUCCESS ? variant : VK_NULL_HANDLE;
}

static PipelineVariant pipeline_variant(Pipeline *pipeline, const ShimInputLayout *layout, const UINT *strides, const BlendOverride *blend, bool pink = false)
{
	UINT64 layout_id = layout ? layout->mId : 0;
	std::shared_ptr<PipelineRecipe> recipe;
	PipelineVariant made = {};
	bool found = false;
	UINT64 start;

	AcquireSRWLockShared(&registry_lock);
	for (const PipelineVariant &variant : pipeline->variants) {
		if (!variant.patched && variant.pink == pink && variant.layout == layout_id && !memcmp(variant.strides, strides, sizeof(variant.strides))
		    && (blend ? variant.blend && *variant.blend == *blend : !variant.blend)) {
			made = variant;
			found = true;
			break;
		}
	}
	recipe = pipeline->recipe;
	ReleaseSRWLockShared(&registry_lock);
	if (found || !recipe)
		return made;

	start = ticks();
	made.layout = layout_id;
	memcpy(made.strides, strides, sizeof(made.strides));
	std::vector<InputElement> elements;
	if (layout)
		elements = input_elements(layout);
	if (blend)
		made.blend = std::make_shared<BlendOverride>(*blend);
	const bool changed_input = layout || memcmp(strides, pipeline->vb_strides, sizeof(made.strides));
	made.pink = pink;
	VkShaderModule fragment = VK_NULL_HANDLE;
	if (pink) {
		auto *code = HuntingPixelShader(true);
		if (!code)
			return {};
		VkShaderModuleCreateInfo info = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
		info.codeSize = code->GetBufferSize();
		info.pCode = static_cast<const uint32_t*>(code->GetBufferPointer());
		if (api.CreateShaderModule(mods_device, &info, nullptr, &fragment) != VK_SUCCESS)
			return {};
	}
	VkShaderModule modules[DX12_STAGE_CS]{};
	modules[DX12_STAGE_PS] = fragment;
	made.pipeline = make_variant(recipe.get(), layout ? &elements : NULL, changed_input ? strides : nullptr, blend,
		fragment ? std::span<const VkShaderModule>(modules) : std::span<const VkShaderModule>{}, recipe->info.layout, pink);
	if (fragment)
		api.DestroyShaderModule(mods_device, fragment, nullptr);
	stats.variants_made++;
	stats.variants_failed += !made.pipeline;
	stats.variant_ticks += ticks() - start;

	AcquireSRWLockExclusive(&registry_lock);
	if (pipeline->recipe == recipe) {
		// Also one that could not be made, which is not tried again
		pipeline->variants.push_back(made);
	} else if (made.pipeline) {
		// The game has destroyed its pipeline since
		dead_variants.push_back(made.pipeline);
		made.pipeline = VK_NULL_HANDLE;
	}
	ReleaseSRWLockExclusive(&registry_lock);
	return made;
}

static void destroy_variants(bool all)
{
	std::vector<VkPipeline> dead;

	AcquireSRWLockExclusive(&registry_lock);
	dead.swap(dead_variants);
	for (auto &entry : pipelines) {
		if (!all)
			break;
		for (const PipelineVariant &variant : entry.second->variants) {
			if (variant.pipeline)
				dead.push_back(variant.pipeline);
		}
		entry.second->variants.clear();
	}
	ReleaseSRWLockExclusive(&registry_lock);

	for (VkPipeline pipeline : dead)
		api.DestroyPipeline(mods_device, pipeline, NULL);
}

// -----------------------------------------------------------------------------
// The draws not worth stopping for
//
// A mod that goes by meshes has a command list run for every draw that asks
// for the TextureOverride section of its index buffer, which few have. The
// threads recording find that out themselves where it is certain, as in
// dx12/DrawPath: the command lists of the shaders can do nothing but ask, and
// with track_region_hashes no section is looked for by the hash of the
// indices unless it has a match_index_count that is the draw's.

const UINT INDEX_COUNT_BITS = 1 << 16;
struct BufferOverrideFilter {
	bool fuzzy_sections;
	bool fuzzy_buffers;
	UINT quiet_cb_bytes;
	// Collisions can only send an extra draw to the full matcher.
	UINT64 counts[INDEX_COUNT_BITS / 64];
	UINT64 hashes[INDEX_COUNT_BITS / 64];
};
static std::shared_ptr<const BufferOverrideFilter> buffer_filter;
static std::atomic<UINT> buffer_filter_generation;

// Pin the immutable rules across concurrent reloads without taking a lock
// or incrementing a reference count on every draw.
static const BufferOverrideFilter* current_buffer_filter()
{
	static thread_local std::shared_ptr<const BufferOverrideFilter> cached;
	static thread_local UINT generation;
	const UINT current = buffer_filter_generation.load(std::memory_order_acquire);
	if (generation != current) {
		AcquireSRWLockShared(&wanted_lock);
		cached = buffer_filter;
		ReleaseSRWLockShared(&wanted_lock);
		generation = current;
	}
	return cached.get();
}

// The descriptor range can truncate a block to any smaller size. Only a
// prefix with no matching descriptor hash is safe without reading the set.
static UINT unmatched_constant_buffer_prefix()
{
	constexpr UINT limit = D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
	if (G->mTextureOverrideMap.empty())
		return limit;
	for (UINT bytes = 16; bytes <= limit; bytes += 16) {
		const auto desc = constant_buffer_desc(bytes);
		if (G->mTextureOverrideMap.count(crc32c_hw(0, &desc, sizeof(desc))))
			return bytes - 16;
	}
	return limit;
}

static UINT index_count_bit(UINT count)
{
	return (count * 0x9e3779b1u) >> 16;
}

// With the lock of dx12/Bridge.h held
static void collect_buffer_overrides()
{
	auto next = std::make_shared<BufferOverrideFilter>();
	for (const auto &entry : G->mTextureOverrideDrawIndexMap) {
		UINT bit = index_count_bit(entry.first);
		next->counts[bit / 64] |= 1ull << (bit % 64);
		for (const TextureOverrideFuzzyMatch &section : entry.second) {
			bit = index_count_bit(section.hash);
			next->hashes[bit / 64] |= 1ull << (bit % 64);
		}
	}
	next->fuzzy_sections = !G->mFuzzyTextureOverrides.empty();
	next->fuzzy_buffers = !G->fuzzy_texture_overrides_by_dimension[D3D11_RESOURCE_DIMENSION_BUFFER].empty();
	next->quiet_cb_bytes = next->fuzzy_buffers ? 0 : unmatched_constant_buffer_prefix();
	AcquireSRWLockExclusive(&wanted_lock);
	buffer_filter = std::move(next);
	buffer_filter_generation.fetch_add(1, std::memory_order_release);
	ReleaseSRWLockExclusive(&wanted_lock);
}

// A game whose meshes are in memory it does not have mapped, as on a GPU the
// CPU can reach only a little memory of (no resizable BAR), copies them there
// from a staging buffer. What region_hash cannot read is then known by the
// copy that wrote it. The copies a command buffer records are only noted with
// it; their sources are hashed when it is handed to a queue, by when the game
// has to have written them, and what they wrote is known once the queue took
// it. Only a region that is exactly what a copy wrote is known this way, which
// is how the game draws them.
//
// The engine looks at a draw when it is recorded: one recorded before the
// upload of its indices was submitted, as with both in one submission, is
// matched from the next frame on. Writes are known in the order they were
// submitted in, not the one the GPU runs them in.
struct IndexUpload {
	VkDeviceSize bytes;
	uint32_t hash;
};

// By buffer and offset. Not with memory_lock, which is held for as long as the
// bones take to read while the game records its copies.
static std::unordered_map<VkBuffer, std::map<VkDeviceSize, IndexUpload>> index_uploads;
static SRWLOCK upload_lock = SRWLOCK_INIT;
// Since the last report
static volatile LONG uploads_hashed;
static volatile LONG64 uploads_hashed_bytes, upload_ticks;
// Of those, read by mapping the memory of the source here
static MappedHere uploads_mapped_here;
// What the command buffers being handed to a queue on this thread write, with
// the hashes of their sources as they are now
static std::vector<IndexWrite>& pending_index_writes()
{
	// Debug iterators allocate even for an empty vector. A rejected DLL load
	// must not register its destructor before DllMain checks the target.
	static thread_local std::vector<IndexWrite> writes;
	return writes;
}

// Whether a section can be for this many bytes of indices. Hashing every copy
// would read all the game uploads, hundreds of MB, from write-combined memory.
// A section added by a reload is not found for meshes uploaded before it.
static bool upload_wanted(VkDeviceSize bytes)
{
	const auto *overrides = current_buffer_filter();
	UINT bit;

	if (!bytes || bytes > UINT_MAX)
		return false;
	if (G->hunting == HUNTING_MODE_ENABLED)
		return true;
	if (!G->track_region_hashes)
		return false;
	// The sections are not known before the first frame
	if (!overrides || overrides->fuzzy_buffers)
		return true;
	if (bytes % 2 == 0) {
		bit = index_count_bit((UINT)(bytes / 2));
		if (overrides->counts[bit / 64] & 1ull << (bit % 64))
			return true;
	}
	if (bytes % 4 == 0) {
		bit = index_count_bit((UINT)(bytes / 4));
		if (overrides->counts[bit / 64] & 1ull << (bit % 64))
			return true;
	}
	return false;
}

// With upload_lock held. What the write overlaps is no longer what was hashed.
static void note_upload(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize bytes, uint32_t hash)
{
	auto found = index_uploads.find(buffer);

	if (found == index_uploads.end()) {
		if (!hash)
			return;
		found = index_uploads.emplace(buffer, std::map<VkDeviceSize, IndexUpload>()).first;
	}
	std::map<VkDeviceSize, IndexUpload> &map = found->second;
	auto i = map.lower_bound(offset);
	if (hash && i != map.end() && i->first == offset && i->second.bytes == bytes) {
		i->second.hash = hash;
		return;
	}
	if (i != map.begin() && std::prev(i)->first + std::prev(i)->second.bytes > offset)
		--i;
	while (i != map.end() && i->first < offset + bytes)
		i = map.erase(i);
	if (hash)
		map.emplace_hint(i, offset, IndexUpload{ bytes, hash });
}

static bool mesh_buffer(VkBuffer buffer, VkDeviceSize *size)
{
	auto found = buffers.find(buffer);

	VkBufferUsageFlags usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
	if (G->hunting == HUNTING_MODE_ENABLED || G->track_region_hashes)
		usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
	if (found == buffers.end() || !(found->second.usage & usage))
		return false;
	*size = found->second.size;
	return true;
}

// On the thread recording to it
static void note_index_write(VkCommandBuffer cmd, const IndexWrite &write)
{
	CmdState *state = cmd_state(cmd);

	if (!state->index_writes)
		state->index_writes = new std::vector<IndexWrite>();
	state->index_writes->push_back(write);
}

void VkModsCopyBuffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst, uint32_t count, const VkBufferCopy *regions)
{
	VkDeviceSize size;
	uint32_t r;

	AcquireSRWLockShared(&memory_lock);
	bool known = mesh_buffer(dst, &size);
	ReleaseSRWLockShared(&memory_lock);
	if (!known)
		return;

	for (r = 0; r < count; r++)
		note_index_write(cmd, { INDEX_COPY, dst, regions[r].dstOffset, regions[r].size, src, regions[r].srcOffset, 0 });
}

void VkModsUpdateBuffer(VkCommandBuffer cmd, VkBuffer dst, VkDeviceSize offset, VkDeviceSize bytes, const void *data)
{
	VkDeviceSize size;

	AcquireSRWLockShared(&memory_lock);
	bool known = mesh_buffer(dst, &size);
	ReleaseSRWLockShared(&memory_lock);
	if (!known)
		return;

	note_index_write(cmd, { INDEX_UPDATE, dst, offset, bytes, VK_NULL_HANDLE, 0, crc32c_hw(0, data, (size_t)bytes) });
}

void VkModsFillBuffer(VkCommandBuffer cmd, VkBuffer dst, VkDeviceSize offset, VkDeviceSize bytes)
{
	VkDeviceSize size;

	AcquireSRWLockShared(&memory_lock);
	bool known = mesh_buffer(dst, &size);
	ReleaseSRWLockShared(&memory_lock);
	if (!known || offset >= size)
		return;

	if (bytes == VK_WHOLE_SIZE)
		bytes = (size - offset) & ~(VkDeviceSize)3;
	note_index_write(cmd, { INDEX_FILL, dst, offset, bytes, VK_NULL_HANDLE, 0, 0 });
}

// The hash of what a copy reads now, 0 if there is no telling. Only of a source
// the GPU does not write: the commands before the copy may have, mapped or not.
static uint32_t copy_source_hash(const IndexWrite &write)
{
	VkDeviceMemory unmapped = VK_NULL_HANDLE;
	VkDeviceSize start = 0;
	uint32_t hash = 0;
	const char *why;
	const BYTE *data;

	AcquireSRWLockShared(&memory_lock);
	auto from = buffers.find(write.src);
	if (from != buffers.end() && !(from->second.usage & ~GPU_READ_ONLY_USAGE)) {
		data = mapped_bytes(write.src, write.src_offset, write.bytes);
		if (data) {
			hash = Dx12Crc32cWriteCombined(0, data, (size_t)write.bytes);
		} else if (from->second.memory && write.src_offset + write.bytes <= from->second.size) {
			// As VkModsCopyBufferToImage has it: the game may have
			// unmapped the memory it filled the source through
			unmapped = from->second.memory;
			start = from->second.memory_offset + write.src_offset;
		}
	}
	ReleaseSRWLockShared(&memory_lock);

	if (unmapped && !hash_unmapped(unmapped, start, write.bytes, &hash, &why, &uploads_mapped_here))
		hash = 0;
	return hash;
}

void VkModsIndexWritesSubmitting(VkCommandBuffer cmd)
{
	CmdState *state = known_cmd_state(cmd);
	UINT64 start;
	VkDeviceSize size;
	bool fits;

	if (!state || !state->index_writes || state->index_writes->empty())
		return;

	start = G->vk_dump_hashes ? ticks() : 0;
	auto &submitting = pending_index_writes();
	for (IndexWrite write : *state->index_writes) {
		AcquireSRWLockShared(&memory_lock);
		fits = mesh_buffer(write.dst, &size) && write.offset + write.bytes <= size;
		ReleaseSRWLockShared(&memory_lock);

		// Written all the same where the hash is 0, which only forgets
		if (!fits || !upload_wanted(write.bytes))
			write.hash = 0;
		else if (write.kind == INDEX_COPY)
			write.hash = copy_source_hash(write);
		if (write.hash && write.kind != INDEX_FILL) {
			InterlockedIncrement(&uploads_hashed);
			InterlockedAdd64(&uploads_hashed_bytes, write.bytes);
		}
		submitting.push_back(write);
	}
	if (start)
		InterlockedAdd64(&upload_ticks, ticks() - start);
}

void VkModsIndexWritesSubmitted(bool taken)
{
	auto &submitting = pending_index_writes();
	if (submitting.empty())
		return;

	if (taken) {
		AcquireSRWLockExclusive(&upload_lock);
		for (const IndexWrite &write : submitting)
			note_upload(write.dst, write.offset, write.bytes, write.hash);
		ReleaseSRWLockExclusive(&upload_lock);
	}
	submitting.clear();
}

static void forget_uploads(VkBuffer buffer)
{
	AcquireSRWLockExclusive(&upload_lock);
	index_uploads.erase(buffer);
	ReleaseSRWLockExclusive(&upload_lock);
}

static bool uploaded_hash(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize bytes, uint32_t *hash)
{
	bool found = false;

	AcquireSRWLockShared(&upload_lock);
	auto in = index_uploads.find(buffer);
	if (in != index_uploads.end()) {
		auto at = in->second.find(offset);
		if (at != in->second.end() && at->second.bytes == bytes) {
			*hash = at->second.hash;
			found = true;
		}
	}
	ReleaseSRWLockShared(&upload_lock);
	return found;
}

static volatile LONG fast_draws, quiet_draws;

// As the engine works out the region of the indices it asks about
static bool draw_indices(const CmdState *state, uint32_t count, uint32_t first, VkDeviceSize *offset, UINT *bytes)
{
	UINT index_bytes = state->index_type == VK_INDEX_TYPE_UINT16 ? 2 : state->index_type == VK_INDEX_TYPE_UINT32 ? 4 : 0;

	if (!index_bytes || !state->ib || (UINT64)count * index_bytes > UINT_MAX || (UINT64)first * index_bytes > UINT_MAX)
		return false;
	*offset = state->ib_offset + (VkDeviceSize)first * index_bytes;
	*bytes = count * index_bytes;
	return true;
}

// Without the lock. True if the indices of the draw are not mapped, a copy
// had their hash, and no section is for that.
static bool upload_is_quiet(const CmdState *state, uint32_t count, uint32_t first, const UINT64 *hashes)
{
	VkDeviceSize offset;
	uint32_t hash;
	bool mapped;
	UINT bytes, bit;

	if (!draw_indices(state, count, first, &offset, &bytes) || written_before(state->index_writes, state->ib, offset, bytes, &hash))
		return false;
	// region_hash goes by what is mapped first
	AcquireSRWLockShared(&memory_lock);
	mapped = !!mapped_bytes(state->ib, offset, bytes);
	ReleaseSRWLockShared(&memory_lock);
	if (mapped || !uploaded_hash(state->ib, offset, bytes, &hash))
		return false;
	bit = index_count_bit(hash);
	return !(hashes[bit / 64] & 1ull << (bit % 64));
}

// Without the lock. True if the indices of the draw are known to be what they
// were when region_hash had their hash, and no section is for that.
static bool region_is_quiet(const CmdState *state, uint32_t count, uint32_t first, const UINT64 *hashes)
{
	BYTE samples[REGION_SAMPLES * REGION_SAMPLE_BYTES];
	VkDeviceSize offset;
	const BYTE *data;
	RegionMemo *memo;
	RegionMemo was;
	LONG sequence;
	uint32_t hash;
	UINT bytes, bit;

	// What region_hash would say of it then is not what the memo has
	if (!draw_indices(state, count, first, &offset, &bytes) || written_before(state->index_writes, state->ib, offset, bytes, &hash))
		return false;

	memo = region_memo(state->ib, offset, bytes);
	sequence = memo->sequence;
	if (sequence & 1)
		return false;
	was.buffer = memo->buffer;
	was.offset = memo->offset;
	was.bytes = memo->bytes;
	was.hash = memo->hash;
	was.hashed_frame = memo->hashed_frame;
	memcpy(was.samples, memo->samples, sizeof(was.samples));
	MemoryBarrier();
	if (memo->sequence != sequence)
		return false;

	// Without a hash the engine goes by that of the buffer instead, and it
	// is region_hash that has the indices hashed again every so often
	if (was.buffer != state->ib || was.offset != offset || was.bytes != bytes || !was.hash
	    || mods_frame - was.hashed_frame >= REGION_REHASH_FRAMES)
		return false;
	bit = index_count_bit(was.hash);
	if (hashes[bit / 64] & 1ull << (bit % 64))
		return false;

	AcquireSRWLockShared(&memory_lock);
	data = mapped_bytes(state->ib, offset, was.bytes);
	if (data)
		take_samples(data, was.bytes, samples);
	ReleaseSRWLockShared(&memory_lock);
	return data && !memcmp(samples, was.samples, sizeof(samples));
}

static bool packed_component_input(const Pipeline &pipeline, const CmdState &state)
{
	const auto *strides = pipeline.vb_strides;
	return LodProgram::packed_components.load(std::memory_order_relaxed) && pipeline.vbs_known &&
		pipeline.triangle_list && (pipeline.vbs & 7) == 7 && !(pipeline.vbs_per_instance & 7) &&
		LodProgram::component_layout(strides[0], strides[1], strides[2]) &&
		state.ib && (state.vbs_bound & 7) == 7;
}

// Without the lock. True only if the engine would look at the draw and leave
// it at that.
static bool draw_is_boring(Pipeline *pipeline, const CmdState *state, bool indexed, uint32_t count, uint32_t first, SlowReason *reason)
{
	const auto *overrides = current_buffer_filter();
	Dx12DrawFilter filter;
	UINT bit, i;

	// A frame being analysed has the dumps of the command lists do
	// something, which the filter takes them not to
	*reason = SLOW_SETTINGS;
	if (indexed && !first && packed_component_input(*pipeline, *state))
		return false;
	if (indexed && pipeline->vbs_known && LodProgram::observing(pipeline->shaders[DX12_STAGE_VS], pipeline->vbs))
		return false;
	if (want_all || G->analyse_frame || !overrides || pipeline->fix_stages)
		return false;

	*reason = SLOW_LISTS;
	if (!Dx12FilterOnlyChecks(&pipeline->filter, &filter))
		return false;

	// Keep mixed texture checks on the full path whenever a buffer check
	// would have opened the scope that exposes the game's views.
	*reason = SLOW_CONSTANTS;
	for (i = 0; i < filter.cb_count; i++) {
		const auto &cb = filter.cbs[i];
		const ShaderLayout *shader = pipeline->layouts[cb.stage];
		if (!shader || cb.slot >= shader->cbs.size())
			continue;
		const auto &block = shader->cbs[cb.slot];
		if (filter.texture_count || (cb.slot < SHIM_CBV_SLOTS && block.bytes > overrides->quiet_cb_bytes
		    && block.set < MAX_SETS && state->sets[block.set]))
			return false;
	}

	if (!filter.ib || !indexed)
		return true;

	*reason = SLOW_INDEX_COUNT;
	if (overrides->fuzzy_sections && (overrides->fuzzy_buffers || filter.texture_count))
		return false;
	if (!G->track_region_hashes)
		return true;
	bit = index_count_bit(count);
	if (!(overrides->counts[bit / 64] & 1ull << (bit % 64)))
		return true;
	if (!region_is_quiet(state, count, first, overrides->hashes) && !upload_is_quiet(state, count, first, overrides->hashes))
		return false;
	if (G->vk_dump_hashes)
		InterlockedIncrement(&quiet_draws);
	return true;
}

// -----------------------------------------------------------------------------
// The engine, for a draw of the game

struct Scope {
	VkCommandBuffer cmd;
	CmdState state;
	// The state of cmd itself, of which state is a copy
	CmdState *recorded;
	bool indexed;
	// The index buffer once the engine has asked for it
	PublishedBuffer *ib;
	PublishedBuffer *vertex_bindings[MAX_VBS];
	// What the draws of mods have left bound, where that is not what the
	// game has
	UINT vbs_changed;
	bool ib_changed;
	VkBuffer vbs[MAX_VBS];
	VkDeviceSize vb_offsets[MAX_VBS];
	VkBuffer bound_ib;
	VkDeviceSize bound_ib_offset;
	VkIndexType bound_index_type;
	UINT sets_changed;
	VkDescriptorSet sets[MAX_SETS];
	uint32_t dynamic[MAX_SETS][MAX_DYNAMIC];
	VkPipeline bound_pipeline;
	// The input layout the engine was given for the pipeline's, see
	// VkScopeInputElements
	ID3D11InputLayout *game_layout;
	// Draws of mods that could not be made, see mod_draws
	UINT mod_draws_failed;
	// The constant buffers the engine has asked for, a bit for each by
	// stage, and what it was given
	UINT cbs_asked[DX12_STAGE_COUNT];
	ID3D11Buffer *cbs[DX12_STAGE_COUNT][SHIM_CBV_SLOTS];
	struct ConstantCopy {
		Microsoft::WRL::ComPtr<ID3D11Resource> destination, source;
		UINT64 destination_version, source_version;
		UINT epoch;
	} constant_copy;
	// The same of the buffers at the first t registers
	UINT srvs_asked[DX12_STAGE_COUNT];
	ID3D11ShaderResourceView *srvs[DX12_STAGE_COUNT][SCOPE_SRVS];
	MaterialMaps material_maps;
	UINT original_formats_asked;
	DXGI_FORMAT original_formats[SCOPE_SRVS];
	GameView *original_views[SCOPE_SRVS];
	// One of those could not be shown. What a mod makes of nothing is not
	// worth drawing.
	bool srv_missing;
	// The game's draw
	UINT count, first;
	INT vertex_offset;
};

struct ModDrawBatch {
	std::shared_ptr<const BlendOverride> blend;
	std::array<float, 4> blend_constants;
	VkRenderPass load_pass;
	UINT vbs_set;
	VkBuffer vbs[MAX_VBS];
	VkDeviceSize vb_offsets[MAX_VBS];
	bool ib_set;
	VkBuffer ib;
	VkDeviceSize ib_offset;
	// How much of the index buffer there is from ib_offset on, 0 if that is
	// not known
	VkDeviceSize ib_bytes;
	VkIndexType index_type;
	bool indexed;
	UINT draw_count;
	// Descriptor sets, and the offsets each is bound with: as many as the
	// game's in its place
	UINT sets_set;
	VkDescriptorSet sets[MAX_SETS];
	uint32_t dynamic[MAX_SETS][MAX_DYNAMIC];
	// Not the game's if set
	VkPipeline pipeline;
	// What the vertex input of that is for: the input layout the mod has
	// set, if it is not the game's, and the strides
	const ShimInputLayout *input_layout;
	UINT strides[MAX_VBS];
	// The set of the patched shaders, at that number with that layout,
	// and the offset of its IniParams if it has those
	VkDescriptorSet patch_set;
	uint32_t patch_slot, patch_offset;
	bool patch_dynamic;
	VkPipelineLayout patch_layout;
	UINT64 effective[DX12_STAGE_PS + 1]{};
	TextureSlots required[DX12_STAGE_PS + 1], supplied[DX12_STAGE_PS + 1];
	const char *fallback = "";
};

// When the original draw is skipped, pre and post commands can each supply
// part of the replacement. Keep them together so a failed part leaves the
// original mesh visible.
static std::vector<ModDrawBatch> mod_batches;
static std::vector<ModDraw> mod_draws;

// Where the GPU was when the game's device was lost (VkModsDeviceLost), with
// VK_NV_device_diagnostic_checkpoints: a checkpoint recorded to a command
// buffer is the address of one of these, which says what it was put before.
// They are given out in a ring that takes some frames to go round.
struct Checkpoint {
	const char *what;
	UINT frame;
	VkCommandBuffer cmd;
	// The game's draw, where it is about one
	UINT game_count, game_first;
	INT game_base_vertex;
	// The mod's, where it is one
	UINT draw, draws, count, start, instances;
	INT base_vertex;
	VkBuffer ib, vb0;
	VkDeviceSize ib_offset, ib_bytes, vb0_offset;
	UINT index_bits;
};

const UINT CHECKPOINTS = 1 << 16;
static Checkpoint checkpoints[CHECKPOINTS];
static volatile LONG checkpoint_next;
static PFN_vkGetDeviceFaultInfoEXT get_fault_info;
static PFN_vkCmdSetCheckpointNV set_checkpoint;
static PFN_vkGetQueueCheckpointDataNV get_checkpoints;

// Filled in by the caller before it is set
static Checkpoint* checkpoint(VkCommandBuffer cmd, const char *what)
{
	Checkpoint *point = &checkpoints[(UINT)InterlockedIncrement(&checkpoint_next) % CHECKPOINTS];

	*point = {};
	point->what = what;
	point->frame = mods_frame;
	point->cmd = cmd;
	return point;
}

static Scope *scope;

static void reads_shim(UINT64 fence)
{
	scope->recorded->shim_fence = max(scope->recorded->shim_fence, fence);
}

bool VkInDrawScope()
{
	return !!scope;
}

void VkScopeNoteConstantCopy(ID3D11Resource *destination, ID3D11Resource *source)
{
	if (scope && handle_properties) {
		scope->constant_copy = { destination, source, ShimResourceOf(destination)->version,
			ShimResourceOf(source)->version, dx12_shim_epoch };
	}
}

bool VkScopeHasShader(int stage)
{
	return !!scope->state.pipeline->shaders[stage];
}

static PublishedBuffer *mesh_binding(VkBuffer buffer, UINT slot)
{
	auto *entry = publish_buffer(buffer, slot);
	if (entry && !G->track_region_hashes && G->hunting == HUNTING_MODE_ENABLED &&
			entry->object->r.desc.Width <= UINT_MAX) {
		auto hash = region_hash(buffer, entry, 0, entry->object->mDesc.ByteWidth, scope->state.index_writes);
		CriticalSectionGuard(&G->mResourcesLock);
		auto &info = G->mResources[entry->object];
		if (info.hash != hash) {
			info.orig_hash = info.hash = hash;
			info.texture_override_candidates_valid = false;
			ForgetTextureOverrideMiss(entry->object);
		}
	}
	return entry;
}

ID3D11Buffer* VkScopeVertexBuffer(UINT slot, UINT *stride)
{
	if (!scope || slot >= MAX_VBS)
		return nullptr;
	const auto &state = scope->state;
	const auto &pipeline = *state.pipeline;
	if (!state.vbs[slot] || !pipeline.vbs_known || !(pipeline.vbs & (1u << slot)))
		return nullptr;
	auto &binding = scope->vertex_bindings[slot];
	if (!binding)
		binding = mesh_binding(state.vbs[slot], slot);
	if (!binding)
		return nullptr;
	*stride = pipeline.vb_strides[slot];
	return binding->object;
}

ID3D11Buffer* VkScopeIndexBuffer(DXGI_FORMAT *format)
{
	if (!scope->indexed || !scope->state.ib)
		return NULL;
	if (scope->state.index_type != VK_INDEX_TYPE_UINT16 && scope->state.index_type != VK_INDEX_TYPE_UINT32)
		return NULL;

	if (!scope->ib)
		scope->ib = mesh_binding(scope->state.ib, MAX_VBS);
	if (!scope->ib)
		return NULL;

	*format = scope->state.index_type == VK_INDEX_TYPE_UINT16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
	return scope->ib->object;
}

bool VkScopeInputElements(std::vector<D3D11_INPUT_ELEMENT_DESC> *elements)
{
	const VkPipelineVertexInputStateCreateInfo *input;
	std::shared_ptr<PipelineRecipe> recipe;
	UINT indices = 0;
	uint32_t i, j;

	if (!scope)
		return false;
	Timed timed(TIMED_ANSWERS);

	AcquireSRWLockShared(&registry_lock);
	recipe = scope->state.pipeline->recipe;
	ReleaseSRWLockShared(&registry_lock);
	if (!recipe)
		return false;

	input = recipe->info.pVertexInputState;
	for (i = 0; i < input->vertexAttributeDescriptionCount; i++) {
		const VkVertexInputAttributeDescription *attribute = &input->pVertexAttributeDescriptions[i];
		D3D11_INPUT_ELEMENT_DESC element = {};

		if (attribute->format == VK_FORMAT_R8G8B8A8_UINT || attribute->format == VK_FORMAT_R16G16B16A16_UINT
		    || attribute->format == VK_FORMAT_R32G32B32A32_UINT) {
			element.SemanticName = "BLENDINDICES";
			element.SemanticIndex = indices++;
		} else {
			element.SemanticName = "ATTRIBUTE";
			element.SemanticIndex = attribute->location;
		}
		element.Format = dxgi_format(attribute->format);
		element.InputSlot = attribute->binding;
		element.AlignedByteOffset = attribute->offset;
		for (j = 0; j < input->vertexBindingDescriptionCount; j++) {
			if (input->pVertexBindingDescriptions[j].binding == attribute->binding
			    && input->pVertexBindingDescriptions[j].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE) {
				element.InputSlotClass = D3D11_INPUT_PER_INSTANCE_DATA;
				element.InstanceDataStepRate = 1;
			}
		}
		elements->push_back(element);
	}
	return !elements->empty();
}

void VkScopeSetGameLayout(ID3D11InputLayout *layout)
{
	if (scope)
		scope->game_layout = layout;
}

UINT64 VkScopeLayoutHash()
{
	UINT64 hash = 0;

	if (!scope)
		return 0;
	AcquireSRWLockShared(&registry_lock);
	if (scope->state.pipeline->recipe)
		hash = scope->state.pipeline->recipe->layout_hash;
	ReleaseSRWLockShared(&registry_lock);
	return hash;
}

void VkScopeSetLayoutHash(UINT64 hash)
{
	if (!scope)
		return;
	AcquireSRWLockShared(&registry_lock);
	if (scope->state.pipeline->recipe)
		scope->state.pipeline->recipe->layout_hash = hash;
	ReleaseSRWLockShared(&registry_lock);
}

ID3D11InputLayout* VkScopeGameLayout()
{
	return scope ? scope->game_layout : NULL;
}

// The buffer the draw has at a binding. If the game has not been seen to set
// one there, why not.
static const char* bound_buffer(const SpirvBinding *slot, SetBuffer *bound, const BoundSets *capture = nullptr,
		int64_t *dynamic = nullptr)
{
	const auto *game = capture ? capture : &scope->state;
	const SetBinding *binding = NULL;
	const char *why = NULL;

	if (slot->set >= MAX_SETS || !game->sets[slot->set])
		return "no descriptor set was bound at the number of its set";

	AcquireSRWLockShared(&descriptor_lock);
	DescriptorSet *set = find_set(game->sets[slot->set]);
	if (set && slot->binding < set->layout->bindings.size())
		binding = &set->layout->bindings[slot->binding];

	if (!set) {
		why = "its descriptor set was not seen being allocated";
	} else if (capture && binding && (binding->update_after_bind || binding->count > 1)) {
		why = "mutable descriptor or descriptor array";
	} else if (!binding || !binding->buffer || !binding->count) {
		why = "the layout of its descriptor set has no buffer at the binding";
	} else {
		*bound = set->buffers[binding->first];
		if (!bound->buffer)
			why = "the binding was not seen being written";
		else if (binding->dynamic && binding->first_dynamic >= game->dynamic_count[slot->set])
			why = "the offset its descriptor set was bound with is not known";
		else if (binding->dynamic) {
			if (dynamic)
				*dynamic = game->dynamic[slot->set][binding->first_dynamic];
			bound->offset += game->dynamic[slot->set][binding->first_dynamic];
		}
	}
	ReleaseSRWLockShared(&descriptor_lock);
	return why;
}

// For the report: the first few constant buffers there are to show, and what
// keeps one from being shown
static void note_constants(int stage, UINT slot, const SpirvBinding *block, const char *why)
{
	static std::unordered_set<std::string> noted;
	static std::unordered_set<UINT64> seen;
	char text[256];

	if (!G->vk_dump_hashes || noted.size() >= 48)
		return;
	// Not written out again for every draw to find it noted
	if (!seen.insert(((((UINT64)stage * 131 + slot) * 131 + block->bytes) * 131 + block->set) * 131 + block->binding + (why ? 1ull << 63 : 0)).second)
		return;
	_snprintf_s(text, _TRUNCATE, "Mods: %cs-cb%u is %u bytes at set %u binding %u%s%s", "vpghdc"[stage], slot, block->bytes,
		block->set, block->binding, why ? ", NOT SHOWN: " : "", why ? why : "");
	if (noted.insert(text).second)
		VkDumpNote("%s\n", text);
}

ID3D11Buffer* VkScopeConstantBuffer(int stage, UINT slot)
{
	const ShaderLayout *shader;
	const SpirvBinding *block;
	PublishedConstants *published;
	const char *why;
	SetBuffer bound;
	UINT bytes;

	if (!scope || stage >= DX12_STAGE_COUNT || slot >= SHIM_CBV_SLOTS)
		return NULL;
	if (scope->cbs_asked[stage] & 1u << slot)
		return scope->cbs[stage][slot];
	Profiling::Spike::Scope spike(Profiling::Spike::VK_CB_LOOKUP);
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_VK_CB);
	scope->cbs_asked[stage] |= 1u << slot;
	scope->cbs[stage][slot] = NULL;
	Timed timed(TIMED_ANSWERS);

	shader = scope->state.pipeline->layouts[stage];
	if (!shader || slot >= shader->cbs.size() || !shader->cbs[slot].bytes)
		return NULL;
	block = &shader->cbs[slot];
	why = bound_buffer(block, &bound);
	if (why) {
		stats.constants_unbound++;
		note_constants(stage, slot, block, why);
		return NULL;
	}

	// As much as the shader reads, of what the game says is there
	bytes = block->bytes;
	if (bound.range != VK_WHOLE_SIZE && bound.range < bytes)
		bytes = (UINT)bound.range;
	if (!bytes)
		return NULL;

	published = publish_constants(bound.buffer, bound.offset, bytes, 0);
	scope->cbs[stage][slot] = published ? published->object : NULL;
	note_constants(stage, slot, block, published ? NULL : "could not publish the constant buffer");
	return scope->cbs[stage][slot];
}

bool VkScopeReadConstant(int stage, UINT slot, UINT offset, void *data, UINT bytes, bool require_read_only)
{
	const auto *shader = scope ? scope->state.pipeline->layouts[stage] : nullptr;
	if (!shader || slot >= shader->cbs.size())
		return false;
	const auto &block = shader->cbs[slot];
	SetBuffer bound;
	if (block.bytes < bytes || offset > block.bytes - bytes || bound_buffer(&block, &bound) ||
	    bound.range < offset + bytes || bound.offset > UINT64_MAX - (offset + bytes))
		return false;
	AcquireSRWLockShared(&memory_lock);
	const BYTE *mapped = mapped_bytes(bound.buffer, bound.offset + offset, bytes, require_read_only);
	if (mapped)
		memcpy(data, mapped, bytes);
	ReleaseSRWLockShared(&memory_lock);
	return mapped != nullptr;
}

// A storage buffer larger than this is not shown: all of it is read every
// frame a shader of a mod is given it
const VkDeviceSize VIEW_MAX_BYTES = 64 << 20;

// For the report, like note_constants
static void note_view(int stage, UINT slot, const SpirvBinding *view, VkDeviceSize bytes, VkDeviceSize buffer_bytes, const char *why)
{
	static std::unordered_set<std::string> noted;
	static std::unordered_set<UINT64> seen;
	char text[320];

	if (!G->vk_dump_hashes || noted.size() >= 48)
		return;
	if (!seen.insert((((((UINT64)stage * 131 + slot) * 131 + view->set) * 131 + view->binding) * 0x9e3779b97f4a7c15ull + bytes)
			* 0x9e3779b97f4a7c15ull + buffer_bytes + (why ? 1ull << 63 : 0)).second)
		return;
	_snprintf_s(text, _TRUNCATE, "Mods: %cs-t%u is a buffer with a stride of %u, %llu bytes at set %u binding %u, of a buffer of %llu bytes%s%s",
		"vpghdc"[stage], slot, view->stride, bytes, view->set, view->binding, buffer_bytes, why ? ", NOT SHOWN: " : "", why ? why : "");
	if (noted.insert(text).second)
		VkDumpNote("%s\n", text);
}

struct ShownTexture {
	VkImageView view;
	unsigned view_stamp, image_stamp;
	const std::atomic_uint *image_generation;
	GameView *record;
};
static ShownTexture shown_textures[1024];

static ShownTexture* shown_texture_slot(VkImageView view)
{
	return &shown_textures[((UINT64)(uintptr_t)view * 0x9e3779b97f4a7c15ull) >> 54];
}

static bool shown_texture_current(const ShownTexture &memo, VkImageView view)
{
	return memo.view == view && memo.view_stamp == resource_stamp((uintptr_t)view).load(std::memory_order_acquire)
		&& (!memo.image_generation || memo.image_stamp == memo.image_generation->load(std::memory_order_acquire));
}

static GameView* original_texture(VkImageView bound)
{
	if (!bound)
		return nullptr;
	auto *memo = shown_texture_slot(bound);
	if (shown_texture_current(*memo, bound))
		return memo->record;

	AcquireSRWLockExclusive(&image_lock);
	*memo = { bound, resource_stamp((uintptr_t)bound).load(std::memory_order_relaxed) };
	auto view = game_views.find(bound);
	if (view != game_views.end()) {
		auto &record = *view->second;
		memo->image_generation = &resource_stamp((uintptr_t)record.image);
		memo->image_stamp = memo->image_generation->load(std::memory_order_relaxed);
		auto image = game_images.find(record.image);
		if (image != game_images.end() && image->second.get() == record.source) {
			record.source->used_by_format = true;
			record.used = true;
			memo->record = &record;
		}
	}
	ReleaseSRWLockExclusive(&image_lock);
	return memo->record;
}

// With the bridge and image locks held, publish metadata for texture matching.
static void publish_game_texture(GameImage *image)
{
	D3D11_TEXTURE2D_DESC desc = {};
	if (!std::atomic_ref(image->published).load(std::memory_order_relaxed)) {
		desc.Width = max(image->width >> image->level, 1u);
		desc.Height = max(image->height >> image->level, 1u);
		desc.MipLevels = image->mips - image->level;
		desc.ArraySize = image->layers;
		desc.Format = image->format->dxgi;
		desc.SampleDesc.Count = 1;
		desc.BindFlags = image->bind_flags;
		desc.MiscFlags = image->cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;

		if (!image->object) {
			image->object = new ShimTexture2D();
			image->object->r.dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
			image->object->r.foreign = true;
			// Has the engine's record of the object removed along with it
			new ResourceReleaseTracker(image->object);

			image->srv = new ShimShaderResourceView();
			image->srv->v.heap_type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			image->srv->v.resource11 = image->object;
			image->srv->v.resource11->AddRef();
			image->srv->v.resource = &image->object->r;
			image->srv->v.format = desc.Format;
			image->srv->mDesc = {};
			image->srv->mDesc.Format = desc.Format;
			image->srv->mDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			image->srv->mDesc.Texture2D.MipLevels = image->mips;
		}
		image->object->mDesc = desc;
		image->object->r.desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		image->object->r.desc.Width = desc.Width;
		image->object->r.desc.Height = desc.Height;
		image->object->r.desc.DepthOrArraySize = (UINT16)desc.ArraySize;
		image->object->r.desc.MipLevels = (UINT16)desc.MipLevels;
		image->object->r.desc.Format = desc.Format;
		image->object->r.desc.SampleDesc.Count = 1;

		EnterCriticalSectionPretty(&G->mResourcesLock);
		ResourceHandleInfo *handle = &G->mResources[image->object];
		handle->type = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
		handle->hash = image->hash;
		handle->orig_hash = !image->hash && (desc.BindFlags & D3D11_BIND_RENDER_TARGET)
			? CalcTexture2DDescHash(0, &desc) : image->hash;
		handle->data_hash = image->data_hash;
		handle->texture_override_candidates_valid = false;
		handle->desc2D = desc;
		LeaveCriticalSection(&G->mResourcesLock);
		ForgetTextureOverrideMiss(image->object);
	}
	std::atomic_ref(image->published).store(true, std::memory_order_release);
}

static ID3D11ShaderResourceView* shown_texture(GameImage *image)
{
	if (!image)
		return NULL;
	if (std::atomic_ref(image->published).load(std::memory_order_acquire))
		return image->srv;

	AcquireSRWLockExclusive(&image_lock);
	publish_game_texture(image);
	ReleaseSRWLockExclusive(&image_lock);
	return image->srv;
}

static GameImage *game_image(VkImageView bound)
{
	auto *view = original_texture(bound);
	return view ? view->source : nullptr;
}

static ID3D11ShaderResourceView *shown_texture(GameView *view)
{
	if (!view)
		return nullptr;
	auto *image = view->source;
	auto *original = shown_texture(image);
	const auto &desc = view->desc;
	if (!original || (desc.Format == image->format->dxgi && desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D &&
	    !desc.Texture2D.MostDetailedMip && desc.Texture2D.MipLevels == image->mips))
		return original;
	if (!view->srv) {
		view->srv.Attach(new ShimShaderResourceView());
		view->srv->v.heap_type = image->srv->v.heap_type;
		view->srv->v.resource11 = image->object;
		image->object->AddRef();
		view->srv->v.resource = &image->object->r;
		view->srv->v.format = desc.Format;
		view->srv->mDesc = desc;
	}
	return view->srv.Get();
}

static ID3D11ShaderResourceView *shown_texture(VkImageView bound)
{
	return shown_texture(original_texture(bound));
}

static GameImage *scope_attachment(UINT slot, bool depth)
{
	if (!scope || !scope->state.pass.renderPass)
		return nullptr;
	const auto &pass = scope->state.pass;
	auto targets = render_passes.find(pass.renderPass);
	auto framebuffer = framebuffers.find(pass.framebuffer);
	if (targets == render_passes.end() || framebuffer == framebuffers.end())
		return nullptr;
	const auto &layout = targets->second;
	if (depth ? !layout.depth : slot >= layout.colors.size())
		return nullptr;
	const UINT attachment = depth ? layout.depth->attachment : layout.colors[slot].attachment;
	if (attachment >= framebuffer->second.size())
		return nullptr;
	auto *image = game_image(framebuffer->second[attachment]);
	return image && image->layers == 1 && image->mips == 1 && shown_texture(image) ? image : nullptr;
}

ID3D11RenderTargetView *VkScopeRenderTarget(UINT slot)
{
	auto *image = scope_attachment(slot, false);
	if (!image || !(image->bind_flags & D3D11_BIND_RENDER_TARGET))
		return nullptr;
	if (!image->rtv) {
		auto *view = image->rtv = new ShimRenderTargetView();
		view->v.resource11 = image->object;
		image->object->AddRef();
		view->v.resource = &image->object->r;
		view->v.kind = ShimView::RTV;
		view->v.format = image->format->dxgi;
		view->mDesc = {view->v.format, D3D11_RTV_DIMENSION_TEXTURE2D};
	}
	return image->rtv;
}

ID3D11DepthStencilView *VkScopeDepthStencil()
{
	auto *image = scope_attachment(0, true);
	if (!image || !(image->bind_flags & D3D11_BIND_DEPTH_STENCIL))
		return nullptr;
	if (!image->dsv) {
		auto *view = image->dsv = new ShimDepthStencilView();
		view->v.resource11 = image->object;
		image->object->AddRef();
		view->v.resource = &image->object->r;
		view->v.kind = ShimView::DSV;
		view->v.format = image->format->dxgi;
		view->mDesc = {view->v.format, D3D11_DSV_DIMENSION_TEXTURE2D};
	}
	return image->dsv;
}

static VkImageView game_texture_view(const SpirvBinding *slot)
{
	const CmdState *game = &scope->state;
	VkImageView bound = VK_NULL_HANDLE;

	if (slot->set >= MAX_SETS || !game->sets[slot->set])
		return VK_NULL_HANDLE;
	AcquireSRWLockShared(&descriptor_lock);
	bound = bound_image(find_set(game->sets[slot->set]), slot->binding);
	ReleaseSRWLockShared(&descriptor_lock);
	return bound;
}

bool VkDHashBindingMatches(VkDescriptorSet handle, UINT binding, VkImageView view, VkImageLayout *layout)
{
	AcquireSRWLockShared(&descriptor_lock);
	const auto *set = find_set(handle);
	bool matches = bound_image(set, binding) == view && !set->layout->bindings[binding].update_after_bind;
	if (matches)
		*layout = set->images[set->layout->bindings[binding].first_image].layout;
	ReleaseSRWLockShared(&descriptor_lock);
	return matches;
}

bool VkScopeTextureDHash(ID3D11View *view, UINT preferred, bool rehash, TextureHashQuery &query)
{
	if (!scope || !view)
		return false;
	Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
	if (FAILED(view->QueryInterface(IID_PPV_ARGS(&srv))))
		return false;
	auto binding = static_cast<ShimShaderResourceView*>(srv.Get())->dhash_view.lock();
	if (!binding)
		return false;
	auto *shader = scope->state.pipeline->layouts[DX12_STAGE_PS];
	for (UINT slot = 0; shader && slot < shader->views.size() && slot < SCOPE_SRVS; ++slot) {
		const auto &v = shader->views[slot];
		if (scope->srvs[DX12_STAGE_PS][slot] == srv.Get() && v.set < MAX_SETS)
			return VkDHashQuery(binding, scope->cmd, scope->state.sets[v.set], v.binding, preferred, rehash, query);
	}
	return VkDHashQuery(binding, VK_NULL_HANDLE, VK_NULL_HANDLE, 0, preferred, rehash, query);
}

MaterialMaps *VkScopeMaterialMaps(const ShaderBindings &bindings)
{
	if (!scope || G->track_texture_subresources || scope->state.pipeline->layouts[DX12_STAGE_PS] == nullptr ||
	    scope->state.pipeline->layouts[DX12_STAGE_PS]->declared != &bindings)
		return nullptr;
	return &scope->material_maps;
}

DXGI_FORMAT VkScopeOriginalPixelFormat(UINT slot)
{
	if (!scope || slot >= SCOPE_SRVS)
		return DXGI_FORMAT_UNKNOWN;
	if (G->track_texture_subresources) {
		auto *srv = static_cast<ShimShaderResourceView*>(VkScopeShaderResource(DX12_STAGE_PS, slot));
		return srv ? srv->mDesc.Format : DXGI_FORMAT_UNKNOWN;
	}
	const UINT bit = 1u << slot;
	if (scope->original_formats_asked & bit)
		return scope->original_formats[slot];

	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	GameView *original = nullptr;
	if (scope->srvs_asked[DX12_STAGE_PS] & bit) {
		auto view = static_cast<ShimShaderResourceView*>(scope->srvs[DX12_STAGE_PS][slot]);
		if (view)
			format = view->mDesc.Format;
	} else {
		Profiling::Spike::Scope spike(Profiling::Spike::VK_SRV_LOOKUP);
		Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_VK_SRV);
		Timed timed(TIMED_ANSWERS);
		const ShaderLayout *shader = scope->state.pipeline->layouts[DX12_STAGE_PS];
		if (shader && slot < shader->views.size()) {
			const SpirvBinding &view = shader->views[slot];
			if (view.kind == SPIRV_TEXTURE || view.kind == SPIRV_TEXTURE_SAMPLER) {
				original = original_texture(game_texture_view(&view));
				if (original)
					format = original->desc.Format;
			}
		}
	}
	scope->original_views[slot] = original;
	scope->original_formats[slot] = format;
	scope->original_formats_asked |= bit;
	return format;
}

void VkScopePrefetchShaderResources(int stage, UINT slots, bool formats_only)
{
	if (!scope || stage != DX12_STAGE_PS)
		return;
	if (formats_only)
		slots &= ~scope->original_formats_asked;
	slots &= ~scope->srvs_asked[stage];
	if (!slots || !(slots & (slots - 1)))
		return;
	const ShaderLayout *shader = scope->state.pipeline->layouts[stage];
	if (!shader)
		return;
	unsigned long slot, set;
	UINT textures = 0, sets = 0;
	for (UINT pending = shader->texture_sets; _BitScanForward(&set, pending); pending &= pending - 1) {
		const UINT mask = shader->textures_by_set[set] & slots;
		if (mask && scope->state.sets[set]) {
			textures |= mask;
			sets |= 1u << set;
		}
	}
	if (!textures || !(textures & (textures - 1)))
		return;
	Profiling::Spike::Scope spike(Profiling::Spike::VK_SRV_LOOKUP);
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_VK_SRV);
	Timed timed(TIMED_ANSWERS);
	VkImageView images[SCOPE_SRVS] = {};

	const bool track_views = G->track_texture_subresources;
	const UINT known = track_views ? 0 : textures & scope->original_formats_asked;
	if (textures != known) {
		AcquireSRWLockShared(&descriptor_lock);
		for (; _BitScanForward(&set, sets); sets &= sets - 1) {
			UINT pending = shader->textures_by_set[set] & textures & ~known;
			if (!pending)
				continue;
			const auto *bound = find_set(scope->state.sets[set]);
			for (; _BitScanForward(&slot, pending); pending &= pending - 1)
				images[slot] = bound_image(bound, shader->views[slot].binding);
		}
		ReleaseSRWLockShared(&descriptor_lock);
	}

	if (formats_only) {
		for (UINT pending = textures; _BitScanForward(&slot, pending); pending &= pending - 1) {
			auto *view = original_texture(images[slot]);
			scope->original_views[slot] = view;
			scope->original_formats[slot] = view ? view->desc.Format : DXGI_FORMAT_UNKNOWN;
		}
		scope->original_formats_asked |= textures;
		return;
	}
	UINT published = 0;
	for (UINT pending = textures; _BitScanForward(&slot, pending); pending &= pending - 1) {
		scope->srvs[stage][slot] = (known & (1u << slot))
			? shown_texture(scope->original_views[slot]) : shown_texture(images[slot]);
		if (scope->srvs[stage][slot])
			published |= 1u << slot;
	}
	if (track_views && published)
		VkDHashPublishViews(published, images, scope->srvs[stage]);
	else
		stats.textures_shown += std::popcount(published);
	scope->srvs_asked[stage] |= textures;
}

ID3D11ShaderResourceView* VkScopeShaderResource(int stage, UINT slot)
{
	PublishedConstants *published = NULL;
	const ShaderLayout *shader;
	const SpirvBinding *view;
	VkDeviceSize bytes = 0, buffer_bytes = 0;
	const char *why;
	SetBuffer bound;

	if (!scope || stage >= DX12_STAGE_CS || slot >= SCOPE_SRVS)
		return NULL;
	if (scope->srvs_asked[stage] & 1u << slot)
		return scope->srvs[stage][slot];
	Profiling::Spike::Scope spike(Profiling::Spike::VK_SRV_LOOKUP);
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_VK_SRV);
	scope->srvs_asked[stage] |= 1u << slot;
	scope->srvs[stage][slot] = NULL;
	Timed timed(TIMED_ANSWERS);

	shader = scope->state.pipeline->layouts[stage];
	if (!shader || slot >= shader->views.size())
		return NULL;
	view = &shader->views[slot];
	// Of the pixel shader, the textures by their hashes. Of the stages
	// before it, a storage buffer, which is where one is what moves a mesh.
	if (stage == DX12_STAGE_PS) {
		if (view->kind == SPIRV_TEXTURE || view->kind == SPIRV_TEXTURE_SAMPLER) {
			if (G->track_texture_subresources) {
				VkImageView native = game_texture_view(view);
				auto &srv = scope->srvs[stage][slot];
				srv = shown_texture(native);
				if (srv)
					VkDHashPublishViews(1, &native, &srv);
				return scope->srvs[stage][slot];
			}
			scope->srvs[stage][slot] = (scope->original_formats_asked & (1u << slot))
				? shown_texture(scope->original_views[slot]) : shown_texture(game_texture_view(view));
			stats.textures_shown += !!scope->srvs[stage][slot];
		}
		return scope->srvs[stage][slot];
	}
	if (view->kind != SPIRV_SSBO || !view->stride)
		return NULL;

	why = bound_buffer(view, &bound);
	if (!why) {
		AcquireSRWLockShared(&memory_lock);
		auto info = buffers.find(bound.buffer);
		if (info != buffers.end())
			buffer_bytes = info->second.size;
		ReleaseSRWLockShared(&memory_lock);

		bytes = bound.range;
		if (bytes == VK_WHOLE_SIZE)
			bytes = buffer_bytes > bound.offset ? buffer_bytes - bound.offset : 0;
		bytes -= bytes % view->stride;
		if (!bytes)
			why = "the size of the buffer is not known";
		else if (bytes > VIEW_MAX_BYTES)
			why = "it is larger than what is read for a mod";
		else if (!(published = publish_constants(bound.buffer, bound.offset, (UINT)bytes, view->stride)))
			why = "the game does not have the memory of the buffer mapped";
	}
	note_view(stage, slot, view, bytes, buffer_bytes, why);

	if (!published) {
		stats.views_missing++;
		scope->srv_missing = true;
		return NULL;
	}
	stats.views_shown++;
	scope->srvs[stage][slot] = published->srv;
	return published->srv;
}

static D3D_SRV_DIMENSION view_dimension(const SpirvBinding *view)
{
	if (view->kind == SPIRV_SSBO || view->kind == SPIRV_TEXEL_BUFFER)
		return D3D_SRV_DIMENSION_BUFFER;
	// The Dim of the image type
	switch (view->dim) {
		case 0: return view->arrayed ? D3D_SRV_DIMENSION_TEXTURE1DARRAY : D3D_SRV_DIMENSION_TEXTURE1D;
		case 1: return view->arrayed ? D3D_SRV_DIMENSION_TEXTURE2DARRAY : D3D_SRV_DIMENSION_TEXTURE2D;
		case 2: return D3D_SRV_DIMENSION_TEXTURE3D;
		case 3: return view->arrayed ? D3D_SRV_DIMENSION_TEXTURECUBEARRAY : D3D_SRV_DIMENSION_TEXTURECUBE;
	}
	return D3D_SRV_DIMENSION_UNKNOWN;
}

const ShaderBindings* VkScopeShaderBindings(int stage)
{
	ShaderLayout *shader = scope && stage < DX12_STAGE_COUNT ? scope->state.pipeline->layouts[stage] : NULL;
	ShaderBindings *declared;
	size_t i;

	if (!shader || shader->declared)
		return shader ? shader->declared : NULL;

	declared = new ShaderBindings();
	for (i = 0; i < shader->cbs.size() && i < declared->constant_buffers.size(); i++) {
		declared->constant_buffers[i].type = shader->cbs[i].dynamic
			? ShaderConstantBufferType::DYNAMIC_INDEXED : ShaderConstantBufferType::IMMEDIATE_INDEXED;
		// In vectors of four, as a D3D11 shader declares it
		const auto &block = shader->cbs[i];
		const auto bytes = stage == DX12_STAGE_PS && block.used && block.used <= block.bytes ? block.used : block.bytes;
		declared->constant_buffers[i].size = (bytes + 15) / 16;
		declared->constant_buffers[i].set = block.set;
		declared->constant_buffer_slots.include((uint32_t)i);
	}
	for (i = 0; i < shader->views.size() && i < declared->resources.size(); i++) {
		const SpirvBinding *view = &shader->views[i];

		declared->resources[i].type = view->kind == SPIRV_SSBO ? ShaderResourceType::STRUCTURED : ShaderResourceType::TYPED;
		declared->resources[i].dimension = view_dimension(view);
		declared->resources[i].stride = view->kind == SPIRV_SSBO ? view->stride : 0;
		declared->resources[i].set = view->set;
		declared->resource_slots.include((uint32_t)i);
	}
	declared->target_count = shader->target_count;
	declared->sampled = shader->sampled;
	declared->index_texture_ranges();
	declared->samples = shader->samples;
	declared->discard_count = shader->discard_count;
	shader->declared = declared;
	return declared;
}

static void mod_draw_failed(const char *why)
{
	static std::unordered_set<std::string> reported;

	scope->mod_draws_failed++;
	stats.mod_draws_failed++;
	if (reported.insert(why).second)
		VkDumpNote("*** Mods: a draw of a mod could not be made: %s.\n", why);
}

static void bind_vbs(const ModDrawBatch *draw)
{
	const CmdState &game = scope->state;
	UINT changed = 0;
	UINT slots = scope->vbs_changed | (draw ? draw->vbs_set : 0);
	unsigned long slot;

	while (_BitScanForward(&slot, slots)) {
		const UINT bit = 1u << slot;
		const bool replaced = draw && (draw->vbs_set & bit);
		const VkBuffer buffer = replaced ? draw->vbs[slot] : game.vbs[slot];
		const VkDeviceSize offset = replaced ? draw->vb_offsets[slot] : game.vb_offsets[slot];

		slots &= slots - 1;
		// A null buffer the game bound needs its nullDescriptor feature,
		// which it then has
		if ((!buffer && !(game.vbs_bound & bit)) || (scope->vbs[slot] == buffer && scope->vb_offsets[slot] == offset))
			continue;
		scope->vbs[slot] = buffer;
		scope->vb_offsets[slot] = offset;
		changed |= bit;
	}
	scope->vbs_changed |= changed;

	while (_BitScanForward(&slot, changed)) {
		UINT end = slot + 1;
		while (end < MAX_VBS && (changed & (1u << end)))
			end++;
		api.CmdBindVertexBuffers(scope->cmd, slot, end - slot, scope->vbs + slot, scope->vb_offsets + slot);
		changed &= ~(((1u << (end - slot)) - 1u) << slot);
	}
}

static void bind_ib(VkBuffer buffer, VkDeviceSize offset, VkIndexType type)
{
	if (scope->bound_ib == buffer && scope->bound_ib_offset == offset && scope->bound_index_type == type)
		return;
	api.CmdBindIndexBuffer(scope->cmd, buffer, offset, type);
	scope->bound_ib = buffer;
	scope->bound_ib_offset = offset;
	scope->bound_index_type = type;
	scope->ib_changed = true;
}

static void bind_pipeline(VkPipeline pipeline)
{
	if (scope->bound_pipeline == pipeline)
		return;
	api.CmdBindPipeline(scope->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
	scope->bound_pipeline = pipeline;
}

static void bind_set(UINT slot, VkDescriptorSet set, const uint32_t *dynamic)
{
	const CmdState *game = &scope->state;
	size_t dynamic_bytes = game->dynamic_count[slot] * sizeof(uint32_t);

	if (scope->sets[slot] == set && !memcmp(scope->dynamic[slot], dynamic, dynamic_bytes))
		return;
	api.CmdBindDescriptorSets(scope->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, game->layouts[slot], slot, 1, &set,
		game->dynamic_count[slot], dynamic);
	scope->sets[slot] = set;
	memcpy(scope->dynamic[slot], dynamic, dynamic_bytes);
	scope->sets_changed |= 1u << slot;
}

// The game's bindings, where the draws of mods left others
static void restore_bindings()
{
	const CmdState *game = &scope->state;
	unsigned long slot;
	UINT sets;

	bind_vbs(NULL);
	if (scope->ib_changed && game->ib)
		bind_ib(game->ib, game->ib_offset, game->index_type);
	for (sets = scope->sets_changed; _BitScanForward(&slot, sets); sets &= sets - 1)
		bind_set(slot, game->sets[slot], game->dynamic[slot]);
	bind_pipeline(game->pipeline->handle);
}

// For the report: what the first few draws of mods with other vertex bindings
// than those before found bound, and what became of each binding
static void note_mod_bindings(const ModDrawBatch *draw, Mirror *const *replaced)
{
	static std::unordered_set<std::string> noted;
	const CmdState *game = &scope->state;
	const Pipeline *pipeline = game->pipeline;
	static std::unordered_set<UINT64> seen;
	char text[1024] = "", part[128];
	UINT64 strides = pipeline->vbs;
	std::string key;
	UINT slot;

	if (noted.size() >= 16)
		return;
	for (slot = 0; slot < MAX_VBS; slot++)
		strides = strides * 0x9e3779b97f4a7c15ull + ((pipeline->vbs & 1u << slot) ? pipeline->vb_strides[slot] : 0);
	if (!seen.insert(strides).second)
		return;

	for (slot = 0; slot < MAX_VBS; slot++) {
		if (!(pipeline->vbs & 1u << slot))
			continue;
		_snprintf_s(part, _TRUNCATE, " %u: stride %u,", slot, pipeline->vb_strides[slot]);
		key += part;
		_snprintf_s(part, _TRUNCATE, " %u: stride %u, the game's %p+%llu, %s;", slot, pipeline->vb_strides[slot],
			(void*)game->vbs[slot], game->vb_offsets[slot],
			replaced[slot] ? "the mod's" : (draw->vbs_set & 1u << slot) ? "follows the mod's" : "left");
		strncat_s(text, part, _TRUNCATE);
	}
	if (noted.insert(key).second)
		VkDumpNote("Mods: a draw of a mod with the vertex bindings%s\n", text);
}

static bool uses_blend_constants(const VkPipelineColorBlendAttachmentState &state)
{
	if (!state.blendEnable)
		return false;
	for (auto factor : {state.srcColorBlendFactor, state.dstColorBlendFactor, state.srcAlphaBlendFactor, state.dstAlphaBlendFactor})
		if (factor >= VK_BLEND_FACTOR_CONSTANT_COLOR && factor <= VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA)
			return true;
	return false;
}

static const char *prepare_blend(const ShimState &mod, BlendOverride &blend, std::array<float, 4> &constants)
{
	const auto &game = scope->state;
	AcquireSRWLockShared(&registry_lock);
	auto recipe = game.pipeline->recipe;
	ReleaseSRWLockShared(&registry_lock);
	if (!recipe)
		return "pipeline description unavailable";
	if (recipe->dynamic_blend_state)
		return "dynamic blend or sample state";
	if (!recipe->targets)
		return "color attachment formats unavailable";
	const auto *colors = recipe->info.pColorBlendState;
	const auto *samples = recipe->info.pMultisampleState;
	auto &targets = *recipe->targets;
	if (!colors || colors->pNext || !colors->pAttachments || colors->attachmentCount != targets.count)
		return "unsupported color blend state";
	if (!samples || samples->rasterizationSamples > VK_SAMPLE_COUNT_32_BIT)
		return "unsupported multisample state";

	const auto &state = *static_cast<const ShimBlendState*>(mod.blend);
	const auto &desc = state.mDesc;
	blend.sample_mask = state.mInheritSamples ? (samples->pSampleMask ? *samples->pSampleMask : ~0u) : mod.sample_mask;
	blend.coverage = state.mInherit.AlphaToCoverageEnable ? samples->alphaToCoverageEnable : desc.AlphaToCoverageEnable;
	blend.logic_op = colors->logicOpEnable && state.mInherit.RenderTarget[0].BlendEnable;
	bool game_uses_constants = false;
	for (UINT i = 0; i < colors->attachmentCount; ++i) {
		const auto &original = colors->pAttachments[i];
		const auto &mask = state.mInherit.RenderTarget[i];
		auto &dst = blend.attachments[i];
		dst = VkShimBlendAttachment(desc.RenderTarget[desc.IndependentBlendEnable ? i : 0]);
		if (mask.BlendEnable)
			dst.blendEnable = original.blendEnable;
		if (mask.RenderTargetWriteMask)
			dst.colorWriteMask = original.colorWriteMask;
		if (original.blendEnable && mask.BlendOp) {
			dst.srcColorBlendFactor = original.srcColorBlendFactor;
			dst.dstColorBlendFactor = original.dstColorBlendFactor;
			dst.colorBlendOp = original.colorBlendOp;
		}
		if (original.blendEnable && mask.BlendOpAlpha) {
			dst.srcAlphaBlendFactor = original.srcAlphaBlendFactor;
			dst.dstAlphaBlendFactor = original.dstAlphaBlendFactor;
			dst.alphaBlendOp = original.alphaBlendOp;
		}
		if (i && !independent_blend && memcmp(&dst, &blend.attachments[0], sizeof(dst)))
			return "independent blending disabled";
		if (targets.formats[i] == VK_FORMAT_UNDEFINED)
			continue;
		if (colors->logicOpEnable && blend.logic_op != !!mask.BlendEnable)
			return "mixed logic and blend operations";
		game_uses_constants |= uses_blend_constants(original);
		if (!dst.blendEnable)
			continue;
		const UINT bit = 1u << i;
		if (!(targets.checked & bit)) {
			VkFormatProperties properties;
			api.GetPhysicalDeviceFormatProperties(mods_physical_device, targets.formats[i], &properties);
			if (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)
				targets.supported |= bit;
			targets.checked |= bit;
		}
		if (!(targets.supported & bit))
			return "format does not support blending";
		for (auto factor : {dst.srcColorBlendFactor, dst.dstColorBlendFactor, dst.srcAlphaBlendFactor, dst.dstAlphaBlendFactor})
			if (factor >= VK_BLEND_FACTOR_SRC1_COLOR)
				return "dual-source blending";
		blend.constants |= uses_blend_constants(dst);
	}
	if (blend.constants) {
		const float *original = colors->blendConstants;
		if (recipe->dynamic_blend_constants) {
			if (game.blend_constants_unknown || (game_uses_constants && !game.blend_constants))
				return "game blend constants unavailable";
			original = game.blend_constants ? game.blend_constants->data() : nullptr;
		}
		for (UINT i = 0; i < constants.size(); ++i)
			constants[i] = original && (state.mInheritFactors & (1u << i)) ? original[i] : mod.blend_factor[i];
	}
	return nullptr;
}

static bool bind_for_mod(const ShimState *mod, ModDrawBatch *draw)
{
	const CmdState *game = &scope->state;
	const Pipeline *pipeline = game->pipeline;
	const ShimInputLayout *layout = NULL;
	Mirror *replaced[MAX_VBS] = {};
	UINT64 vertices = UINT64_MAX;
	UINT strides[MAX_VBS];
	VkDeviceSize size;
	Mirror *mirror;
	UINT replaced_slots = 0;
	unsigned long slot;

	memcpy(strides, pipeline->vb_strides, sizeof(strides));
	if (mod->input_layout && scope->game_layout && mod->input_layout != scope->game_layout)
		layout = static_cast<const ShimInputLayout*>(mod->input_layout);

	if (!mods_device || *(void**)scope->cmd != mods_device_key) {
		mod_draw_failed("the command buffer is of another device than the one the buffers of the mods are on");
		return false;
	}

	for (slot = 0; mod->vbs_set && slot < MAX_VBS; slot++) {
		ShimBuffer *vb = static_cast<ShimBuffer*>(mod->vbs[slot]);

		if (!vb)
			continue;
		if (!pipeline->vbs_known) {
			mod_draw_failed("the vertex bindings of the game's pipeline are not known");
			return false;
		}
		// Nothing reads it
		if (!(pipeline->vbs & 1u << slot))
			continue;
		strides[slot] = mod->vb_strides[slot];
		if (mod->vb_offsets[slot] >= vb->mDesc.ByteWidth || !(replaced[slot] = mirror_of(vb))) {
			mod_draw_failed("the contents of a vertex buffer are not known to the CPU, or no Vulkan buffer could be made of them");
			return false;
		}
		replaced_slots |= 1u << slot;
		if (mod->vb_strides[slot] && !(pipeline->vbs_per_instance & 1u << slot))
			vertices = min(vertices, (replaced[slot]->size - mod->vb_offsets[slot]) / mod->vb_strides[slot]);
	}

	// What the game has bound to more than one binding is one stream to the
	// mod: the others follow. What is left of the game's is read as far as
	// the mod's vertices go, which has to be within the buffer.
	for (UINT slots = pipeline->vbs & ~replaced_slots; _BitScanForward(&slot, slots); slots &= slots - 1) {
		unsigned long other = MAX_VBS;

		if (!game->vbs[slot])
			continue;
		for (UINT candidates = replaced_slots; candidates; candidates &= candidates - 1) {
			_BitScanForward(&other, candidates);
			if (game->vbs[other] == game->vbs[slot]
			    && game->vb_offsets[other] == game->vb_offsets[slot]
			    && pipeline->vb_strides[other] == pipeline->vb_strides[slot])
				break;
			other = MAX_VBS;
		}
		if (other < MAX_VBS) {
			draw->vbs_set |= 1u << slot;
			draw->vbs[slot] = replaced[other]->buffer;
			draw->vb_offsets[slot] = replaced[other]->offset + mod->vb_offsets[other];
			strides[slot] = strides[other];
			continue;
		}
		if (vertices == UINT64_MAX || !pipeline->vb_strides[slot] || (pipeline->vbs_per_instance & 1u << slot))
			continue;

		AcquireSRWLockShared(&memory_lock);
		auto info = buffers.find(game->vbs[slot]);
		size = info != buffers.end() ? info->second.size : 0;
		ReleaseSRWLockShared(&memory_lock);
		if (game->vb_offsets[slot] + vertices * pipeline->vb_strides[slot] > size) {
			mod_draw_failed("a vertex buffer of the game the mod leaves in place is too small for the vertices of the mod");
			return false;
		}
	}
	for (UINT slots = replaced_slots; _BitScanForward(&slot, slots); slots &= slots - 1) {
		draw->vbs_set |= 1u << slot;
		draw->vbs[slot] = replaced[slot]->buffer;
		draw->vb_offsets[slot] = replaced[slot]->offset + mod->vb_offsets[slot];
	}
	draw->input_layout = layout;
	memcpy(draw->strides, strides, sizeof(strides));
	if (mod->blend) {
		BlendOverride blend;
		const char *failure = prepare_blend(*mod, blend, draw->blend_constants);
		if (!failure) {
			auto variant = pipeline_variant(game->pipeline, layout, strides, &blend);
			if (variant.pipeline) {
				draw->pipeline = variant.pipeline;
				draw->blend = std::move(variant.blend);
			} else
				failure = "pipeline creation failed";
		}
		if (failure) {
			static std::unordered_set<std::string_view> reported;
			if (reported.emplace(failure).second)
				VkDumpNote("*** Mods: blend override unavailable for pipeline %p: %s, using the game's blend state\n", pipeline->handle, failure);
		}
	}
	if (!draw->pipeline && (layout || memcmp(strides, pipeline->vb_strides, sizeof(strides)))) {
		draw->pipeline = pipeline_variant(game->pipeline, layout, strides, nullptr).pipeline;
		if (!draw->pipeline) {
			mod_draw_failed("the vertex buffers have other strides or another layout than the game's pipeline reads, "
				"and no pipeline could be made of the game's that reads them");
			return false;
		}
	}
	if (G->vk_dump_hashes)
		note_mod_bindings(draw, replaced);

	if (!draw->indexed || !mod->ib)
		return true;
	draw->ib_set = true;

	if (scope->ib && mod->ib == scope->ib->object) {
		// The game's own, set again by the mod
		draw->ib = game->ib;
		draw->ib_offset = game->ib_offset + mod->ib_offset;
		draw->index_type = game->index_type;
		return true;
	}
	if (mod->ib_format != DXGI_FORMAT_R16_UINT && mod->ib_format != DXGI_FORMAT_R32_UINT) {
		mod_draw_failed("the index buffer has a format that is neither R16_UINT nor R32_UINT");
		return false;
	}
	mirror = mirror_of(static_cast<ShimBuffer*>(mod->ib));
	if (!mirror || mod->ib_offset >= mirror->size) {
		mod_draw_failed("the contents of the index buffer are not known to the CPU, or no Vulkan buffer could be made of them");
		return false;
	}
	draw->ib = mirror->buffer;
	draw->ib_offset = mirror->offset + mod->ib_offset;
	draw->ib_bytes = mirror->size - mod->ib_offset;
	draw->index_type = mod->ib_format == DXGI_FORMAT_R16_UINT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
	return true;
}

static void limit_indices(ModDraw &draw, const ModDrawBatch &batch)
{
	// D3D11 reads an index past the end as 0, Vulkan leaves it to the GPU to
	// read what is there, if anything. In a triangle list those zeros only
	// make triangles without area, so drawing the indices there are is what
	// D3D11 shows. Mods exported with a larger count than their buffer holds
	// rely on that.
	const auto indices = batch.ib_bytes / (batch.index_type == VK_INDEX_TYPE_UINT16 ? 2 : 4);
	if ((UINT64)draw.start + draw.count > indices) {
		static bool noted;

		draw.count = draw.start < indices ? (UINT)(indices - draw.start) : 0;
		if (G->vk_dump_hashes && !noted) {
			noted = true;
			VkDumpNote("Mods: a draw of a mod reads indices past the end of its index buffer; it is drawn as far as there are indices\n");
		}
	}
}

static bool record_mod_draws()
{
	if (scope->mod_draws_failed || mod_draws.empty())
		return false;

	Profiling::Spike::Scope spike(Profiling::Spike::VK_RECORD_DRAWS);
	const CmdState *game = &scope->state;
	Timed timed(TIMED_RECORDING);
	unsigned long slot;

	size_t first = 0;
	bool restore_constants = false;
	for (const ModDrawBatch &batch : mod_batches) {
		bind_pipeline(batch.pipeline ? batch.pipeline : game->pipeline->handle);
		if (batch.blend && batch.blend->constants) {
			api.CmdSetBlendConstants(scope->cmd, batch.blend_constants.data());
			restore_constants = game->blend_constants.has_value();
		} else if (restore_constants) {
			api.CmdSetBlendConstants(scope->cmd, game->blend_constants->data());
			restore_constants = false;
		}
		bind_vbs(&batch);
		if (batch.ib_set)
			bind_ib(batch.ib, batch.ib_offset, batch.index_type);
		else if (batch.indexed)
			bind_ib(game->ib, game->ib_offset, game->index_type);
		for (UINT sets = batch.sets_set | scope->sets_changed; _BitScanForward(&slot, sets); sets &= sets - 1) {
			if (batch.sets_set & 1u << slot)
				bind_set(slot, batch.sets[slot], batch.dynamic[slot]);
			else
				bind_set(slot, game->sets[slot], game->dynamic[slot]);
		}
		// After those: binding one of the game's with the game's layout
		// takes it away again
		if (batch.patch_set) {
			api.CmdBindDescriptorSets(scope->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, batch.patch_layout, batch.patch_slot, 1,
				&batch.patch_set, batch.patch_dynamic, &batch.patch_offset);
		}

		const size_t end = first + batch.draw_count;
		for (size_t i = first; i < end; ++i) {
			const auto &draw = mod_draws[i];
			if (batch.load_pass) {
				// A framebuffer-local dependency cannot order arbitrary buffer addresses across pixels.
				api.CmdEndRenderPass(scope->cmd);
				VkMemoryBarrier barrier = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
				barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
				barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
				api.CmdPipelineBarrier(scope->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
					0, 1, &barrier, 0, nullptr, 0, nullptr);
				auto begin = game->pass;
				begin.renderPass = batch.load_pass;
				api.CmdBeginRenderPass(scope->cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
			}
			if (set_checkpoint) {
				Checkpoint *point = checkpoint(scope->cmd, "a draw of a mod");

				point->game_count = scope->count;
				point->game_first = scope->first;
				point->game_base_vertex = scope->vertex_offset;
				point->draw = (UINT)i;
				point->draws = (UINT)mod_draws.size();
				point->count = draw.count;
				point->start = draw.start;
				point->instances = draw.instances;
				point->base_vertex = draw.base_vertex;
				if (batch.indexed) {
					point->ib = batch.ib_set ? batch.ib : game->ib;
					point->ib_offset = batch.ib_set ? batch.ib_offset : game->ib_offset;
					point->ib_bytes = batch.ib_set ? batch.ib_bytes : 0;
					point->index_bits = (batch.ib_set ? batch.index_type : game->index_type) == VK_INDEX_TYPE_UINT16 ? 16 : 32;
				}
				point->vb0 = batch.vbs_set & 1 ? batch.vbs[0] : game->vbs[0];
				point->vb0_offset = batch.vbs_set & 1 ? batch.vb_offsets[0] : game->vb_offsets[0];
				set_checkpoint(scope->cmd, point);
			}
			if (RenderTrace::enabled()) {
				for (auto stage : {DX12_STAGE_VS, DX12_STAGE_PS}) {
					UINT64 source = game->pipeline->shaders[stage];
					const auto &required = batch.required[stage].words;
					const auto &bound = batch.supplied[stage].words;
					RenderTrace::draw(shader_recovery->frame.load(), {source, batch.effective[stage] ? batch.effective[stage] : source,
						UINT64(scope->bound_pipeline), UINT64(batch.patch_layout ? batch.patch_layout : game->pipeline->pipeline_layout),
						{required[0], required[1]}, {batch.effective[stage] ? bound[0] : 0, batch.effective[stage] ? bound[1] : 0}, batch.fallback, unsigned(stage)});
				}
			}
			if (batch.indexed)
				api.CmdDrawIndexed(scope->cmd, draw.count, draw.instances, draw.start, draw.base_vertex, draw.start_instance);
			else
				api.CmdDraw(scope->cmd, draw.count, draw.instances, draw.start, draw.start_instance);
			if (G->analyse_frame) {
				FrameCapture::Begin("Vulkan", scope->cmd, draw.call_info(batch.indexed), game->pipeline->shaders, true, game->pipeline->entries);
				pass_graphics(*game, true);
			}
		}
		first = end;
	}
	restore_bindings();
	if (restore_constants)
		api.CmdSetBlendConstants(scope->cmd, game->blend_constants->data());
	return true;
}

// The shaders are the game's: a mod with one of its own for the draw needs a
// pipeline with it, which there is none of
static bool mod_draw_possible(const ShimState *mod)
{
	int stage;

	for (stage = 0; stage < DX12_STAGE_COUNT; stage++) {
		if (stage != DX12_STAGE_CS && (mod->stages[stage].shader || mod->stages[stage].shader_unbound)) {
			mod_draw_failed("the mod draws with a shader of its own");
			return false;
		}
	}
	return true;
}

const UINT MAX_REPLACED = 32;

// A buffer of a mod where a shader of the game reads one, or a texture of a
// mod where it samples one
struct Replaced {
	const SpirvBinding *slot;
	ModBuffer buffer;
	VkImageView view;
};

// For the report: what the game has at a view of a pixel shader
static void describe_game_view(const SpirvBinding *slot, VkImageView bound, char *text, size_t size)
{
	if (slot->kind != SPIRV_TEXTURE) {
		_snprintf_s(text, size, _TRUNCATE, "buffer");
		return;
	}
	_snprintf_s(text, size, _TRUNCATE, "s%ub%u dim %u ?", slot->set, slot->binding, slot->dim);
	if (!bound)
		return;
	AcquireSRWLockShared(&image_lock);
	auto image_view = game_views.find(bound);
	auto found = image_view != game_views.end() ? game_images.find(image_view->second->image) : game_images.end();
	// An image without a hash by its handle, which the notes of its uploads
	// name, and a hash not of the top level by the level it is of
	if (found != game_images.end() && !found->second->hashed) {
		_snprintf_s(text, size, _TRUNCATE, "s%ub%u %d/%u/none@%p", slot->set, slot->binding,
			found->second->format ? found->second->format->dxgi : 0, found->second->width, found->first);
	} else if (found != game_images.end()) {
		_snprintf_s(text, size, _TRUNCATE, found->second->level ? "s%ub%u %d/%u/%08x:L%u" : "s%ub%u %d/%u/%08x",
			slot->set, slot->binding, found->second->format ? found->second->format->dxgi : 0, found->second->width,
			found->second->hash, found->second->level);
	}
	ReleaseSRWLockShared(&image_lock);
}

// For the report: what the game has at the textures of a pixel shader where a
// mod sets one, again each time that has changed
static void note_game_views(const ShaderLayout *shader)
{
	static std::unordered_set<UINT64> listed;
	static std::pair<UINT64, std::vector<VkImageView>> bindings;
	static std::set<decltype(bindings)> seen;
	static LONG seen_epoch;
	const CmdState *game = &scope->state;
	char there[96], all[900] = "";
	UINT64 key = game->pipeline->shaders[DX12_STAGE_PS];
	UINT v;

	if (listed.size() >= 1000)
		return;
	bindings.first = key;
	auto &views = bindings.second;
	views.resize(shader->views.size());
	const DescriptorSet *sets[MAX_SETS] = {};
	AcquireSRWLockShared(&descriptor_lock);
	for (UINT set = 0; set < MAX_SETS; set++)
		if (game->sets[set])
			sets[set] = find_set(game->sets[set]);
	for (v = 0; v < views.size(); v++) {
		const auto &slot = shader->views[v];
		views[v] = slot.kind == SPIRV_TEXTURE && slot.set < MAX_SETS
			? bound_image(sets[slot.set], slot.binding) : VK_NULL_HANDLE;
	}
	ReleaseSRWLockShared(&descriptor_lock);

	// A view can acquire a hash or be reused for another image without its handle changing.
	const LONG epoch = image_epoch;
	if (seen_epoch != epoch || seen.size() >= 1000) {
		seen.clear();
		seen_epoch = epoch;
	}
	if (!(epoch & 1) && !seen.insert(bindings).second)
		return;

	for (v = 0; v < shader->views.size(); v++) {
		if (shader->views[v].kind != SPIRV_TEXTURE)
			continue;
		describe_game_view(&shader->views[v], views[v], there, sizeof(there));
		if (!strchr(there, '/'))
			continue;
		_snprintf_s(all + strlen(all), sizeof(all) - strlen(all), _TRUNCATE, " t%u:%s", v, there);
	}
	for (const char *c = all; *c; c++)
		key = (key ^ (BYTE)*c) * 0x100000001b3ull;
	if (listed.insert(key).second)
		VkDumpNote("Mods: textures of %016llx where a mod sets one (frame %u):%s\n", game->pipeline->shaders[DX12_STAGE_PS], mods_frame, all);
}

static bool patch_texture_register(int stage, UINT i);

// For the report: what a mod set a texture in place of, the first time for
// each register of each pixel shader of the game and each kind of texture
static void note_mod_texture(UINT i, const ShaderLayout *shader, const ShimView *view, bool set)
{
	static std::unordered_set<UINT64> noted, listed;
	const CmdState *game = &scope->state;
	UINT64 hash = game->pipeline->shaders[DX12_STAGE_PS];
	UINT64 width = view ? view->resource->desc.Width : 0;
	int format = view ? view->resource->desc.Format : 0;
	char there[96], all[900] = "";
	UINT v;

	if (noted.size() >= 600 || !noted.insert(((hash * 131 + i) * 131 + width) * 131 + format).second)
		return;

	if (listed.size() < 80 && listed.insert(hash).second) {
		for (v = 0; v < shader->views.size(); v++) {
			const auto &slot = shader->views[v];
			describe_game_view(&slot, slot.kind == SPIRV_TEXTURE ? game_texture_view(&slot) : VK_NULL_HANDLE, there, sizeof(there));
			_snprintf_s(all + strlen(all), sizeof(all) - strlen(all), _TRUNCATE, " t%u:%s", v, there);
		}
		VkDumpNote("Mods: views of %016llx (vs %016llx):%s\n", hash, game->pipeline->shaders[DX12_STAGE_VS], all);
	}
	VkDumpNote("Mods: ps-t%u of %016llx: the mod's is %d/%llu, %s\n", i, hash, format, width,
		i >= shader->views.size() ? (patch_texture_register(DX12_STAGE_PS, i) ? "for the shader patched by ShaderRegex" : "nothing reads it")
		: set ? "set" : "not set");
}

// What the mod has set for the stages before the pixel shader goes with its
// mesh: the bones of a skeleton it put together itself, say, which its
// vertices name by their place in that. Drawn with the game's instead, such a
// mesh is anywhere, and vertices that are not numbers stay in what the game
// keeps from frame to frame. A texture that is missing only looks wrong.
static bool collect_replaced(const ShimState *mod, Replaced *replaced, UINT *count, UINT draws)
{
	const ID3D11ShaderResourceView *ini_params = dx12_shim->hacker_device->mIniResourceView;
	const CmdState *game = &scope->state;
	UINT64 offset, bytes, stride;
	UINT i, cbs, srvs, word;
	unsigned long slot;
	int stage;

	for (stage = 0; stage < DX12_STAGE_COUNT; stage++) {
		const ShimStageState *state = &mod->stages[stage];
		const ShaderLayout *shader = game->pipeline->layouts[stage];

		if (stage == DX12_STAGE_CS)
			continue;

		for (cbs = state->cb_mask | state->cb_unbound; _BitScanForward(&slot, cbs); cbs &= cbs - 1) {
			ShimBuffer *buffer = static_cast<ShimBuffer*>(state->cbs[slot]);
			bool taken = false;

			// The game's own, set again by the mod
			if (buffer && (scope->cbs_asked[stage] & 1u << slot) && buffer == scope->cbs[stage][slot]
			    && !state->cb_first[slot] && !state->cb_count[slot])
				continue;
			// Nothing reads it
			if (!shader || slot >= shader->cbs.size() || !shader->cbs[slot].bytes)
				continue;
			// What an earlier stage reads there as well is that stage's
			for (i = 0; i < *count; i++)
				taken |= replaced[i].slot->set == shader->cbs[slot].set && replaced[i].slot->binding == shader->cbs[slot].binding;
			if (taken)
				continue;

			if (!buffer) {
				// An omitted replacement inherits the game's descriptor, even after an explicit unbind.
				constexpr UINT capacity = D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16;
				bytes = shader->cbs[slot].bytes;
				if (*count == MAX_REPLACED || bytes > capacity) {
					mod_draw_failed("the unbound constant buffer exceeds the replacement limits");
					return false;
				}
				if (!zero_constants) {
					auto storage = create_mapped_buffer(capacity);
					if (!storage.buffer) {
						mod_draw_failed("could not allocate a zero constant buffer");
						return false;
					}
					memset(storage.data, 0, capacity);
					zero_constants = storage.buffer;
				}
				replaced[*count].buffer = { zero_constants, 0, bytes };
				replaced[(*count)++].slot = &shader->cbs[slot];
				continue;
			}

			offset = (UINT64)state->cb_first[slot] * 16;
			bytes = state->cb_count[slot] ? (UINT64)state->cb_count[slot] * 16 : buffer->mDesc.ByteWidth;
			if (offset < buffer->mDesc.ByteWidth)
				bytes = min(bytes, min(buffer->mDesc.ByteWidth - offset, (UINT64)shader->cbs[slot].bytes));
			const auto &copy = scope->constant_copy;
			ShimResource *copy_source = nullptr;
			// The unchanged source can supply the Vulkan copy without transitioning the destination to COPY_SOURCE.
			if (copy.destination.Get() == buffer && copy.destination_version == buffer->r.version && copy.epoch == dx12_shim_epoch) {
				auto *source = ShimResourceOf(copy.source.Get());
				if (source->version == copy.source_version)
					copy_source = source;
			}
			if (*count == MAX_REPLACED || offset >= buffer->mDesc.ByteWidth
			    || !bring_buffer(&buffer->r, offset, bytes, shader->cbs[slot].bytes, &replaced[*count].buffer, copy_source)) {
				// Like a texture that is missing
				if (stage == DX12_STAGE_PS)
					continue;
				mod_draw_failed("a constant buffer the mod has set for a stage before the pixel shader could not be "
					"brought to the device of the game");
				return false;
			}
			replaced[(*count)++].slot = &shader->cbs[slot];
		}

		if (G->vk_dump_hashes && stage == DX12_STAGE_PS && shader) {
			for (word = 0; word < ARRAYSIZE(state->srv_mask) && !state->srv_mask[word]; word++);
			if (word < ARRAYSIZE(state->srv_mask))
				note_game_views(shader);
		}

		for (word = 0; shader && word < ARRAYSIZE(state->srv_mask); word++) {
			for (srvs = state->srv_mask[word]; _BitScanForward(&slot, srvs); srvs &= srvs - 1) {
				ShimView *view;

				i = word * 32 + slot;
				if (state->srvs[i] == ini_params)
					continue;

				if (stage == DX12_STAGE_PS) {
					view = ShimViewOf(state->srvs[i]);
					if (i >= shader->views.size() || shader->views[i].kind != SPIRV_TEXTURE || !view || *count == MAX_REPLACED) {
						if (G->vk_dump_hashes && i < 64)
							note_mod_texture(i, shader, view, false);
						continue;
					}
					replaced[*count].view = bring_texture(view, &shader->views[i]);
					if (G->vk_dump_hashes)
						note_mod_texture(i, shader, view, replaced[*count].view != VK_NULL_HANDLE);
					if (!replaced[*count].view)
						continue;
					stats.textures_set += draws;
					replaced[(*count)++].slot = &shader->views[i];
					continue;
				}

				if (i < SCOPE_SRVS && (scope->srvs_asked[stage] & 1u << i) && state->srvs[i] == scope->srvs[stage][i])
					continue;
				if (i >= shader->views.size())
					continue;
				if (shader->views[i].kind != SPIRV_SSBO) {
					mod_draw_failed("the mod has set a buffer or texture for a stage before the pixel shader where the shader "
						"of the game reads a texture");
					return false;
				}

				view = ShimViewOf(state->srvs[i]);
				if (!view || view->resource->dimension != D3D11_RESOURCE_DIMENSION_BUFFER) {
					mod_draw_failed("the mod has set a texture for a stage before the pixel shader where the shader of the "
						"game reads a buffer");
					return false;
				}
				// A view without one is of a buffer of values of a format:
				// all of it then, if that is what the view is of
				stride = view->desc12.srv.Buffer.StructureByteStride;
				offset = view->desc12.srv.Buffer.FirstElement * stride;
				bytes = view->desc12.srv.Buffer.NumElements * stride;
				if (!stride && !view->desc12.srv.Buffer.FirstElement)
					bytes = view->resource->desc.Width;
				if (*count == MAX_REPLACED || !bytes || !bring_buffer(view->resource, offset, bytes, bytes, &replaced[*count].buffer)) {
					mod_draw_failed("a buffer the mod has set for a stage before the pixel shader could not be brought to the "
						"device of the game");
					return false;
				}
				replaced[(*count)++].slot = &shader->views[i];
			}
		}
	}
	return true;
}

// The descriptor sets the draw of a mod is made with, where they are not the
// game's as the game has them bound
static bool replace_buffers(const ShimState *mod, ModDrawBatch *draw)
{
	const CmdState *game = &scope->state;
	Replaced replaced[MAX_REPLACED] = {};
	// Kept from draw to draw for what it has grown to, as scope is
	static std::vector<SetReplacement> descriptors;
	const char *why = NULL;
	UINT count = 0;
	GameSet tracked;

	if (!collect_replaced(mod, replaced, &count, draw->draw_count))
		return false;

	static_assert(MAX_REPLACED <= 32 && MAX_SETS <= 32);
	UINT sets = 0, indices[MAX_SETS] = {};
	for (UINT i = 0; i < count; ++i) {
		const UINT set = replaced[i].slot->set;
		if (set < MAX_SETS) {
			sets |= 1u << set;
			indices[set] |= 1u << i;
		}
	}
	for (; sets && !why; sets &= sets - 1) {
		const UINT set = std::countr_zero(sets);
		if (!game->sets[set] || !game->layouts[set]) {
			why = "no descriptor set was bound at the number of the set of a buffer the mod has set";
			break;
		}

		descriptors.clear();
		memcpy(draw->dynamic[set], game->dynamic[set], sizeof(draw->dynamic[set]));

		AcquireSRWLockShared(&descriptor_lock);
		const DescriptorSet *found = find_set(game->sets[set]);
		if (!found) {
			why = "the descriptor set of a buffer the mod has set was not seen being allocated";
		} else if (found->layout->dynamic != game->dynamic_count[set]) {
			why = "the offsets the descriptor set of a buffer the mod has set was bound with are not known";
		} else {
			tracked = { game->sets[set], found->layout, found->layout_handle, found->generation };
		}
		for (UINT pending = indices[set]; pending && !why; pending &= pending - 1) {
			const UINT i = std::countr_zero(pending);
			const ModBuffer *buffer = &replaced[i].buffer;
			UINT number = replaced[i].slot->binding;
			const SetBinding *binding;
			const SetBuffer *bound;
			VkDeviceSize size = 0;

			binding = number < found->layout->bindings.size() ? &found->layout->bindings[number] : NULL;
			if (replaced[i].view) {
				// Without it the draw only looks wrong
				if (binding && binding->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE && binding->count == 1)
					descriptors.emplace_back(number, VkBuffer(), (VkDeviceSize)0, (VkDeviceSize)0, replaced[i].view);
				continue;
			}
			if (!binding || !binding->buffer || binding->count != 1) {
				why = "the layout of the descriptor set has no buffer by itself at the binding of one the mod has set";
				break;
			}
			if (!binding->dynamic) {
				descriptors.emplace_back(number, buffer->buffer, buffer->offset, buffer->range, VkImageView());
				continue;
			}

			// A part of what the game has there is only another offset
			bound = &found->buffers[binding->first];
			if (bound->buffer == buffer->buffer && bound->range != VK_WHOLE_SIZE && buffer->offset >= bound->offset) {
				AcquireSRWLockShared(&memory_lock);
				auto info = buffers.find(bound->buffer);
				if (info != buffers.end())
					size = info->second.size;
				ReleaseSRWLockShared(&memory_lock);
			}
			if (size && buffer->offset + bound->range <= size && buffer->offset - bound->offset <= UINT32_MAX) {
				draw->dynamic[set][binding->first_dynamic] = (uint32_t)(buffer->offset - bound->offset);
			} else if (buffer->offset <= UINT32_MAX) {
				draw->dynamic[set][binding->first_dynamic] = (uint32_t)buffer->offset;
				descriptors.emplace_back(number, buffer->buffer, (VkDeviceSize)0, buffer->range, VkImageView());
			} else {
				why = "a buffer the mod has set is too far into the buffer it is in for an offset";
			}
		}
		ReleaseSRWLockShared(&descriptor_lock);
		if (why)
			break;

		draw->sets[set] = descriptors.empty() ? game->sets[set] : mod_set(&tracked, descriptors);
		if (!draw->sets[set])
			why = "no descriptor set like the game's could be made for a buffer the mod has set";
		draw->sets_set |= 1u << set;
	}

	if (why)
		mod_draw_failed(why);
	return !why;
}

// -----------------------------------------------------------------------------
// Vertex and pixel shaders the ShaderRegex sections with SpirvPattern patch
//
// A shader of the game is patched the first time a draw of a mod wants it, on
// a thread of its own, which then makes a pipeline like the game's with it for
// the pipeline and vertex input of each such draw. Until both are there the
// draw is made with the game's shaders. What InsertDeclarations asks for is in
// a set of its own after those of the game: the textures the mod has at those
// t registers of the stage and the IniParams as they are at the draw. Only
// draws of mods are made with it, the game's never are: those that have such
// a texture set, or any if a section for the stage declares no texture.

static ShaderRecovery::Failure creation_failure(VkResult result)
{
	using enum ShaderRecovery::Failure;
	switch (result) {
	case VK_ERROR_OUT_OF_HOST_MEMORY:
	case VK_ERROR_OUT_OF_DEVICE_MEMORY:
	case VK_ERROR_OUT_OF_POOL_MEMORY:
	case VK_ERROR_FRAGMENTED_POOL:
	case VK_PIPELINE_COMPILE_REQUIRED:
		return Transient;
	case VK_ERROR_DEVICE_LOST:
		return DeviceLost;
	case VK_ERROR_FEATURE_NOT_PRESENT:
	case VK_ERROR_FORMAT_NOT_SUPPORTED:
	case VK_ERROR_VALIDATION_FAILED_EXT:
	case VK_ERROR_INVALID_SHADER_NV:
		return Unsupported;
	default:
		return Unknown;
	}
}

enum PatchState {
	PATCH_PENDING,
	PATCH_WAITING,
	PATCH_READY,
	PATCH_NO_MATCH,
	PATCH_FAILED,
};

struct PatchedShader {
	std::unique_ptr<ShaderRecovery::Ticket> retry;
	bool linking = false;
	UINT64 identity = 0;
	MaterialSlots materials;
	std::atomic<bool> retired{};
	std::atomic<LONG> state;
	// Written before the state is
	bool whole = false;
	SpirvPatched patched;
};

// Reload replaces the regex groups before the shim retires their variants.
// Shader jobs check both the configuration and this device's patch generation.
static std::atomic<UINT> patch_generation = 1;
// The stages a shader can be patched for
static const int patch_stages[] = { DX12_STAGE_VS, DX12_STAGE_PS };

struct SpirvShaderPlan {
	std::shared_ptr<const SpirvPatchCandidates> rules;
	std::shared_ptr<PatchedShader> base, last;
	std::unique_ptr<MaterialCallbackPlan<std::shared_ptr<PatchedShader>>> callbacks;
	// The single patch worker publishes the slot mask to the shim once.
	std::atomic<bool> classified{};
	ShaderPatchEligibility eligibility;
	SpirvPatchCandidates groups;
	std::shared_ptr<const ShaderRecords::Replacement> fix;
};

static struct SpirvPatchState {
	bool any;
	// What all of the sections declare, in the order of their bindings, and
	// the stages of the sections that declare each
	std::vector<SpirvDeclaration> declarations;
	std::vector<VkShaderStageFlags> declaration_stages;
	// Material slots are selected by the command that owns the binding.
	// Other ShaderRegex sections trigger on any view at a declared slot.
	UINT textures[DX12_STAGE_COUNT][D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT / 32];
	bool always[DX12_STAGE_COUNT];
	std::shared_ptr<const SpirvPatchCandidates> rules[DX12_STAGE_COUNT];
	std::vector<const ShaderRegexGroup *> callback_groups;
	struct PendingLink {
		SeenShader shader;
		const ShaderLayout *layout;
		std::shared_ptr<PatchedShader> program;
	};
	std::deque<PendingLink> pending_links;
	bool ini_params;
	unsigned ini_param_count;
	TextureSlots load_alpha;
	size_t uniform_bytes() const {
		return ini_param_count * sizeof(DirectX::XMFLOAT4) + (load_alpha.any() ? sizeof(TextureSlots) : 0);
	}
	// Made when first needed
	VkDescriptorSetLayout set_layout;
	std::vector<VkDescriptorPoolSize> pool_sizes;
	std::shared_ptr<ShaderRecovery::Ticket> retry;
	bool read;
} patching;
static VkSampler patch_sampler;

static bool patch_texture_register(int stage, UINT i)
{
	const auto flag = stage == DX12_STAGE_PS ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
	for (size_t n = 0; n < patching.declarations.size(); ++n) {
		const auto &declaration = patching.declarations[n];
		if (declaration.srv() && declaration.reg == i && (patching.declaration_stages[n] & flag))
			return true;
	}
	return false;
}

// By the hash of the game's shader, for patch_generation
static SRWLOCK patch_lock = SRWLOCK_INIT;
// By the hash of the shader and the stage and name of the entry point
// patched: a module can have entry points of one name for several stages
struct PatchedShaderKey {
	UINT64 hash;
	int stage;
	std::string entry;

	MaterialSlots materials;
	bool operator==(const PatchedShaderKey &) const = default;
};
struct PatchedShaderKeyHash {
	size_t operator()(const PatchedShaderKey &key) const {
		auto hash = key.hash ^ key.materials.words[0] ^ std::rotl(key.materials.words[1], 29);
		if (auto aliases = key.materials.aliases(); !aliases.empty())
			hash = SpirvPatchCacheHash(aliases.data(), aliases.size_bytes(), hash);
		return std::hash<uint64_t>()(hash)
			^ (size_t)key.stage << 1 ^ std::hash<std::string>()(key.entry);
	}
};
static std::unordered_map<PatchedShaderKey, std::shared_ptr<PatchedShader>, PatchedShaderKeyHash> patched_shaders;

struct PatchJob {
	std::shared_ptr<ShaderRecovery::Queue> recovery;
	const ShaderLayout *source;
	bool clean;
	std::shared_ptr<const BlendOverride> blend;
	std::shared_ptr<SpirvShaderPlan> plan;
	LONGLONG queued;
	LONGLONG trace_queued;
	UINT generation;
	unsigned config;
	// Of the shader, or for a pipeline that of a patched shader of it
	UINT64 hash;
	int stage;
	std::shared_ptr<PatchedShader> shader;
	// To patch the shader, at that entry point
	std::shared_ptr<const std::vector<uint32_t>> code;
	std::string entry;
	bool single_entry;
	std::string declarations;
	unsigned ini_params;
	// Or to make a pipeline with the patched shaders there are, of what this
	// was made of. The vertex input as for a variant, if it is not the
	// game's.
	std::array<std::shared_ptr<PatchedShader>, DX12_STAGE_CS> programs;
	UINT patched;
	Pipeline *pipeline;
	std::shared_ptr<PipelineRecipe> recipe;
	UINT64 layout_id;
	bool vertex_input, has_elements;
	std::vector<InputElement> elements;
	UINT strides[MAX_VBS];
	VkPipelineLayout layout;
	uint32_t set;
};

static std::deque<PatchJob> patch_jobs;
static unsigned patch_config;
static bool patch_worker_running;
// For the report, from either thread
static volatile LONG shaders_patched, shaders_unmatched, shaders_unpatched, shaders_cached, patch_pipelines_made, patch_pipelines_failed;
static volatile LONG64 patch_ticks;

// The texts the patterns were applied to and what they made of them, next to
// the DLL for whoever writes the patterns
static void write_patched_text(UINT64 hash, int stage, const SpirvPatched &patched)
{
	const std::pair<const wchar_t*, const std::string*> parts[] = { { L"before", &patched.before }, { L"after", &patched.after } };
	wchar_t path[MAX_PATH], *slash;
	size_t length;
	FILE *file;

	if (!GetModuleFileName(migoto_handle, path, MAX_PATH) || !(slash = wcsrchr(path, L'\\')))
		return;
	wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"vk_patched");
	CreateDirectoryW(path, NULL);
	length = wcslen(path);
	for (const auto &part : parts) {
		if (part.second->empty())
			continue;
		swprintf_s(path + length, MAX_PATH - length, L"\\%016llx-%S.%s.spvasm", hash, dx12_stage_names[stage], part.first);
		if (!_wfopen_s(&file, path, L"wb")) {
			fwrite(part.second->data(), 1, part.second->size(), file);
			fclose(file);
		}
	}
}

static void enqueue_shader(UINT64 hash, int stage, const std::string &entry, const ShaderLayout *layout,
	const std::shared_ptr<PatchedShader> &shader);

static void retry_shader(PatchJob &job)
{
	auto &shader = *job.shader;
	shader.state = PATCH_WAITING;
	if (!shader.retry)
		shader.retry = std::make_unique<ShaderRecovery::Ticket>(job.recovery);
	ShaderStats::failures.add();
	shader.retry->fail(ShaderRecovery::Failure::Transient,
		[hash = job.hash, stage = job.stage, entry = job.entry, source = job.source, weak = std::weak_ptr(job.shader)] {
			auto program = weak.lock();
			if (!program || program->retired || !patching.any)
				return;
			if (!source->patch_plans[stage]) {
				auto &plan = source->patch_plans[stage];
				plan = std::make_shared<SpirvShaderPlan>();
				plan->rules = patching.rules[stage];
			}
			AcquireSRWLockExclusive(&patch_lock);
			ShaderStats::retries.add();
			enqueue_shader(hash, stage, entry, source, program);
			ReleaseSRWLockExclusive(&patch_lock);
		});
}

static void patch_shader_job(PatchJob &job)
{
	const char *kind = dx12_stage_names[job.stage];
	SpirvPatchOutcome outcome;
	SpirvPatched patched;
	std::string why;
	std::unique_ptr<SpirvPatchCache> cache;
	bool cached = false, dump;
	UINT64 start = ticks();

	ShaderRegexConfigRead config;
	{
		// The sections it was for are gone, and so is whoever waited
		if (job.generation != patch_generation || job.config != custom_shaders_generation.load() || job.recovery->lost)
			return;
		auto &plan = *job.plan;
		if (!plan.classified.load(std::memory_order_relaxed)) {
			ShaderStats::classifications.add();
			plan.groups = SpirvShaderGroups(*plan.rules, job.declarations);
			// A shared layout plan cannot carry an entry-specific decision.
			std::erase_if(plan.groups, [&](const auto &candidate) {
				return candidate.group->fingerprint && (!job.single_entry ||
					!ShaderRecords::Matches(job.hash, *candidate.group->fingerprint, job.entry));
			});
			for (const auto &candidate : plan.groups) {
				if (auto slot = candidate.group->spirv_material_slot)
					plan.eligibility.slots.include(*slot);
				else
					plan.eligibility.unconditional = true;
			}
			if (job.single_entry && ShaderRecords::fixes) {
				plan.fix = ShaderRecords::LookupFix(job.hash, job.entry);
				plan.eligibility.unconditional |= !!plan.fix;
			}
			plan.classified.store(true, std::memory_order_release);
		}
		SpirvPatchCandidates candidates;
		for (const auto &candidate : plan.groups) {
			auto slot = candidate.group->spirv_material_slot;
			if (!slot || job.shader->materials.contains(*slot))
				candidates.push_back(candidate);
		}
		dump = G->vk_dump_hashes;
		if (!candidates.empty() && SpirvPatchCacheEnabled()) {
			SpirvPatchCacheKey key;
			key.shader = job.hash;
			key.source_size = uint32_t(job.code->size() * sizeof(uint32_t));
			key.code = SpirvPatchCacheHash(job.code->data(), job.code->size() * sizeof(uint32_t));
			key.stage = job.stage;
			key.entry = job.entry;
			key.groups = SpirvPatchGroupsKey(candidates, job.shader->materials);
			key.declarations = SpirvPatchCacheHash(job.declarations.data(), job.declarations.size());
			key.ini_params = job.ini_params;
			// Cached shaders omit the text needed for vk_dump_hashes.
			if (key.groups) {
				cache = std::make_unique<SpirvPatchCache>(std::move(key));
				if (!dump) {
					RenderTrace::Span cache_read("Vulkan.ShaderCache", job.hash, job.stage);
					cached = cache->load(&outcome, &patched);
					if (cached && std::ranges::any_of(patched.groups, [&](const auto &name) {
						return std::ranges::none_of(candidates, [&](const auto &candidate) {
							auto group = candidate.group;
							return group->ini_section == name || (group->projection &&
								std::ranges::contains(group->projection->providers, name, &ShaderRegexGroup::ini_section));
						});
					}))
						outcome = SpirvPatchOutcome::FAILED;
					if (cached && outcome == SpirvPatchOutcome::PATCHED)
						outcome = SpirvValidatePatch(*job.code, patched);
					if (cached && outcome == SpirvPatchOutcome::FAILED) {
						cache->drop();
						cached = false;
						patched = {};
					}
					cache_read.result = cached && outcome == SpirvPatchOutcome::TRANSIENT ? "deferred" : cached ? "hit" : "miss";
				}
			}
		}
		if (candidates.empty())
			outcome = SpirvPatchOutcome::NO_MATCH;
		else if (!cached) {
			ShaderStats::Timer timer(ShaderStats::patch);
			RenderTrace::Span patch("Vulkan.ShaderPatch", job.hash, job.stage);
			outcome = SpirvPatchShader(job.code->data(), job.code->size(), dx12_stage_names[job.stage],
				job.entry.empty() ? NULL : job.entry.c_str(), candidates, &job.declarations, job.shader->materials, job.ini_params,
				dump, &patched, &why);
			patch.result = outcome == SpirvPatchOutcome::PATCHED ? "patched" :
				outcome == SpirvPatchOutcome::MATCH_ONLY ? "matched" :
				outcome == SpirvPatchOutcome::FAILED ? "failed" : "no match";
		}
		if ((outcome == SpirvPatchOutcome::NO_MATCH || outcome == SpirvPatchOutcome::MATCH_ONLY) && plan.fix) {
			cache.reset();
			cached = false;
			patched.code.resize(plan.fix->code.size() / sizeof(uint32_t));
			memcpy(patched.code.data(), plan.fix->code.data(), plan.fix->code.size());
			job.shader->whole = true;
			outcome = SpirvPatchOutcome::PATCHED;
		}
	}
	AcquireSRWLockExclusive(&patch_lock);
	if (job.generation != patch_generation || job.config != custom_shaders_generation.load() || job.recovery->lost || job.shader->retired) {
		ReleaseSRWLockExclusive(&patch_lock);
		return;
	}
	const unsigned attempt = job.shader->retry ? job.shader->retry->attempts + 1 : 1;
	if (outcome == SpirvPatchOutcome::TRANSIENT)
		retry_shader(job);
	else if (job.shader->retry) {
		job.shader->retry.reset();
		if (outcome != SpirvPatchOutcome::FAILED)
			ShaderStats::recovered.add();
	}
	job.shader->identity = outcome == SpirvPatchOutcome::PATCHED
		? SpirvPatchCacheHash(patched.code.data(), patched.code.size() * sizeof(uint32_t)) : 0;
	auto due = job.shader->retry ? job.shader->retry->due : 0;
	ReleaseSRWLockExclusive(&patch_lock);
	if (RenderTrace::enabled() || ShaderStats::enabled) {
		const auto &slots = job.shader->materials;
		auto material = fnv_64_buf(slots.aliases().data(), slots.aliases().size_bytes(),
			fnv_64_buf(slots.words.data(), sizeof(slots.words)));
		RenderTrace::ShaderEvent event{"Vulkan.Shader", job.recovery->frame.load(), job.hash, job.shader->identity, 0,
			LONG(outcome), attempt, due, job.recovery->pending(), material};
		event.entry = job.entry.c_str();
		RenderTrace::shader(event);
		if (outcome == SpirvPatchOutcome::MATCH_ONLY || outcome == SpirvPatchOutcome::PATCHED) {
			event.operation = "Vulkan.Match";
			for (const auto &name : patched.groups) {
				event.rule = name.c_str();
				RenderTrace::shader(event);
			}
		}
	}
	if (outcome == SpirvPatchOutcome::TRANSIENT)
		return;
	if (dump)
		write_patched_text(job.hash, job.stage, patched);
	patched.before = std::string();
	patched.after = std::string();
	if (cached) {
		ShaderStats::disk_hits.add();
		InterlockedIncrement(&shaders_cached);
		cache.reset();
	}
	InterlockedAdd64(&patch_ticks, ticks() - start);

	switch (outcome) {
		case SpirvPatchOutcome::PATCHED: {
			std::string groups;
			for (const auto &name : patched.groups)
				groups += (groups.empty() ? "[" : ", [") + std::string(name.begin(), name.end()) + "]";
			ShaderStats::variants.add();
			InterlockedIncrement(&shaders_patched);
			VkDumpNote("ShaderRegex: the %s shader %016llx is patched by %s%s\n", kind, job.hash, groups.c_str(),
				cached ? ", as kept in the cache" : "");
			break;
		}
		case SpirvPatchOutcome::MATCH_ONLY:
			break;
		case SpirvPatchOutcome::NO_MATCH:
			InterlockedIncrement(&shaders_unmatched);
			break;
		default:
			InterlockedIncrement(&shaders_unpatched);
			VkDumpNote("*** ShaderRegex: the %s shader %016llx could not be patched: %s\n", kind, job.hash, why.c_str());
			break;
	}
	job.shader->patched = std::move(patched);
	job.shader->state = outcome == SpirvPatchOutcome::PATCHED ? PATCH_READY
		: outcome == SpirvPatchOutcome::FAILED ? PATCH_FAILED : PATCH_NO_MATCH;
	if (cache && outcome != SpirvPatchOutcome::FAILED)
		cache->file.save_async(cache->encode(outcome, job.shader->patched));
}

static void patch_pipeline_job(PatchJob &job)
{
	const auto &fragment = job.programs[DX12_STAGE_PS];
	VkShaderModule modules[DX12_STAGE_CS]{};
	VkPipeline made = VK_NULL_HANDLE;
	bool alive, placed = false, ready = true, retry = false;
	VkResult result = VK_ERROR_FEATURE_NOT_PRESENT;
	const char *operation = "Vulkan.ShaderModule";
	UINT64 start = ticks();
	size_t i;

	AcquireSRWLockShared(&vk_variant_build_lock);
	AcquireSRWLockShared(&registry_lock);
	alive = vk_mods_active && !job.recovery->lost && job.pipeline->recipe == job.recipe && job.generation == patch_generation;
	ReleaseSRWLockShared(&registry_lock);
	// The shader jobs precede their variant on the same FIFO. A non-match
	// leaves the actual stage combination for the next draw to select.
	for (const auto &shader : job.programs)
		if (shader && shader->state != PATCH_READY)
			retry = true;
	if (alive && !retry && fragment && !fragment_stores &&
	    std::ranges::contains(fragment->patched.declarations, SpirvDeclarationKind::RAW_UAV_WRITE, &SpirvDeclaration::kind))
		ready = false;
	for (i = 0; alive && !retry && ready && i < job.programs.size(); i++) {
		VkShaderModuleCreateInfo info = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
		std::vector<uint32_t> code;

		if (!job.programs[i])
			continue;
		code = SpirvPatchedCode(job.programs[i]->patched, job.set);
		info.codeSize = code.size() * sizeof(uint32_t);
		info.pCode = code.data();
		result = api.CreateShaderModule(mods_device, &info, NULL, &modules[i]);
		ready = result == VK_SUCCESS;
		if (!ready)
			modules[i] = VK_NULL_HANDLE;
	}
	if (alive && !retry && ready) {
		operation = "Vulkan.PSO";
		made = make_variant(job.recipe.get(), job.has_elements ? &job.elements : NULL, job.vertex_input ? job.strides : NULL,
			job.blend.get(), modules, job.layout, false, &result, job.clean);
	}
	for (VkShaderModule module : modules) {
		if (module)
			api.DestroyShaderModule(mods_device, module, NULL);
	}
	if (!alive) {
		ReleaseSRWLockShared(&vk_variant_build_lock);
		return;
	}
	InterlockedAdd64(&patch_ticks, ticks() - start);
	if (!retry)
		InterlockedIncrement(made ? &patch_pipelines_made : &patch_pipelines_failed);
	if (!made && !retry)
		VkDumpNote("*** ShaderRegex: no pipeline could be made with the patched %s shader %016llx\n",
			dx12_stage_names[job.stage], job.hash);

	unsigned attempt = 1;
	uint64_t due = 0;
	AcquireSRWLockExclusive(&registry_lock);
	if (job.pipeline->recipe == job.recipe && job.generation == patch_generation && !job.recovery->lost) {
		auto &variants = job.pipeline->variants;

		for (auto variant = variants.begin(); variant != variants.end(); variant++) {
			if (variant->patched == job.patched && variant->original_layout == (job.set == UINT_MAX) && variant->materials == (fragment ? fragment->materials : MaterialSlots{})
			    && variant->pending && variant->generation == job.generation && variant->layout == job.layout_id && variant->blend == job.blend
			    && !memcmp(variant->strides, job.strides, sizeof(variant->strides))) {
				if (retry) {
					variants.erase(variant);
				} else {
					auto &ticket = variant->retry;
					attempt = ticket ? ticket->attempts + 1 : 1;
					if (!made) {
						ShaderStats::failures.add();
						if (!ticket)
							ticket = std::make_shared<ShaderRecovery::Ticket>(job.recovery);
						ticket->fail(creation_failure(result));
						due = ticket->due;
					} else if (ticket) {
						ticket.reset();
						ShaderStats::recovered.add();
					}
					variant->pipeline = made;
					variant->pending = false;
					placed = true;
				}
				break;
			}
		}
	}
	if (!placed && made)
		retire_object(VK_OBJECT_TYPE_PIPELINE, (uint64_t)made);
	ReleaseSRWLockExclusive(&registry_lock);
	if (placed && (RenderTrace::enabled() || ShaderStats::enabled))
		RenderTrace::shader({operation, job.recovery->frame.load(), job.hash, job.programs[job.stage]->identity,
			UINT64(job.layout), result, attempt, due, job.recovery->pending()});
	// Until here, for the device not to go before what was made of it is
	// where forgetting the device finds it
	ReleaseSRWLockShared(&vk_variant_build_lock);
}

static void CALLBACK patch_worker(PTP_CALLBACK_INSTANCE instance, void *module)
{
	FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
	for (;;) {
		AcquireSRWLockExclusive(&patch_lock);
		if (patch_jobs.empty()) {
			patch_worker_running = false;
			ReleaseSRWLockExclusive(&patch_lock);
			return;
		}
		PatchJob job = std::move(patch_jobs.front());
		patch_jobs.pop_front();
		ReleaseSRWLockExclusive(&patch_lock);
		ShaderStats::queue_wait.elapsed(job.queued);
		RenderTrace::record(job.trace_queued, "Vulkan.QueueDelay", job.hash);
		RenderTrace::Span worker(job.pipeline ? "Vulkan.PreparePSO" : "Vulkan.PrepareShader",
			job.hash, job.pipeline ? UINT64(job.recipe.get()) : job.stage);
		if (job.pipeline)
			patch_pipeline_job(job);
		else
			patch_shader_job(job);
	}
}

// With patch_lock held
static bool queue_patch_job(PatchJob &&job)
{
	if (job.generation != patch_generation || job.recovery->lost)
		return false;
	if (!patch_worker_running) {
		if (!ShaderCache::submit_worker(patch_worker)) {
			ShaderStats::submit_failed.add();
			return false;
		}
		patch_worker_running = true;
	}
	job.queued = ShaderStats::now();
	job.trace_queued = RenderTrace::now();
	patch_jobs.push_back(std::move(job));
	return true;
}

static void enqueue_shader(UINT64 hash, int stage, const std::string &entry, const ShaderLayout *layout,
	const std::shared_ptr<PatchedShader> &shader)
{
	PatchJob job{};
	job.generation = patch_generation;
	job.config = patch_config;
	job.recovery = shader_recovery;
	job.plan = layout->patch_plans[stage];
	job.source = layout;
	job.hash = hash;
	job.stage = stage;
	job.shader = shader;
	job.code = layout->code;
	job.entry = entry;
	job.single_entry = !layout->single_entry.empty() && entry == layout->single_entry;
	job.declarations = layout->declarations;
	job.ini_params = patching.ini_param_count;
	shader->state = PATCH_PENDING;
	if (!queue_patch_job(std::move(job)))
		retry_shader(job);
}

// The game's shader as patched, and its state. Asked for the first time it is
// started on.
static std::shared_ptr<PatchedShader> patched_shader(UINT64 hash, int stage, const std::string &entry, const ShaderLayout *layout, MaterialSlots materials)
{
	const auto &rules = patching.rules[stage];
	if (!shader_recovery || shader_recovery->lost || !rules || (rules->empty() && !ShaderRecords::fixes)) {
		ShaderStats::rejections.add();
		return {};
	}
	auto &plan = layout->patch_plans[stage];
	if (!plan) {
		plan = std::make_shared<SpirvShaderPlan>();
		plan->rules = rules;
	} else if (plan->classified.load(std::memory_order_acquire) && !plan->eligibility.accepts(materials)) {
		ShaderStats::rejections.add();
		return {};
	}
	auto &recent = materials.any() ? plan->last : plan->base;
	const bool single = !layout->single_entry.empty() && entry == layout->single_entry;
	if (single && recent && recent->materials == materials && !recent->retired.load()) {
		if ((ShaderStats::enabled.load(std::memory_order_relaxed) || RenderTrace::enabled()) &&
		    (recent->state == PATCH_READY || recent->state == PATCH_NO_MATCH))
			RenderTrace::regex_memory_hit();
		return recent;
	}
	ShaderStats::patch_probes.add();
	PatchedShaderKey key = { hash, stage, entry, materials };
	std::shared_ptr<PatchedShader> shader;

	AcquireSRWLockShared(&patch_lock);
	auto found = patched_shaders.find(key);
	if (found != patched_shaders.end())
		shader = found->second;
	ReleaseSRWLockShared(&patch_lock);
	if (shader) {
		if (single)
			recent = shader;
		if ((ShaderStats::enabled.load(std::memory_order_relaxed) || RenderTrace::enabled()) &&
		    (shader->state == PATCH_READY || shader->state == PATCH_NO_MATCH))
			RenderTrace::regex_memory_hit();
		return shader;
	}

	shader = std::make_shared<PatchedShader>();
	shader->materials = materials;
	shader->state = layout->code ? PATCH_PENDING : PATCH_FAILED;
	AcquireSRWLockExclusive(&patch_lock);
	auto [item, inserted] = patched_shaders.emplace(key, shader);
	if (!inserted)
		shader = item->second;
	else if (layout->code)
		enqueue_shader(hash, stage, entry, layout, shader);
	ReleaseSRWLockExclusive(&patch_lock);
	if (single && shader->state != PATCH_FAILED)
		recent = shader;
	return shader;
}

static bool patch_set_layout()
{
	VkSamplerCreateInfo sampler_info = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	VkDescriptorSetLayoutCreateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	std::vector<VkDescriptorSetLayoutBinding> bindings;
	UINT counts[5] = {};

	if (patching.set_layout || shader_recovery->lost || (patching.retry && !patching.retry->claim()))
		return !!patching.set_layout;
	auto failed = [](VkResult result) {
		if (!patching.retry)
			patching.retry = std::make_shared<ShaderRecovery::Ticket>(shader_recovery);
		patching.retry->fail(creation_failure(result));
	};

	for (size_t i = 0; i < patching.declarations.size(); i++) {
		const SpirvDeclaration &declaration = patching.declarations[i];
		VkDescriptorSetLayoutBinding binding = {};

		binding.binding = SpirvPatchBinding(declaration);
		binding.descriptorCount = 1;
		binding.stageFlags = patching.declaration_stages[i];
		switch (declaration.kind) {
			case SpirvDeclarationKind::INI_PARAMS:
				binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
				counts[0]++;
				break;
			case SpirvDeclarationKind::TEXTURE2D:
			case SpirvDeclarationKind::TEXTURE2DARRAY:
			case SpirvDeclarationKind::TEXTURECUBE:
				binding.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
				counts[1]++;
				break;
			case SpirvDeclarationKind::RAW_UAV_WRITE:
				binding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
				counts[4]++;
				break;
			case SpirvDeclarationKind::FLOAT_BUFFER:
			case SpirvDeclarationKind::RAW_UAV_READ:
				binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
				for (auto stage : { VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_VERTEX_BIT }) {
					if (!(patching.declaration_stages[i] & stage))
						continue;
					binding.binding = SpirvPatchBinding(declaration, stage == VK_SHADER_STAGE_VERTEX_BIT);
					binding.stageFlags = stage;
					bindings.push_back(binding);
					counts[3]++;
				}
				continue;
			case SpirvDeclarationKind::SAMPLER:
				// Linear and wrapping, as a D3D11 shader has it without
				// a sampler set
				if (!patch_sampler) {
					sampler_info.magFilter = sampler_info.minFilter = VK_FILTER_LINEAR;
					sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
					sampler_info.addressModeU = sampler_info.addressModeV = sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
					sampler_info.maxLod = VK_LOD_CLAMP_NONE;
					if (auto result = api.CreateSampler(mods_device, &sampler_info, NULL, &patch_sampler); result != VK_SUCCESS) {
						failed(result);
						patch_sampler = VK_NULL_HANDLE;
						VkDumpNote("*** ShaderRegex: no sampler could be made for the patched shaders\n");
						return false;
					}
				}
				binding.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
				binding.pImmutableSamplers = &patch_sampler;
				counts[2]++;
				break;
		}
		bindings.push_back(binding);
	}
	info.bindingCount = (uint32_t)bindings.size();
	info.pBindings = bindings.data();
	if (auto result = api.CreateDescriptorSetLayout(mods_device, &info, NULL, &patching.set_layout); result != VK_SUCCESS) {
		failed(result);
		patching.set_layout = VK_NULL_HANDLE;
		VkDumpNote("*** ShaderRegex: no descriptor set layout could be made for the patched shaders\n");
		return false;
	}

	patching.pool_sizes.clear();
	if (counts[0])
		patching.pool_sizes.push_back({ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, counts[0] * SETS_PER_POOL });
	if (counts[1])
		patching.pool_sizes.push_back({ VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, counts[1] * SETS_PER_POOL });
	if (counts[2])
		patching.pool_sizes.push_back({ VK_DESCRIPTOR_TYPE_SAMPLER, counts[2] * SETS_PER_POOL });
	if (counts[3])
		patching.pool_sizes.push_back({ VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, counts[3] * SETS_PER_POOL });
	if (counts[4])
		patching.pool_sizes.push_back({ VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, counts[4] * SETS_PER_POOL });
	patching.retry.reset();
	return true;
}

// The game's pipeline layout with the set of the patched shaders after its own,
// and the number of that
static bool extended_layout(VkPipelineLayout game, VkPipelineLayout *layout, uint32_t *set)
{
	VkPipelineLayoutCreateInfo info = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
	std::vector<VkDescriptorSetLayout> sets;
	VkPipelineLayout made = VK_NULL_HANDLE;
	GameLayout known;
	bool found, alive = true;

	AcquireSRWLockShared(&registry_lock);
	auto entry = game_layouts.find(game);
	found = entry != game_layouts.end();
	if (found)
		known = entry->second;
	ReleaseSRWLockShared(&registry_lock);
	if (!found)
		return false;
	*set = (uint32_t)known.sets.size();
	if (known.generation == patch_generation && (!known.retry || !known.retry->claim())) {
		*layout = known.extended;
		return !!known.extended;
	}

	sets = known.sets;
	sets.push_back(patching.set_layout);
	info.flags = known.flags;
	info.setLayoutCount = (uint32_t)sets.size();
	info.pSetLayouts = sets.data();
	info.pushConstantRangeCount = (uint32_t)known.push.size();
	info.pPushConstantRanges = known.push.data();
	VkResult result = VK_ERROR_FEATURE_NOT_PRESENT;
	if (sets.size() <= device_limits.maxBoundDescriptorSets) {
		// The game's layouts may only be destroyed past this
		AcquireSRWLockShared(&descriptor_lock);
		for (VkDescriptorSetLayout handle : known.sets)
			alive &= !handle || !!set_layouts.count(handle);
		if (alive)
			result = api.CreatePipelineLayout(mods_device, &info, NULL, &made);
		if (result != VK_SUCCESS)
			made = VK_NULL_HANDLE;
		ReleaseSRWLockShared(&descriptor_lock);
	}
	if (!made) {
		static bool noted;

		if (!noted) {
			noted = true;
			VkDumpNote("*** ShaderRegex: no pipeline layout could be made with a set after the %u of the game's (%u can be bound)%s\n",
				*set, device_limits.maxBoundDescriptorSets, alive ? "" : ", one of its set layouts is gone");
		}
	}

	AcquireSRWLockExclusive(&registry_lock);
	entry = game_layouts.find(game);
	if (entry != game_layouts.end() && (entry->second.generation != patch_generation || entry->second.retry)) {
		auto &retry = entry->second.retry;
		if (made)
			retry.reset();
		else {
			if (!retry)
				retry = std::make_shared<ShaderRecovery::Ticket>(shader_recovery);
			retry->fail(creation_failure(result));
		}
		retire_object(VK_OBJECT_TYPE_PIPELINE_LAYOUT, (uint64_t)entry->second.extended);
		entry->second.extended = made;
		entry->second.generation = patch_generation;
	} else if (entry != game_layouts.end()) {
		retire_object(VK_OBJECT_TYPE_PIPELINE_LAYOUT, (uint64_t)made);
		made = entry->second.extended;
	} else {
		retire_object(VK_OBJECT_TYPE_PIPELINE_LAYOUT, (uint64_t)made);
		made = VK_NULL_HANDLE;
	}
	ReleaseSRWLockExclusive(&registry_lock);
	*layout = made;
	return !!made;
}

// The pipeline of the draw with the patched shaders, those of the stages in
// that mask, none while it is being made or if it could not be
static VkPipeline patched_variant(Pipeline *pipeline, const ModDrawBatch *draw, const std::shared_ptr<PatchedShader> *shaders,
		UINT patched, VkPipelineLayout layout, uint32_t set, bool *pending)
{
	UINT64 layout_id = draw->input_layout ? draw->input_layout->mId : 0;
	UINT generation = patch_generation;
	std::shared_ptr<PipelineRecipe> recipe;
	PipelineVariant placeholder = {};
	bool found = false;
	PatchJob job = {};

	const auto materials = (patched & 1u << DX12_STAGE_PS) ? shaders[DX12_STAGE_PS]->materials : MaterialSlots{};
	*pending = false;
	auto matches = [&](const PipelineVariant &variant) {
		return variant.patched == patched && variant.original_layout == (set == UINT_MAX) && variant.materials == materials && variant.generation == generation && variant.layout == layout_id
			&& variant.blend == draw->blend && !memcmp(variant.strides, draw->strides, sizeof(variant.strides));
	};

	AcquireSRWLockShared(&registry_lock);
	for (const PipelineVariant &variant : pipeline->variants) {
		if (matches(variant)) {
			placeholder = variant;
			found = true;
			break;
		}
	}
	ReleaseSRWLockShared(&registry_lock);
	if (found && (placeholder.pending || !placeholder.retry)) {
		*pending = placeholder.pending;
		return placeholder.pipeline;
	}

	AcquireSRWLockExclusive(&registry_lock);
	recipe = pipeline->recipe;
	auto existing = std::ranges::find_if(pipeline->variants, matches);
	found = existing != pipeline->variants.end();
	if (found) {
		placeholder = *existing;
		if (recipe && !existing->pending && existing->retry && existing->retry->claim()) {
			ShaderStats::retries.add();
			existing->pending = true;
			job.clean = existing->retry->failure == ShaderRecovery::Failure::Unknown;
			found = false;
		}
	} else if (recipe) {
		placeholder.layout = layout_id;
		placeholder.blend = draw->blend;
		memcpy(placeholder.strides, draw->strides, sizeof(placeholder.strides));
		placeholder.patched = patched;
		placeholder.original_layout = set == UINT_MAX;
		placeholder.materials = materials;
		placeholder.pending = true;
		placeholder.generation = generation;
		pipeline->variants.push_back(placeholder);
	}
	ReleaseSRWLockExclusive(&registry_lock);
	if (found || !recipe) {
		*pending = found && placeholder.pending;
		return placeholder.pipeline;
	}

	job.generation = generation;
	job.recovery = shader_recovery;
	job.stage = std::countr_zero(patched);
	job.hash = pipeline->shaders[job.stage];
	for (size_t i = 0; i < job.programs.size(); ++i)
		if (patched & (1u << i))
			job.programs[i] = shaders[i];
	job.patched = patched;
	job.pipeline = pipeline;
	job.recipe = recipe;
	job.layout_id = layout_id;
	job.blend = draw->blend;
	job.vertex_input = draw->input_layout || memcmp(draw->strides, pipeline->vb_strides, sizeof(draw->strides));
	job.has_elements = !!draw->input_layout;
	if (draw->input_layout)
		job.elements = input_elements(draw->input_layout);
	memcpy(job.strides, draw->strides, sizeof(job.strides));
	job.layout = layout;
	job.set = set;
	AcquireSRWLockExclusive(&patch_lock);
	*pending = queue_patch_job(std::move(job));
	ReleaseSRWLockExclusive(&patch_lock);
	if (!*pending) {
		AcquireSRWLockExclusive(&registry_lock);
		if (pipeline->recipe == recipe) {
			auto failed = std::ranges::find_if(pipeline->variants, matches);
			if (failed != pipeline->variants.end()) {
				failed->pending = false;
				if (!failed->retry)
					failed->retry = std::make_shared<ShaderRecovery::Ticket>(shader_recovery);
				failed->retry->fail(ShaderRecovery::Failure::Transient);
			}
		}
		ReleaseSRWLockExclusive(&registry_lock);
		InterlockedIncrement(&patch_pipelines_failed);
	}
	return VK_NULL_HANDLE;
}

struct PatchBuffer {
	uint32_t binding;
	VkFormat format;
	ModBuffer data;
	VkDescriptorType type = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
	auto operator<=>(const PatchBuffer &) const = default;
};

struct PatchSetKey {
	VkBuffer ini;
	std::vector<std::pair<uint32_t, VkImageView>> images;
	std::vector<PatchBuffer> buffers;
	auto operator<=>(const PatchSetKey &) const = default;
};
static PatchSetKey patch_bindings;
static struct {
	UINT frame;
	VkDeviceSize offset;
	std::vector<BYTE> values;
	TextureSlots missing_alpha;
} patch_params;

struct PatchSet {
	VkDescriptorSet set;
	UINT used_frame;
	std::vector<VkBufferView> views;
};

static std::map<PatchSetKey, PatchSet> patch_sets;
static std::vector<VkDescriptorSet> spare_patch_sets;
static std::vector<VkDescriptorPool> patch_pools;

static VkDescriptorSet patch_set(VkDeviceSize ini_bytes)
{
	VkDescriptorPoolCreateInfo pool_info = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
	VkDescriptorSetAllocateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
	VkDescriptorSetLayout layouts[SETS_PER_POOL];
	VkDescriptorSet sets[SETS_PER_POOL];
	VkDescriptorPool pool;
	VkDescriptorSet set;
	UINT i;

	auto found = patch_sets.find(patch_bindings);
	if (found != patch_sets.end()) {
		found->second.used_frame = mods_frame;
		return found->second.set;
	}

	if (spare_patch_sets.empty()) {
		pool_info.maxSets = SETS_PER_POOL;
		pool_info.poolSizeCount = (uint32_t)patching.pool_sizes.size();
		pool_info.pPoolSizes = patching.pool_sizes.data();
		if (api.CreateDescriptorPool(mods_device, &pool_info, NULL, &pool) != VK_SUCCESS)
			return VK_NULL_HANDLE;
		patch_pools.push_back(pool);
		for (i = 0; i < SETS_PER_POOL; i++)
			layouts[i] = patching.set_layout;
		info.descriptorPool = pool;
		info.descriptorSetCount = SETS_PER_POOL;
		info.pSetLayouts = layouts;
		if (api.AllocateDescriptorSets(mods_device, &info, sets) != VK_SUCCESS)
			return VK_NULL_HANDLE;
		spare_patch_sets.assign(sets, sets + SETS_PER_POOL);
	}
	set = spare_patch_sets.back();
	spare_patch_sets.pop_back();

	const auto &[buffer, images, buffers] = patch_bindings;
	VkDescriptorBufferInfo buffer_info = { buffer, 0, ini_bytes };
	std::vector<VkWriteDescriptorSet> writes;
	std::vector<VkDescriptorImageInfo> image_infos;
	std::vector<VkBufferView> views;
	views.reserve(buffers.size());
	writes.reserve(images.size() + buffers.size() + patching.ini_params);
	image_infos.reserve(images.size());
	for (const auto &[binding, format, data, type] : buffers) {
		VkBufferView view = VK_NULL_HANDLE;
		if (data.buffer) {
			VkBufferViewCreateInfo create = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO };
			create.buffer = data.buffer;
			create.format = format;
			create.offset = data.offset;
			create.range = data.range;
			if (api.CreateBufferView(mods_device, &create, nullptr, &view) != VK_SUCCESS) {
				for (auto made : views)
					api.DestroyBufferView(mods_device, made, nullptr);
				spare_patch_sets.push_back(set);
				return VK_NULL_HANDLE;
			}
		}
		auto &write = writes.emplace_back();
		write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write.dstSet = set;
		write.dstBinding = binding;
		write.descriptorCount = 1;
		write.descriptorType = type;
		write.pTexelBufferView = &views.emplace_back(view);
	}
	if (patching.ini_params) {
		auto &write = writes.emplace_back();
		write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write.dstSet = set;
		write.dstBinding = SpirvPatchBinding({ SpirvDeclarationKind::INI_PARAMS, 0 });
		write.descriptorCount = 1;
		write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		write.pBufferInfo = &buffer_info;
	}
	for (const auto &[binding, view] : images) {
		image_infos.push_back({ VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL });
		auto &write = writes.emplace_back();
		write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		write.dstSet = set;
		write.dstBinding = binding;
		write.descriptorCount = 1;
		write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		write.pImageInfo = &image_infos.back();
	}
	api.UpdateDescriptorSets(mods_device, (uint32_t)writes.size(), writes.data(), 0, NULL);

	patch_sets.emplace(patch_bindings, PatchSet{ set, mods_frame, std::move(views) });
	return set;
}

// Those the command buffers that were recorded with them are taken to be done
// with, and those referencing a buffer that is going away
static void release_patch_sets(VkBuffer gone)
{
	UINT frame = mods_frame;

	for (auto i = patch_sets.begin(); i != patch_sets.end();) {
		const auto &key = i->first;
		if (gone ? key.ini != gone && std::ranges::none_of(key.buffers, [&](const auto &b) { return b.data.buffer == gone; })
		         : frame - i->second.used_frame <= MIRROR_KEEP_FRAMES || !reusable(i->second.used_frame)) {
			++i;
			continue;
		}
		for (auto view : i->second.views)
			api.DestroyBufferView(mods_device, view, nullptr);
		spare_patch_sets.push_back(i->second.set);
		i = patch_sets.erase(i);
	}
}

// What was made for the ShaderRegex sections there were, which the command
// buffers of the frame may have been recorded with
static void retire_patching(bool reuse = false)
{
	AcquireSRWLockExclusive(&patch_lock);
	++patch_generation;
	patch_jobs.clear();
	std::erase_if(patched_shaders, [&](auto &item) {
		auto &program = *item.second;
		program.linking = false;
		if (reuse && program.state != PATCH_PENDING)
			return false;
		program.retired = true;
		return true;
	});
	ReleaseSRWLockExclusive(&patch_lock);
	AcquireSRWLockExclusive(&registry_lock);
	for (auto &[pipeline, shader] : compute_pipelines) {
		if (shader.variant)
			retire_object(VK_OBJECT_TYPE_PIPELINE, (uint64_t)std::exchange(shader.variant, VK_NULL_HANDLE));
		shader.attempted = false;
	}
	for (auto &[hash, layout] : shader_layouts)
		for (auto &plan : layout->patch_plans)
			plan.reset();
	for (auto &entry : pipelines) {
		std::erase_if(entry.second->variants, [&](PipelineVariant &variant) {
			if (!variant.patched)
				return false;
			if (reuse && !variant.pending) {
				variant.generation = patch_generation;
				return false;
			}
			retire_object(VK_OBJECT_TYPE_PIPELINE, (uint64_t)variant.pipeline);
			return true;
		});
	}
	for (auto &[handle, layout] : game_layouts) {
		if (reuse && layout.generation) {
			layout.generation = patch_generation;
			continue;
		}
		retire_object(VK_OBJECT_TYPE_PIPELINE_LAYOUT, (uint64_t)layout.extended);
		layout.extended = VK_NULL_HANDLE;
		layout.retry.reset();
		layout.generation = 0;
	}
	if (reuse) {
		ReleaseSRWLockExclusive(&registry_lock);
		return;
	}
	for (VkDescriptorPool pool : patch_pools)
		retire_object(VK_OBJECT_TYPE_DESCRIPTOR_POOL, (uint64_t)pool);
	for (const auto &[key, set] : patch_sets)
		for (auto view : set.views)
			retire_object(VK_OBJECT_TYPE_BUFFER_VIEW, (uint64_t)view);
	retire_object(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT, (uint64_t)patching.set_layout);
	ReleaseSRWLockExclusive(&registry_lock);

	patch_pools.clear();
	patch_sets.clear();
	patch_bindings = {};
	patch_params = {};
	spare_patch_sets.clear();
	patching.set_layout = VK_NULL_HANDLE;
	patching.pool_sizes.clear();
	patching.retry.reset();
}

static void destroy_retired_objects(bool all)
{
	// A pipeline being made may still use a retired layout: a finished frame
	// says nothing of that, so wait for a frame with no pipeline being made.
	// With all, the caller holds the lock already.
	if (!all && !TryAcquireSRWLockExclusive(&vk_variant_build_lock))
		return;
	AcquireSRWLockExclusive(&registry_lock);
	for (size_t i = 0; i < retired_objects.size();) {
		const RetiredObject &retired = retired_objects[i];

		if (!all && !reusable(retired.frame)) {
			i++;
			continue;
		}
		switch (retired.type) {
			case VK_OBJECT_TYPE_PIPELINE:
				api.DestroyPipeline(mods_device, (VkPipeline)retired.handle, NULL);
				break;
			case VK_OBJECT_TYPE_PIPELINE_LAYOUT:
				api.DestroyPipelineLayout(mods_device, (VkPipelineLayout)retired.handle, NULL);
				break;
			case VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT:
				api.DestroyDescriptorSetLayout(mods_device, (VkDescriptorSetLayout)retired.handle, NULL);
				break;
			case VK_OBJECT_TYPE_DESCRIPTOR_POOL:
				api.DestroyDescriptorPool(mods_device, (VkDescriptorPool)retired.handle, NULL);
				break;
			case VK_OBJECT_TYPE_BUFFER_VIEW:
				api.DestroyBufferView(mods_device, (VkBufferView)retired.handle, nullptr);
				break;
		}
		retired_objects[i] = retired_objects.back();
		retired_objects.pop_back();
	}
	ReleaseSRWLockExclusive(&registry_lock);
	if (!all)
		ReleaseSRWLockExclusive(&vk_variant_build_lock);
}

// The device goes, with the lock of dx12/Bridge.h and vk_variant_build_lock held
static void forget_patching()
{
	retire_patching();
	patching.pending_links.clear();
	patching.read = false;
	destroy_retired_objects(true);
	if (patch_sampler)
		api.DestroySampler(mods_device, patch_sampler, NULL);
	patch_sampler = VK_NULL_HANDLE;
	AcquireSRWLockExclusive(&registry_lock);
	game_layouts.clear();
	ReleaseSRWLockExclusive(&registry_lock);
}

void VkModsNullDescriptor(VkDevice device)
{
	Dx12ShimLock();
	if (device == mods_device)
		null_descriptor = true;
	Dx12ShimUnlock();
}

// The sections there are now, with the lock of dx12/Bridge.h held
static void patching_reloaded()
{
	static uint32_t rules_hash;
	static int ini_register;
	static bool fingerprint_rules;
	static std::vector<std::pair<std::wstring, uint32_t>> previous;
	std::vector<std::pair<std::wstring, uint32_t>> current;
	for (const auto &[name, group] : shader_regex_groups)
		current.emplace_back(name, group.text_hash);
	const bool fingerprints = ShaderRecords::enabled.load();
	const bool reuse = patching.read && !fingerprint_rules && !fingerprints && rules_hash == shader_regex_hash &&
		previous == current && ini_register == G->IniParamsReg && patching.ini_param_count == (std::max)(size_t(1), G->iniParams.size());
	retire_patching(reuse);
	previous = std::move(current);
	fingerprint_rules = fingerprints;
	rules_hash = shader_regex_hash;
	ini_register = G->IniParamsReg;

	patching.read = true;
	patching.any = false;
	patching.callback_groups.clear();
	patching.pending_links.clear();
	patching.declarations.clear();
	patching.declaration_stages.clear();
	memset(patching.textures, 0, sizeof(patching.textures));
	memset(patching.always, 0, sizeof(patching.always));
	patching.ini_params = false;
	patching.load_alpha = {};
	VkConvertShaderRegexGroups();
	for (int stage = 0; stage < DX12_STAGE_COUNT; ++stage)
		patching.rules[stage] = std::make_shared<const SpirvPatchCandidates>(SpirvStageGroups(dx12_stage_names[stage]));
	std::vector<const ShaderRegexGroup*> spirv_groups;
	for (const ShaderRegexGroups *groups : { &shader_regex_groups, &vk_converted_regex_groups }) {
		for (const auto &entry : *groups) {
			const auto &group = entry.second;
			if (group.spirv() && group.projection) {
				if (group.projection->providers.empty())
					continue;
				spirv_groups.insert(spirv_groups.end(), group.projection->providers.begin(), group.projection->providers.end());
			}
			if (group.spirv() || groups == &vk_converted_regex_groups)
				spirv_groups.push_back(&group);
		}
	}
	for (const ShaderRegexGroup *spirv_group : spirv_groups) {
		const ShaderRegexGroup &group = *spirv_group;
		auto has_callbacks = [](const ShaderRegexGroup *source) {
			return shader_regex_groups.at(source->ini_section).has_callbacks();
		};
		if (((group.translated || group.inference || group.fingerprint) && has_callbacks(&group)) ||
		    (group.projection && std::ranges::any_of(group.projection->providers, has_callbacks)))
			patching.callback_groups.push_back(group.inference ? &shader_regex_groups.at(group.ini_section) : &group);
		VkShaderStageFlags stage_flags = 0;
		bool textures = false;
		int stages = 0;

		patching.any = true;
		for (int stage : patch_stages) {
			if (std::any_of(group.shader_models.begin(), group.shader_models.end(), [&](const std::string &model) {
					return !model.compare(0, 3, std::string(dx12_stage_names[stage]) + "_"); })) {
				stages |= 1 << stage;
				stage_flags |= stage == DX12_STAGE_VS ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
			}
		}
		auto add_binding = [&](const SpirvDeclaration &declaration) {
			auto found = std::ranges::find(patching.declarations, declaration);
			if (found == patching.declarations.end()) {
				patching.declarations.push_back(declaration);
				patching.declaration_stages.push_back(stage_flags);
			} else {
				patching.declaration_stages[found - patching.declarations.begin()] |= stage_flags;
			}
			patching.ini_params |= declaration.kind == SpirvDeclarationKind::INI_PARAMS;
		};
		TextureSlots slots;
		SpirvCollectLoadAlphaSlots(group, slots);
		if (slots.any()) {
			patching.load_alpha.words[0] |= slots.words[0];
			patching.load_alpha.words[1] |= slots.words[1];
			add_binding({SpirvDeclarationKind::INI_PARAMS, unsigned(G->IniParamsReg)});
		}
		for (const SpirvDeclaration &declaration : group.spirv_declarations) {
			add_binding(declaration);
			if (declaration.srv()) {
				textures = true;
				for (int stage : patch_stages) {
					if (!group.spirv_material_slot && (stages & 1 << stage))
						patching.textures[stage][declaration.reg / 32] |= 1u << (declaration.reg % 32);
				}
			}
		}
		for (int stage : patch_stages)
			patching.always[stage] |= (!textures || group.translated || group.projection || group.inference) && (stages & 1 << stage);
	}
	// In the order of their bindings, with the stages of each
	std::vector<size_t> order(patching.declarations.size());
	std::vector<SpirvDeclaration> declarations;
	std::vector<VkShaderStageFlags> declaration_stages;
	for (size_t i = 0; i < order.size(); i++)
		order[i] = i;
	std::sort(order.begin(), order.end(), [](size_t a, size_t b) {
		return SpirvPatchBinding(patching.declarations[a]) < SpirvPatchBinding(patching.declarations[b]); });
	for (size_t i : order) {
		declarations.push_back(patching.declarations[i]);
		// Of sections only for stages that are not patched, read by none
		declaration_stages.push_back(patching.declaration_stages[i] ? patching.declaration_stages[i] : VK_SHADER_STAGE_FRAGMENT_BIT);
	}
	patching.declarations.swap(declarations);
	patching.declaration_stages.swap(declaration_stages);
	patching.ini_param_count = (unsigned)max(G->iniParams.size(), (size_t)1);

	if (ShaderRecords::fixes)
		patching.any = true;
	if (patching.any && !SpirvToolsAvailable()) {
		patching.any = false;
		return;
	}
	if (patching.ini_params && mods_device && patching.uniform_bytes() > device_limits.maxUniformBufferRange) {
		VkDumpNote("*** ShaderRegex: there are %u IniParams, more than a uniform buffer of this device can hold for the patched "
			"shaders: none are patched\n", patching.ini_param_count);
		patching.any = false;
	}
	patch_config = custom_shaders_generation.load();
}

static bool bind_patch_buffer(const ShimView &view, PatchBuffer &bound)
{
	if (view.desc12.srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER)
		return false;
	switch (view.format) {
	case DXGI_FORMAT_R32_FLOAT:
	case DXGI_FORMAT_R32G32_FLOAT:
	case DXGI_FORMAT_R32G32B32A32_FLOAT:
	case DXGI_FORMAT_R16_FLOAT:
	case DXGI_FORMAT_R16G16_FLOAT:
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
		break;
	default:
		return false;
	}
	const auto &srv = view.desc12.srv.Buffer;
	const auto stride = dxgi_format_size(view.format);
	const auto count = view.resource->byte_width / stride;
	if (!srv.NumElements || srv.NumElements > device_limits.maxTexelBufferElements ||
	    srv.FirstElement >= count || srv.NumElements > count - srv.FirstElement)
		return false;
	const auto bytes = VkDeviceSize(srv.NumElements) * stride;
	bound.format = vk_format(view.format);
	// A published game buffer may lack UNIFORM_TEXEL_BUFFER usage. Copy the view range
	// into the same frame-local allocations used for other mod resources.
	return bring_buffer_copy(view.resource, srv.FirstElement * stride, bytes, bytes, &bound.data) &&
		bound.data.offset % device_limits.minTexelBufferOffsetAlignment == 0;
}

static bool bind_raw_buffer(const ShimView *view, PatchBuffer &bound, VkRenderPass &load)
{
	const bool writable = bound.type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
	if (writable && !fragment_stores)
		return false;
	if (!view)
		return null_descriptor;
	UINT64 first;
	UINT count;
	if (!view->raw_words(first, count) || count > device_limits.maxTexelBufferElements)
		return false;
	auto *resource = view->resource;
	const auto found = mirrors.find(resource);
	if (!writable && (found == mirrors.end() || !found->second.writable || found->second.version != resource->version))
		return bring_buffer_copy(resource, first * 4, count * 4, count * 4, &bound.data) &&
			bound.data.offset % device_limits.minTexelBufferOffsetAlignment == 0;
	if (scope->state.restart_disabled)
		return false;
	auto pass = render_passes.find(scope->state.pass.renderPass);
	if (pass == render_passes.end() || !(load = pass->second.load_pass()) ||
	    (first * 4) % device_limits.minTexelBufferOffsetAlignment || !ShimUploadShadow(resource, 0, UINT64_MAX))
		return false;
	auto *mirror = mirror_of(static_cast<ShimBuffer*>(view->resource11), true);
	if (!mirror || first * 4 + count * 4 > mirror->size)
		return false;
	bound.data = {mirror->buffer, first * 4, count * 4};
	return true;
}

// The draw with the game's vertex and pixel shaders as the ShaderRegex
// sections patch them, where the mod has set a texture for one of the stage
// or a section for it declares none, once they are ready. As it was
// otherwise.
static void patch_for_mod(const ShimState *mod, ModDrawBatch *draw)
{
	static const int supplying_stages[] = { DX12_STAGE_PS, DX12_STAGE_VS };
	const ID3D11ShaderResourceView *ini_params = dx12_shim->hacker_device->mIniResourceView;
	const CmdState *game = &scope->state;
	Pipeline *pipeline = game->pipeline;
	std::shared_ptr<PatchedShader> patched[DX12_STAGE_COUNT];
	VkPipelineLayout layout;
	VkPipeline made;
	VkDeviceSize ini_bytes = 0;
	uint32_t set;
	bool counted = false, shader_pending = false, pending;
	UINT stages = 0, word;

	if (!patching.any || !shader_recovery || shader_recovery->lost)
		return;
	for (int stage : patch_stages) {
		const ShimStageState *state = &mod->stages[stage];
		LONG ready;

		if (!pipeline->shaders[stage] || !pipeline->layouts[stage])
			continue;
		const auto materials = stage == DX12_STAGE_PS ? ActiveMaterialSlots(*state) : MaterialSlots{};
		bool by_texture = materials.any();
		for (word = 0; word < ARRAYSIZE(patching.textures[stage]) && !by_texture; word++) {
			unsigned long slot;

			for (UINT bits = state->srv_mask[word] & patching.textures[stage][word]; _BitScanForward(&slot, bits) && !by_texture; bits &= bits - 1)
				by_texture = state->srvs[word * 32 + slot] != ini_params && ShimViewOf(state->srvs[word * 32 + slot]);
		}
		if (!by_texture && !patching.always[stage] && !(pipeline->fix_stages & (1u << stage)))
			continue;

		patched[stage] = patched_shader(pipeline->shaders[stage], stage, pipeline->entries[stage], pipeline->layouts[stage], materials);
		ready = patched[stage] ? patched[stage]->state.load() : PATCH_NO_MATCH;
		if (ready == PATCH_WAITING || (patched[stage] && patched[stage]->linking && ready == PATCH_READY)) {
			draw->fallback = "shader retry or link pending";
			ShaderStats::pending_draws.add(draw->draw_count);
			return;
		}
		if (ready == PATCH_READY)
			ShaderStats::selections.add();
		shader_pending |= ready == PATCH_PENDING;
		if (ready == PATCH_READY || ready == PATCH_PENDING)
			stages |= 1u << stage;
		// Every draw wants a stage a section declares no texture for: of
		// those only the draws with a shader it patches count
		counted |= by_texture || ready == PATCH_PENDING || ready == PATCH_READY;
	}
	if (!counted)
		return;
	stats.patch_wanted += draw->draw_count;
	if (shader_pending) {
		draw->fallback = "shader pending";
		if (G->shader_precompile_limit && patch_set_layout() && extended_layout(pipeline->pipeline_layout, &layout, &set))
			patched_variant(pipeline, draw, patched, stages, layout, set, &pending);
		ShaderStats::pending_draws.add(draw->draw_count);
		stats.patch_shader_pending += draw->draw_count;
		return;
	}
	if (!stages) {
		stats.patch_impossible += draw->draw_count;
		return;
	}

	draw->fallback = "patch bindings unavailable";
	// Textures share a binding across stages, with the pixel shader taking precedence.
	// Buffer views belong to the stage that supplied them.
	auto &[ini_buffer, images, texels] = patch_bindings;
	images.clear();
	texels.clear();
	std::array<uint8_t, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> supplied{};
	TextureSlots missing_alpha;
	bool reads_params = false;
	VkRenderPass load_pass = VK_NULL_HANDLE;
	for (int stage : supplying_stages) {
		if (!(stages & 1u << stage))
			continue;
		const auto &state = mod->stages[stage];
		for (const auto &declaration : patched[stage]->patched.declarations) {
			reads_params |= declaration.kind == SpirvDeclarationKind::INI_PARAMS;
			const auto slot = declaration.reg;
			if (declaration.kind == SpirvDeclarationKind::RAW_UAV_READ || declaration.kind == SpirvDeclarationKind::RAW_UAV_WRITE) {
				auto *view = ShimViewOf(mod->om_uavs[slot]);
				auto &bound = texels.emplace_back();
				bound.binding = SpirvPatchBinding(declaration);
				bound.format = VK_FORMAT_R32_UINT;
				if (declaration.kind == SpirvDeclarationKind::RAW_UAV_WRITE)
					bound.type = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
				if (!bind_raw_buffer(view, bound, load_pass)) {
					stats.patch_impossible += draw->draw_count;
					return;
				}
				continue;
			}
			if (!declaration.srv())
				continue;
			draw->required[stage].include(slot);
			if (slot < pipeline->layouts[stage]->views.size()) {
				stats.patch_impossible += draw->draw_count;
				return;
			}
			auto *view = (state.srv_mask[slot / 32] & 1u << (slot % 32)) && state.srvs[slot] != ini_params
				? ShimViewOf(state.srvs[slot]) : nullptr;
			if (declaration.kind == SpirvDeclarationKind::FLOAT_BUFFER) {
				PatchBuffer &bound = texels.emplace_back();
				bound.binding = SpirvPatchBinding(declaration, stage == DX12_STAGE_VS);
				if (view)
					draw->supplied[stage].include(slot);
				if (view ? !bind_patch_buffer(*view, bound) : !null_descriptor) {
					stats.patch_impossible += draw->draw_count;
					return;
				}
				continue;
			}
			const uint8_t kind = uint8_t(declaration.kind) + 1;
			if (supplied[slot] == kind) {
				if (draw->supplied[DX12_STAGE_PS].contains(slot))
					draw->supplied[stage].include(slot);
				continue;
			}
			if (supplied[slot]) {
				stats.patch_impossible += draw->draw_count;
				return;
			}
			supplied[slot] = kind;
			const bool cube = declaration.kind == SpirvDeclarationKind::TEXTURECUBE;
			const bool array = declaration.kind == SpirvDeclarationKind::TEXTURE2DARRAY;
			const SpirvBinding texture_slot{.kind = SPIRV_TEXTURE, .read_only = true, .dim = cube ? 3u : 1u, .arrayed = array};
			if (view && (cube || array) && view->desc12.srv.ViewDimension !=
			    (cube ? D3D12_SRV_DIMENSION_TEXTURECUBE : D3D12_SRV_DIMENSION_TEXTURE2DARRAY)) {
				stats.patch_impossible += draw->draw_count;
				return;
			}
			auto image = view ? bring_texture(view, &texture_slot) : VK_NULL_HANDLE;
			if (view && !image) {
				stats.patch_texture_pending += draw->draw_count;
				return;
			}
			if (!image && !null_descriptor) {
				stats.patch_impossible += draw->draw_count;
				return;
			}
			if (view && patching.load_alpha.contains(slot) &&
			    !DirectX::HasAlpha(view->format == DXGI_FORMAT_UNKNOWN ? view->resource->desc.Format : view->format))
				missing_alpha.include(slot);
			if (image)
				draw->supplied[stage].include(slot);
			images.emplace_back(SpirvPatchBinding(declaration), image);
		}
	}

	if (!patch_set_layout() || !extended_layout(pipeline->pipeline_layout, &layout, &set)) {
		draw->fallback = "patch layout unavailable";
		stats.patch_impossible += draw->draw_count;
		return;
	}
	made = patched_variant(pipeline, draw, patched, stages, layout, set, &pending);
	if (!made) {
		draw->fallback = pending ? "pipeline pending" : "pipeline unavailable";
		if (pending)
			ShaderStats::pending_draws.add(draw->draw_count);
		(pending ? stats.patch_pipeline_pending : stats.patch_impossible) += draw->draw_count;
		return;
	}

	if (patching.ini_params) {
		ini_bytes = patching.uniform_bytes();
		const size_t have = min(G->iniParams.size(), (size_t)patching.ini_param_count) * sizeof(DirectX::XMFLOAT4);
		// Compare ordinary CPU memory, never the write-combined transient mapping.
		if (!ini_buffer || patch_params.frame != mods_frame || patch_params.missing_alpha != missing_alpha || (reads_params &&
		    (patch_params.values.size() != have || (have && memcmp(patch_params.values.data(), G->iniParams.data(), have))))) {
			VkBuffer buffer;
			VkDeviceSize offset;
			auto *data = transient_bytes(ini_bytes, ini_bytes, &buffer, &offset);
			if (!data || offset > UINT32_MAX) {
				stats.patch_impossible += draw->draw_count;
				return;
			}
			patch_params.values.resize(have);
			if (have) {
				memcpy(patch_params.values.data(), G->iniParams.data(), have);
				memcpy(data, patch_params.values.data(), have);
			}
			const auto param_bytes = patching.ini_param_count * sizeof(DirectX::XMFLOAT4);
			memset(data + have, 0, param_bytes - have);
			if (patching.load_alpha.any()) {
				static_assert(sizeof(TextureSlots) == sizeof(DirectX::XMFLOAT4));
				memcpy(data + param_bytes, &missing_alpha, sizeof(missing_alpha));
				patch_params.missing_alpha = missing_alpha;
			}
			ini_buffer = buffer;
			patch_params.frame = mods_frame;
			patch_params.offset = offset;
		}
	}
	draw->patch_set = patch_set(ini_bytes);
	if (!draw->patch_set) {
		stats.patch_impossible += draw->draw_count;
		return;
	}
	draw->fallback = "";
	for (int stage : patch_stages)
		if (stages & (1u << stage))
			draw->effective[stage] = patched[stage]->identity;
	draw->pipeline = made;
	draw->patch_slot = set;
	draw->patch_offset = (uint32_t)patch_params.offset;
	draw->patch_dynamic = patching.ini_params;
	draw->patch_layout = layout;
	draw->load_pass = load_pass;
	stats.patch_drawn += draw->draw_count;
}

static void begin_material_callbacks(MaterialDrawCallbacks &callbacks, DrawCallInfo &info, const ShimState &mod)
{
	if (!patching.any || !MaterialCallbacksPending())
		return;
	const auto &pipeline = *scope->state.pipeline;
	const auto *layout = pipeline.layouts[DX12_STAGE_PS];
	if (!layout || layout->single_entry.empty())
		return;
	const auto materials = ActiveMaterialSlots(mod.stages[DX12_STAGE_PS]);
	if (!materials.count)
		return;
	const auto hash = pipeline.shaders[DX12_STAGE_PS];
	ShaderStats::callback_evaluations.add();
	auto variant = patched_shader(hash, DX12_STAGE_PS, layout->single_entry, layout, materials);
	if (!variant || variant->state != PATCH_READY)
		return;
	auto base = patched_shader(hash, DX12_STAGE_PS, layout->single_entry, layout, {});
	if (base && (base->linking || (base->state != PATCH_READY && base->state != PATCH_NO_MATCH)))
		return;
	auto &plan = layout->patch_plans[DX12_STAGE_PS]->callbacks;
	callbacks.begin(info, plan, base, variant, base ? std::span(base->patched.groups) : std::span<std::wstring>{},
		variant->patched.groups);
}

void VkScopeDraw(bool indexed, std::span<const ModDraw> draws)
{
	ShaderStats::mod_batches.add();
	Profiling::Spike::Scope spike(Profiling::Spike::VK_MOD_BINDINGS);
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_VK_MOD_BINDINGS);
	const ShimState *mod = dx12_shim->shim_context->mState;
	Timed timed(TIMED_MOD_DRAWS);
	stats.mod_draws += (UINT)draws.size();
	if (mod->stages[DX12_STAGE_VS].shader && mod->stages[DX12_STAGE_PS].shader) {
		for (const auto &draw : draws) {
			if (dx12_shim->shim_context->DrawApart(indexed, draw.count, draw.instances, draw.start, draw.base_vertex, draw.start_instance))
				stats.apart_draws++;
			else
				mod_draw_failed("the mod draws with shaders of its own, which need a target of the game or could not be put together");
		}
		return;
	}
	// D3D11 reads every index as 0 without an index buffer, which draws
	// nothing
	if (indexed && (mod->ib_unbound || (!mod->ib && !scope->state.ib)))
		return;

	// The game's is drawn anyway
	if (scope->mod_draws_failed)
		return;
	if (scope->srv_missing) {
		mod_draw_failed("a buffer of the game the mod asked for could not be shown");
		return;
	}

	auto info = draws.front().call_info(indexed);
	MaterialDrawCallbacks callbacks;
	begin_material_callbacks(callbacks, info, *mod);
	if (info.skip || (indexed && mod->ib_unbound))
		return;
	auto &batch = mod_batches.emplace_back();
	batch.indexed = indexed;
	batch.draw_count = (UINT)draws.size();
	if (!mod_draw_possible(mod) || !bind_for_mod(mod, &batch) || !replace_buffers(mod, &batch)) {
		mod_batches.pop_back();
		return;
	}
	patch_for_mod(mod, &batch);
	auto first = mod_draws.insert(mod_draws.end(), draws.begin(), draws.end());
	if (batch.ib_bytes)
		for (; first != mod_draws.end(); ++first)
			limit_indices(*first, batch);
}

bool VkScopeRegionHash(ID3D11Buffer *buffer, UINT offset, UINT size, uint32_t *hash)
{
	if (!scope)
		return false;
	const auto &state = scope->state;
	if (scope->ib && buffer == scope->ib->object) {
		Timed timed(TIMED_ANSWERS);
		*hash = region_hash(state.ib, scope->ib, state.ib_offset + offset, size, state.index_writes);
		return true;
	}
	for (UINT slot = 0; slot < MAX_VBS; ++slot) {
		auto *binding = scope->vertex_bindings[slot];
		if (!binding || buffer != binding->object)
			continue;
		Timed timed(TIMED_ANSWERS);
		const auto begin = state.vb_offsets[slot] + offset;
		const auto bytes = binding->object->r.desc.Width;
		*hash = begin < bytes ? region_hash(state.vbs[slot], binding, begin, (UINT)min(bytes - begin, size), state.index_writes) : 0;
		return true;
	}
	return false;
}

// What mods record for the game's draws is run by the D3D12 device once it is
// submitted, and the game's submission reading it has the GPU wait for that.
// Submitted only with the game's submission, all of it runs between the game
// handing its work over and the GPU starting on it; submitted while the game
// still records, most of it is done by then.
const UINT64 EARLY_SUBMIT_MS = 2;

// With the lock of dx12/Bridge.h held, between draws
static void submit_early()
{
	static const UINT64 interval = [] {
		LARGE_INTEGER frequency;
		QueryPerformanceFrequency(&frequency);
		return frequency.QuadPart * EARLY_SUBMIT_MS / 1000;
	}();
	static UINT epoch;
	static UINT64 since;
	UINT64 now = ticks();

	if (epoch != dx12_shim_epoch) {
		epoch = dx12_shim_epoch;
		since = now;
		return;
	}
	// The submission would wait for the threads reading shadow pages, see
	// refresh_later
	if (now - since < interval || (refreshing.resource && !refresh_workers_done(0)))
		return;
	Dx12ShimSubmit();
	epoch = dx12_shim_epoch;
	since = now;
}

static std::shared_ptr<CaptureReadback> capture_buffer(VkCommandBuffer cmd, SetBuffer source, uint64_t *bytes = nullptr)
{
	AcquireSRWLockShared(&memory_lock);
	auto it = buffers.find(source.buffer);
	VkDeviceSize size = it != buffers.end() && (it->second.usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT)
		? it->second.size : 0;
	ReleaseSRWLockShared(&memory_lock);
	if (source.offset >= size)
		return {};
	size = (std::min)(size - source.offset, source.range);
	if (bytes)
		*bytes = size;
	VkBuffer dst;
	VkBufferCopy region{source.offset, 0, size};
	auto data = VkCaptureStorage(cmd, size, dst, region.dstOffset);
	if (data)
		api.CmdCopyBuffer(cmd, source.buffer, dst, 1, &region);
	return data;
}

static void capture_image(FrameCapture &session, VkCommandBuffer cmd, GameImage *image, VkImageLayout layout, const std::wstring &binding, VkImageView view = VK_NULL_HANDLE)
{
	auto name = session.Name(binding, image ? image->hash : 0);
	if (!image || !image->transfer_source || layout == VK_IMAGE_LAYOUT_UNDEFINED || image->layers != 1)
		return session.Missing(name, "image layout or transfer access unavailable");

	UINT mip = 0;
	if (view) {
		AcquireSRWLockShared(&image_lock);
		auto it = game_views.find(view);
		mip = it != game_views.end() && it->second->image == image->handle ? it->second->mip : UINT_MAX;
		ReleaseSRWLockShared(&image_lock);
		if (mip >= image->mips)
			return session.Missing(name, "image view unavailable");
	}
	if (!DesktopAnalysis::ReserveResource())
		return;
	const auto &format = *image->format;
	const auto aspects = VkShimImageAspects(format.vk);
	const UINT width = max(image->width >> mip, 1u), height = max(image->height >> mip, 1u);
	size_t pitch = format.block_bytes ? size_t((width + 3) / 4) * format.block_bytes
		: size_t(width) * (aspects & VK_IMAGE_ASPECT_STENCIL_BIT ? 4 : format.texel_bytes);
	size_t bytes = pitch * (format.block_bytes ? (height + 3) / 4 : height);
	VkBuffer dst;
	VkBufferImageCopy copy{};
	auto data = VkCaptureStorage(cmd, bytes, dst, copy.bufferOffset);
	if (!data)
		return session.Missing(name, "readback allocation failed");
	copy.imageExtent = {width, height, 1};
	copy.imageSubresource = {aspects & ~VK_IMAGE_ASPECT_STENCIL_BIT, mip, 0, 1};
	VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	barrier.image = image->handle;
	barrier.subresourceRange = {aspects, mip, 1, 0, 1};
	barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	barrier.oldLayout = layout;
	barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	api.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 0, nullptr, 0, nullptr, 1, &barrier);
	api.CmdCopyImageToBuffer(cmd, image->handle, barrier.newLayout, dst, 1, &copy);
	std::swap(barrier.oldLayout, barrier.newLayout);
	std::swap(barrier.srcAccessMask, barrier.dstAccessMask);
	api.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
		0, 0, nullptr, 0, nullptr, 1, &barrier);
	auto output = format.vk == VK_FORMAT_D32_SFLOAT_S8_UINT ? DXGI_FORMAT_R32_FLOAT : format.dxgi;
	session.Image(name, {output, width, height, pitch}, std::move(data));
}

static void capture_transfers(VkCommandBuffer cmd, auto record)
{
	VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
	barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
	api.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 1, &barrier, 0, nullptr, 0, nullptr);
	record();
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
	api.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
		0, 1, &barrier, 0, nullptr, 0, nullptr);
}

static void capture_pass(FrameCapture &session, auto record)
{
	const auto &state = scope->state;
	auto cmd = scope->cmd;
	auto found = render_passes.find(state.pass.renderPass);
	auto load = !state.restart_disabled && found != render_passes.end() ? found->second.load_pass() : VK_NULL_HANDLE;
	if (!load)
		return session.Missing(session.Name(L"draw"), "render pass cannot be resumed safely");

	api.CmdEndRenderPass(cmd);
	capture_transfers(cmd, [&] { record(found->second); });
	auto begin = state.pass;
	begin.renderPass = load;
	api.CmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
}

void VkScopeDump(FrameCapture &session, ID3D11Resource *resource, const std::wstring &name, UINT stride, UINT offset)
{
	auto &state = scope->state;
	capture_pass(session, [&](const RenderPass &pass) {
		SetBuffer source{};
		if (scope->ib && scope->ib->object == resource)
			source = {state.ib, state.ib_offset, VK_WHOLE_SIZE};
		for (UINT slot = 0; slot < MAX_VBS; ++slot)
			if (auto *vb = scope->vertex_bindings[slot]; vb && vb->object == resource)
				source = {state.vbs[slot], state.vb_offsets[slot], VK_WHOLE_SIZE};
		if (auto it = constants_sources.find(ShimResourceOf(resource)); it != constants_sources.end()) {
			auto &[buffer, start, bytes, step] = it->second.key;
			source = {buffer, start, bytes};
		}
		if (source.buffer && offset < source.range) {
			source.offset += offset;
			source.range -= offset;
			return session.Buffer(name, {CapturedBuffer::Kind::Resource, -1, stride}, capture_buffer(scope->cmd, source));
		}
		for (UINT slot = 0; slot < pass.colors.size(); ++slot) {
			auto *image = scope_attachment(slot, false);
			if (image && image->object == resource)
				return capture_image(session, scope->cmd, image, pass.attachments[pass.colors[slot].attachment].finalLayout, name);
		}
		if (auto *image = scope_attachment(0, true); image && image->object == resource)
			return capture_image(session, scope->cmd, image, pass.attachments[pass.depth->attachment].finalLayout, name);
		for (auto *shader : state.pipeline->layouts) {
			if (!shader)
				continue;
			for (auto &view : shader->views) {
				if (view.kind != SPIRV_TEXTURE && view.kind != SPIRV_TEXTURE_SAMPLER)
					continue;
				auto native = game_texture_view(&view);
				auto *image = game_image(native);
				VkImageLayout layout{};
				if (image && image->object == resource && VkDHashBindingMatches(state.sets[view.set], view.binding, native, &layout))
					return capture_image(session, scope->cmd, image, layout, name, native);
			}
		}
		session.Missing(name, "resource not bound to this render pass");
	});
}

static SetImage capture_bound_image(const BoundSets &state, const SpirvBinding &view)
{
	SetImage bound{};
	AcquireSRWLockShared(&descriptor_lock);
	auto *set = view.set < MAX_SETS ? find_set(state.sets[view.set]) : nullptr;
	if (set && view.binding < set->layout->bindings.size()) {
		auto &binding = set->layout->bindings[view.binding];
		if (binding.image && binding.count == 1 && !binding.update_after_bind)
			bound = set->images[binding.first_image];
	}
	ReleaseSRWLockShared(&descriptor_lock);
	return bound;
}

static void capture_stage(FrameCapture &session, VkCommandBuffer cmd, const BoundSets &state,
		const ShaderLayout &shader, int stage)
{
	using Options = FrameAnalysisOptions;
	using Kind = CapturedBuffer::Kind;
	auto bindings = [&](const std::vector<SpirvBinding> &slots, const wchar_t *type) {
		for (int i = 0; i < int(slots.size()); ++i) {
			auto &view = slots[i];
			wchar_t name[32];
			swprintf_s(name, L"%S-%ls%d", dx12_stage_names[stage], type, i);
			if (view.kind == SPIRV_SSBO || view.kind == SPIRV_UBO) {
				if (!(session.options & Options::FMT_BUF_MASK))
					continue;
				SetBuffer source{};
				int64_t dynamic = -1;
				if (auto why = bound_buffer(&view, &source, &state, &dynamic)) {
					session.Missing(session.Name(name), why);
					continue;
				}
				if (!DesktopAnalysis::ReserveResource())
					continue;
				bool constant = view.kind == SPIRV_UBO;
				if (constant && view.bytes)
					source.range = (std::min)(source.range, VkDeviceSize(view.bytes));
				uint64_t bytes = 0;
				auto data = capture_buffer(cmd, source, &bytes);
				if (auto *batch = DesktopAnalysis::Bindings()) {
					DesktopAnalysis::BufferBinding row{session.frame, session.number,
						std::string(dx12_stage_names[stage]) + "-" + (constant ? "cb" : *type == L'u' ? "u" : "t") + std::to_string(i),
						constant ? "cb" : "ssbo", bytes, 0, source.offset, constant ? 16u : view.stride};
					row.space = view.set;
					row.binding = view.binding;
					row.dynamic_offset = dynamic;
					batch->Add(std::move(row));
				}
				session.Buffer(session.Name(name), {constant ? Kind::Constant : Kind::Resource, i, view.stride}, std::move(data));
			} else {
				auto bound = capture_bound_image(state, view);
				if (bound.view)
					capture_image(session, cmd, game_image(bound.view), bound.layout, name, bound.view);
				else
					session.Missing(session.Name(name), "texture binding unavailable");
			}
		}
	};
	if (session.options & Options::DUMP_CB)
		bindings(shader.cbs, L"cb");
	if (session.options & Options::DUMP_SRV)
		bindings(shader.views, L"t");
	if (session.options & Options::DUMP_RT)
		bindings(shader.outputs, L"u");
}

static void pass_buffer(DesktopAnalysis::PassDraw &draw, std::string slot, const SetBuffer &source)
{
	AcquireSRWLockShared(&memory_lock);
	auto found = buffers.find(source.buffer);
	Buffer buffer = found != buffers.end() ? found->second : Buffer{};
	ReleaseSRWLockShared(&memory_lock);
	if (source.offset >= buffer.size) {
		draw.partial = true;
		return;
	}
	draw.Buffer(std::move(slot), buffer.serial, source.offset, (std::min)(source.range, buffer.size - source.offset));
}

static void pass_image(DesktopAnalysis::PassDraw &draw, std::string slot, VkImageView view)
{
	auto *record = original_texture(view);
	if (!record || record->mip >= 32) {
		draw.partial = true;
		return;
	}
	const auto &desc = record->desc;
	UINT layer = 0;
	if (desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY && desc.Texture2DArray.ArraySize == 1)
		layer = desc.Texture2DArray.FirstArraySlice;
	else if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) {
		draw.partial = true;
		return;
	}
	auto &image = *record->source;
	static uint64_t next_image = 0;
	if (!image.capture_id)
		image.capture_id = ++next_image;
	draw.views.push_back({std::move(slot), image.capture_id, (std::max)(1u, image.width >> record->mip),
		(std::max)(1u, image.height >> record->mip), UINT(desc.Format), 1, record->mip, layer});
}

static void pass_stage(DesktopAnalysis::PassDraw &draw, const BoundSets &state, const ShaderLayout &shader, int stage)
{
	for (auto slots : {&shader.views, &shader.outputs}) {
		for (size_t i = 0; i < slots->size(); ++i) {
			auto &view = (*slots)[i];
			auto slot = std::string(dx12_stage_names[stage]) + (slots == &shader.views ? "-t" : "-u") + std::to_string(i);
			if (view.kind == SPIRV_SSBO) {
				SetBuffer source{};
				if (!bound_buffer(&view, &source, &state))
					pass_buffer(draw, slot, source);
				else
					draw.partial = true;
			} else if (view.kind != SPIRV_UBO)
				pass_image(draw, slot, capture_bound_image(state, view).view);
		}
	}
}

static void pass_graphics(const CmdState &state, bool targets_only)
{
	auto *passes = DesktopAnalysis::Passes();
	auto *row = passes ? passes->Current() : nullptr;
	if (!row)
		return;
	auto &draw = *row;
	draw.partial = targets_only;
	draw.blended = state.pipeline->blended;
	draw.boundary = state.capture_boundary();
	auto pass = render_passes.find(state.pass.renderPass);
	auto fb = framebuffers.find(state.pass.framebuffer);
	if (pass == render_passes.end() || fb == framebuffers.end())
		draw.partial = true;
	else {
		auto target = [&](std::string slot, UINT index) {
			if (index == VK_ATTACHMENT_UNUSED) return;
			if (index < fb->second.size())
				pass_image(draw, std::move(slot), fb->second[index]);
			else
				draw.partial = true;
		};
		const auto &layout = pass->second;
		for (size_t i = 0; i < layout.colors.size(); ++i)
			target("o" + std::to_string(i), layout.colors[i].attachment);
		if (layout.depth)
			target("oD", layout.depth->attachment);
	}
	if (targets_only)
		return;
	for (UINT i = 0; i < MAX_VBS; ++i)
		if ((state.pipeline->vbs & state.vbs_bound & (1u << i)) && state.vbs[i])
			pass_buffer(draw, "vb" + std::to_string(i), {state.vbs[i], state.vb_offsets[i], VK_WHOLE_SIZE});
	for (int stage = 0; stage < DX12_STAGE_CS; ++stage)
		if (auto *shader = state.pipeline->layouts[stage])
			pass_stage(draw, state, *shader, stage);
}

void VkCaptureDispatch(VkCommandBuffer cmd, UINT x, UINT y, UINT z, bool indirect)
{
	// The first native present can enable analysis before graphics recording is active.
	if (!want_all || !draw_path_active)
		return;
	Dx12ShimLock();
	auto &state = *cmd_state(cmd);
	AcquireSRWLockShared(&registry_lock);
	auto found = compute_pipelines.find(state.compute_pipeline);
	UINT64 shaders[DX12_STAGE_COUNT]{};
	UINT64 hash = shaders[DX12_STAGE_CS] = found == compute_pipelines.end() ? 0 : found->second.hash;
	std::string entries[DX12_STAGE_COUNT];
	if (hash)
		entries[DX12_STAGE_CS] = found->second.entry;
	auto layout = shader_layouts.find(hash);
	auto *shader = layout == shader_layouts.end() ? nullptr : layout->second;
	ReleaseSRWLockShared(&registry_lock);
	DrawCallInfo call(indirect ? DrawCall::DispatchIndirect : DrawCall::Dispatch, 0, 0, 0, 0, 0, 0, nullptr, 0, x, y, z);
	auto *session = FrameCapture::RecordIssued("Vulkan", cmd, call, shaders, entries);
	if (!session) {
		Dx12ShimUnlock();
		return;
	}
	if (auto *passes = DesktopAnalysis::Passes()) {
		if (auto *draw = passes->Current()) {
			draw->boundary = state.capture_boundary();
			if (shader && state.compute_sets) {
				draw->partial = false;
				pass_stage(*draw, *state.compute_sets, *shader, DX12_STAGE_CS);
			}
		}
	}
	if (shader && state.compute_sets) {
		capture_transfers(cmd, [&] { capture_stage(*session, cmd, *state.compute_sets, *shader, DX12_STAGE_CS); });
	}
	Dx12ShimUnlock();
}

static void capture_draw(DrawCallInfo call)
{
	call.skip = false;
	using Options = FrameAnalysisOptions;
	using Kind = CapturedBuffer::Kind;
	auto cmd = scope->cmd;
	const auto &state = scope->state;
	auto *pipeline = state.pipeline;
	auto &session = FrameCapture::Begin("Vulkan", cmd, call, pipeline->shaders, false, pipeline->entries);
	pass_graphics(state, false);
	if (G->analyse_fingerprints && session.log) {
		auto *shader = pipeline->layouts[DX12_STAGE_PS];
		for (UINT slot = 0; shader && slot < shader->views.size(); ++slot) {
			auto &view = shader->views[slot];
			if (view.set >= MAX_SETS)
				continue;
			auto set = state.sets[view.set];
			auto image = game_texture_view(&view);
			if (!image) continue;
			DXGI_FORMAT format;
			auto data = VkCaptureFingerprint(cmd, set, view.binding, image, G->dhash_mip_size, format);
			if (data) {
				fprintf(session.log, "       ps-t%u format=%u", slot, format);
				session.Fingerprint(std::move(data));
				fputc('\n', session.log);
			}
		}
	}
	auto options = session.options;
	if (!(options & Options::DUMP_XB_MASK) && !(options & Options::DUMP_SRV) &&
			!(options & Options::DUMP_RT) && !(options & Options::DUMP_DEPTH))
		return;
	capture_pass(session, [&](const RenderPass &pass) {
		D3D11_PRIMITIVE_TOPOLOGY primitive = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
		AcquireSRWLockShared(&registry_lock);
		auto recipe = pipeline->recipe;
		ReleaseSRWLockShared(&registry_lock);
		if (recipe && recipe->info.pInputAssemblyState) {
			auto topology = recipe->info.pInputAssemblyState->topology;
			if (topology <= VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP)
				primitive = D3D11_PRIMITIVE_TOPOLOGY(topology + 1);
		}
		std::vector<D3D11_INPUT_ELEMENT_DESC> elements;
		if ((options & Options::DUMP_VB) && !VkScopeInputElements(&elements))
			elements.clear();
		auto *batch = DesktopAnalysis::Bindings();
		auto layout = batch ? batch->Layout(elements) : 0;
		session.Mesh(call, pipeline->vbs & state.vbs_bound, primitive, elements, [&](const CapturedBuffer &desc) {
			bool ib = desc.kind == Kind::Index;
			auto offset = ib ? state.ib_offset : state.vb_offsets[desc.slot];
			uint64_t bytes = 0;
			auto data = capture_buffer(cmd, {ib ? state.ib : state.vbs[desc.slot], offset, VK_WHOLE_SIZE}, &bytes);
			if (batch)
				batch->Add({session.frame, session.number, ib ? "ib" : "vb" + std::to_string(desc.slot), ib ? "ib" : "vb",
					bytes, 0, offset, desc.stride, ib ? 0 : layout, unsigned(desc.format), unsigned(primitive)});
			return data;
		});
		for (int stage = 0; stage < DX12_STAGE_CS; ++stage)
			if (auto *shader = pipeline->layouts[stage])
				capture_stage(session, cmd, state, *shader, stage);
		if (options & Options::DUMP_RT)
			for (UINT slot = 0; slot < pass.colors.size(); ++slot) {
				UINT attachment = pass.colors[slot].attachment;
				if (attachment < pass.attachments.size())
					capture_image(session, scope->cmd, scope_attachment(slot, false), pass.attachments[attachment].finalLayout,
						L"o" + std::to_wstring(slot));
			}
		if ((options & Options::DUMP_DEPTH) && pass.depth && pass.depth->attachment < pass.attachments.size())
			capture_image(session, scope->cmd, scope_attachment(0, true), pass.attachments[pass.depth->attachment].finalLayout, L"oD");
	});
}

static VkPipeline compute_variant(VkPipeline pipeline, UINT64 hash)
{
	AcquireSRWLockShared(&registry_lock);
	auto found = compute_pipelines.find(pipeline);
	if (found == compute_pipelines.end() || found->second.hash != hash) {
		ReleaseSRWLockShared(&registry_lock);
		return VK_NULL_HANDLE;
	}
	const auto &cached = found->second;
	if (cached.attempted || !cached.layout) {
		auto variant = cached.variant;
		ReleaseSRWLockShared(&registry_lock);
		return variant;
	}
	const auto shader = cached;
	const auto source = shader_layouts.find(hash);
	const auto *layout = source == shader_layouts.end() ? nullptr : source->second;
	ReleaseSRWLockShared(&registry_lock);
	if (!layout || layout->single_entry != shader.entry)
		return VK_NULL_HANDLE;
	auto program = patched_shader(shader.hash, DX12_STAGE_CS, shader.entry, layout, {});
	if (!program || program->state != PATCH_READY || !program->whole)
		return VK_NULL_HANDLE;
	VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	module.codeSize = program->patched.code.size() * sizeof(uint32_t);
	module.pCode = program->patched.code.data();
	VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
	info.layout = shader.layout;
	info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	info.stage.pName = shader.entry.c_str();
	VkPipeline made = VK_NULL_HANDLE;
	if (api.CreateShaderModule(mods_device, &module, nullptr, &info.stage.module) == VK_SUCCESS) {
		if (api.CreateComputePipelines(mods_device, VK_NULL_HANDLE, 1, &info, nullptr, &made) != VK_SUCCESS)
			made = VK_NULL_HANDLE;
		api.DestroyShaderModule(mods_device, info.stage.module, nullptr);
	}
	AcquireSRWLockExclusive(&registry_lock);
	found = compute_pipelines.find(pipeline);
	if (found != compute_pipelines.end() && found->second.hash == hash && found->second.layout == shader.layout) {
		found->second.attempted = true;
		found->second.variant = made;
	} else if (made) {
		dead_variants.push_back(std::exchange(made, VK_NULL_HANDLE));
	}
	ReleaseSRWLockExclusive(&registry_lock);
	return made;
}

bool VkModsDispatch(VkCommandBuffer cmd, UINT x, UINT y, UINT z, bool indirect, const std::function<void()> &issue)
{
	const auto pipeline = cmd_state(cmd)->compute_pipeline;
	AcquireSRWLockShared(&registry_lock);
	auto found = compute_pipelines.find(pipeline);
	UINT64 hash = found == compute_pipelines.end() ? 0 : found->second.hash;
	ReleaseSRWLockShared(&registry_lock);
	if (!hash)
		return false;
	if (want_all) {
		CriticalSectionGuard(&G->mCriticalSection);
		if (G->hunting == HUNTING_MODE_ENABLED) {
			G->mVisitedComputeShaders.insert(hash);
			if (hash == G->mSelectedComputeShader && G->marking_mode == MarkingMode::SKIP)
				return true;
		}
	}
	AcquireSRWLockShared(&wanted_lock);
	const bool wanted = dispatch_hashes.contains(hash);
	ReleaseSRWLockShared(&wanted_lock);
	if (!wanted)
		return false;

	Dx12ShimLock();
	if (!vk_mods_active || !dx12_shim || dx12_mods_disabled || !G->fix_enabled || Dx12InDrawScope() ||
			!dispatch_hashes.contains(hash)) {
		Dx12ShimUnlock();
		return false;
	}
	Dx12OpenForeignScope();
	DispatchContext context = indirect ? DispatchContext(nullptr, 0) : DispatchContext(x, y, z);
	if (dx12_shim->hacker_context->Dx12BeforeDispatch(&context, hash)) {
		auto variant = fix_hashes.contains(hash) ? compute_variant(pipeline, hash) : VK_NULL_HANDLE;
		if (variant)
			api.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, variant);
		issue();
		if (variant)
			api.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
		if (G->analyse_frame)
			VkCaptureDispatch(cmd, x, y, z, indirect);
	}
	dx12_shim->hacker_context->Dx12AfterDispatch(&context);
	Dx12CloseForeignScope();
	Dx12ShimUnlock();
	return true;
}

static VkPipeline fixed_pipeline(Pipeline *pipeline)
{
	std::shared_ptr<PatchedShader> shaders[DX12_STAGE_CS];
	UINT stages = 0;
	for (int stage = 0; stage < DX12_STAGE_CS; ++stage) {
		if (!(pipeline->fix_stages & (1u << stage)) || !pipeline->layouts[stage])
			continue;
		auto &program = shaders[stage];
		program = patched_shader(pipeline->shaders[stage], stage, pipeline->entries[stage], pipeline->layouts[stage], {});
		if (program && (program->state == PATCH_PENDING || program->state == PATCH_WAITING))
			return VK_NULL_HANDLE;
		if (program && program->state == PATCH_READY && program->whole)
			stages |= 1u << stage;
	}
	if (!stages)
		return VK_NULL_HANDLE;
	ModDrawBatch draw{};
	memcpy(draw.strides, pipeline->vb_strides, sizeof(draw.strides));
	bool pending;
	return patched_variant(pipeline, &draw, shaders, stages, pipeline->pipeline_layout, UINT_MAX, &pending);
}

static const LodMesh *split_component(const CmdState &state, UINT count, LodProgram &program)
{
	VkDeviceSize offset;
	UINT bytes;
	DXGI_FORMAT format;
	uint32_t hash;
	if (count < 30 || count > 1000000 || count % 3 || state.index_type != VK_INDEX_TYPE_UINT16 ||
	    !draw_indices(&state, count, 0, &offset, &bytes) || !VkScopeIndexBuffer(&format) ||
	    written_before(state.index_writes, state.ib, offset, bytes, &hash))
		return nullptr;
	hash = region_hash(state.ib, scope->ib, offset, bytes, state.index_writes);
	const auto *strides = state.pipeline->vb_strides;
	if (!hash || !program.tracks_component(hash, strides[1]))
		return nullptr;
	auto &region = scope->ib->regions.at({offset, bytes});
	if (!region.hashed || region.hash != hash)
		return nullptr;
	if (!region.component_vertices) {
		LodBytes indices(bytes);
		AcquireSRWLockShared(&memory_lock);
		const auto *data = mapped_bytes(state.ib, offset, bytes);
		if (data)
			copy_mapped(indices.data(), data, bytes);
		ReleaseSRWLockShared(&memory_lock);
		if (!data || crc32c_hw(0, indices.data(), bytes) != hash)
			return nullptr;
		region.component_vertices = LodProgram::component_vertex_count(indices);
	}
	if (!region.component_vertices)
		return nullptr;
	std::array<uint32_t, 3> hashes;
	UINT sizes[3];
	for (UINT i = 0; i < 3; ++i) {
		UINT stride;
		const auto begin = state.vb_offsets[i];
		if (!VkScopeVertexBuffer(i, &stride))
			return nullptr;
		sizes[i] = region.component_vertices * stride;
		if (written_before(state.index_writes, state.vbs[i], begin, sizes[i], &hashes[i]))
			return nullptr;
		hashes[i] = region_hash(state.vbs[i], scope->vertex_bindings[i], begin, sizes[i], state.index_writes);
		if (!hashes[i])
			return nullptr;
	}
	const LodObservation entry{program.generation, 0, {hash, 0, count, 1, 2, hash},
		0, 0, hashes[2], 16, strides[1], strides[2], sizes[2], 0, 0, LodBackend::Vulkan,
		LodSubmission::Original, hashes[0], hashes[1]};
	if (auto match = program.component(entry))
		return *match;

	LodBytes copy(sizes[0] + sizes[1] + sizes[2]);
	auto *dst = copy.data();
	for (UINT i = 0; i < 3; ++i) {
		AcquireSRWLockShared(&memory_lock);
		const auto *data = mapped_bytes(state.vbs[i], state.vb_offsets[i], sizes[i]);
		if (data)
			copy_mapped(dst, data, sizes[i]);
		ReleaseSRWLockShared(&memory_lock);
		if (!data || crc32c_hw(0, dst, sizes[i]) != hashes[i])
			return nullptr;
		dst += sizes[i];
	}
	return program.component(entry, std::move(copy)).value_or(nullptr);
}

static const LodMesh *packed_component(const CmdState &state, UINT count, LodProgram &program)
{
	if (state.vbs[0] != state.ib || state.vbs[1] != state.ib || state.vbs[2] != state.ib)
		return split_component(state, count, program);
	const auto *strides = state.pipeline->vb_strides;
	const auto *offsets = state.vb_offsets;
	const auto start = offsets[0];
	if (!count || count > 1000000 || count % 3 || offsets[1] <= start || offsets[1] - start > 16 * 65536)
		return nullptr;
	const UINT vertices = UINT((offsets[1] - start) / 16);
	if (vertices < 32 || vertices > count + 3 || offsets[1] - start != vertices * 16 ||
	    offsets[2] - offsets[1] != vertices * strides[1] || state.ib_offset - offsets[2] != vertices * strides[2])
		return nullptr;
	VkDeviceSize offset;
	UINT bytes;
	DXGI_FORMAT format;
	uint32_t hash;
	if (!draw_indices(&state, count, 0, &offset, &bytes) || !VkScopeIndexBuffer(&format) ||
	    written_before(state.index_writes, state.ib, start, offset - start + bytes, &hash))
		return nullptr;
	hash = region_hash(state.ib, scope->ib, offset, bytes, state.index_writes);
	if (!hash || !program.tracks_component(hash, strides[1]))
		return nullptr;
	const UINT size = UINT(offset - start);
	const auto geometry = region_hash(state.ib, scope->ib, start, size, state.index_writes);
	if (!geometry)
		return nullptr;
	const LodObservation entry{program.generation, 0, {hash, 0, count, 1, bytes / count, hash},
		geometry, 0, 0, 16, strides[1], strides[2], vertices * strides[2], 0, 0, LodBackend::Vulkan};
	if (auto match = program.component(entry))
		return *match;
	LodBytes copy(size);
	AcquireSRWLockShared(&memory_lock);
	const auto *data = mapped_bytes(state.ib, start, size);
	if (data)
		copy_mapped(copy.data(), data, size);
	ReleaseSRWLockShared(&memory_lock);
	if (!data || crc32c_hw(0, copy.data(), size) != geometry)
		return nullptr;
	return program.component(entry, std::move(copy)).value_or(nullptr);
}

static std::optional<LodObservation> observe_indexed_draw(const CmdState &state, const DrawCallInfo &call, const LodProgram &program)
{
	VkDeviceSize offset;
	UINT bytes;
	if (!state.pipeline->vbs_known || (state.pipeline->vbs & program.common_slots) != program.common_slots || !call.IndexCount ||
	    !draw_indices(&state, call.IndexCount, call.FirstIndex, &offset, &bytes))
		return {};
	DXGI_FORMAT format;
	if (!VkScopeIndexBuffer(&format))
		return {};
	const auto generation = program.snapshots && state.pipeline->triangle_list ? program.generation : 0;
	const auto hash = region_hash(state.ib, scope->ib, offset, bytes, state.index_writes, generation);
	const auto slots = program.slots_for(hash, state.pipeline->shaders[DX12_STAGE_VS], call);
	if (!hash || !slots || (state.pipeline->vbs & slots.mask()) != slots.mask() ||
	    (state.pipeline->vbs_per_instance & slots.mask()))
		return {};
	const UINT inputs[]{slots.position, slots.uv, slots.blend};
	LodIndex index{hash, call.FirstIndex, call.IndexCount, call.InstanceCount, bytes / call.IndexCount, generation ? hash : 0};
	uint32_t hashes[3], strides[3], blend_bytes = 0;
	uint64_t serial = 0;
	for (UINT i = 0; i < 3; ++i) {
		const UINT slot = inputs[i];
		if (!VkScopeVertexBuffer(slot, &strides[i]) || !strides[i])
			return {};
		auto *entry = scope->vertex_bindings[slot];
		const auto begin = state.vb_offsets[slot], end = entry->object->r.desc.Width;
		if (begin >= end || end - begin > 32 * 1024 * 1024)
			return {};
		AcquireSRWLockShared(&memory_lock);
		const bool readable = mapped_bytes(state.vbs[slot], begin, end - begin, true) != nullptr;
		if (!i && readable)
			serial = buffers.at(state.vbs[slot]).serial;
		ReleaseSRWLockShared(&memory_lock);
		if (!readable)
			return {};
		hashes[i] = region_hash(state.vbs[slot], entry, begin, UINT(end - begin), state.index_writes, generation);
		if (!hashes[i])
			return {};
		if (i == 2)
			blend_bytes = UINT(end - begin);
	}
	return LodObservation{program.generation, state.pipeline->shaders[DX12_STAGE_VS], index,
		hashes[0], hashes[1], hashes[2], strides[0], strides[1], strides[2], blend_bytes, serial,
		state.pipeline->shaders[DX12_STAGE_PS], LodBackend::Vulkan, LodSubmission::Original,
		hashes[0], hashes[1], slots};
}

bool VkModsDraw(VkCommandBuffer cmd, bool indexed, uint32_t count, uint32_t instances, uint32_t first,
		int32_t vertex_offset, uint32_t first_instance, PFN_vkCmdDraw draw, PFN_vkCmdDrawIndexed draw_indexed)
{
	static Scope opened;
	bool timed = G->vk_dump_hashes;
	static thread_local LONG uncounted;
	UINT64 times[3] = {};
	unsigned mod_draws_before;
	CmdState *state;
	SlowReason reason;

	state = cmd_state(cmd);
	state->draws++;
	if (!draw_path_active || !state->pipeline || !pipeline_wanted(state->pipeline))
		return false;
	if (draw_is_boring(state->pipeline, state, indexed, count, first, &reason)) {
		if (timed && ++uncounted == 256) {
			InterlockedAdd(&fast_draws, uncounted);
			uncounted = 0;
		}
		return false;
	}

	Profiling::Spike::Scope spike(Profiling::Spike::VK_DRAW, L"draw with vs", state->pipeline->shaders[DX12_STAGE_VS]);
	if (timed)
		times[0] = ticks();
	Dx12ShimLock();
	bool hunting_only = !state->pipeline->can_modify;
	if (!vk_mods_active || !dx12_shim || dx12_mods_disabled || Dx12InDrawScope() || (hunting_only && !want_all)) {
		Dx12ShimUnlock();
		return false;
	}
	// A compatible layout used to bind sets need not be the one the pipeline
	// was created with. Its handle can also have been destroyed and reused.
	if (has_retired_layouts) {
		bool layouts_alive = true;
		AcquireSRWLockShared(&registry_lock);
		for (UINT i = 0; i < MAX_SETS && layouts_alive; i++) {
			auto retired = retired_layout_epochs.find(state->layouts[i]);
			layouts_alive = retired == retired_layout_epochs.end() || state->layout_epochs[i] == retired->second;
		}
		ReleaseSRWLockShared(&registry_lock);
		if (!layouts_alive) {
			if (!want_all) {
				Dx12ShimUnlock();
				return false;
			}
			hunting_only = true;
		}
	}
	if (timed)
		times[1] = ticks();

	forget_dead_buffers();
	Dx12WorkOutFilter(&state->pipeline->filter, state->pipeline->shaders);
	stats.slow[reason]++;
	state->shown++;
	make_pending(state, mods_frame);

	opened.cmd = cmd;
	opened.state = *state;
	opened.recorded = state;
	opened.indexed = indexed;
	opened.ib = NULL;
	std::fill_n(opened.vertex_bindings, MAX_VBS, nullptr);
	opened.vbs_changed = 0;
	opened.ib_changed = false;
	memcpy(opened.vbs, state->vbs, sizeof(opened.vbs));
	memcpy(opened.vb_offsets, state->vb_offsets, sizeof(opened.vb_offsets));
	opened.bound_ib = state->ib;
	opened.bound_ib_offset = state->ib_offset;
	opened.bound_index_type = state->index_type;
	opened.sets_changed = 0;
	opened.bound_pipeline = state->pipeline->handle;
	opened.game_layout = NULL;
	memcpy(opened.sets, state->sets, sizeof(opened.sets));
	memcpy(opened.dynamic, state->dynamic, sizeof(opened.dynamic));
	opened.mod_draws_failed = 0;
	memset(opened.cbs_asked, 0, sizeof(opened.cbs_asked));
	memset(opened.srvs_asked, 0, sizeof(opened.srvs_asked));
	opened.material_maps = {};
	opened.original_formats_asked = 0;
	opened.srv_missing = false;
	opened.count = count;
	opened.first = first;
	opened.vertex_offset = vertex_offset;
	mod_batches.clear();
	mod_draws.clear();
	scope = &opened;
	Dx12OpenForeignScope();

	// Vulkan has the one call whether there are instances or not, which is
	// the instanced one of D3D11
	DrawContext c = indexed
		? DrawContext(DrawCall::DrawIndexedInstanced, 0, count, instances, vertex_offset, first, first_instance, NULL, 0)
		: DrawContext(DrawCall::DrawInstanced, count, 0, instances, first, 0, first_instance, NULL, 0);

	mod_draws_before = stats.mod_draws;
	if (G->lod_program && indexed && instances == 1 && !vertex_offset && !first_instance && !hunting_only) {
		if (!first && packed_component_input(*state->pipeline, *state))
			c.lod_mesh = packed_component(*state, count, *G->lod_program);
		if (!c.lod_mesh && G->lod_program->indexed())
			c.lod = observe_indexed_draw(*state, c.call_info, *G->lod_program);
	}
	DesktopAnalysis::CommandScope trace(G->analyse_frame);
	dx12_shim->hacker_context->Dx12BeforeDraw(c, opened.state.pipeline->shaders, hunting_only);
	stats.draws++;
	stats.skipped += c.call_info.skip;

	const auto draw_game = [&] {
		auto *pipeline = opened.state.pipeline;
		Mirror *weights = nullptr;
		if (c.lod_plan && !opened.mod_draws_failed && dx12_shim->hacker_context->LodBlend(&c.call_info)) {
			const auto &mod = *dx12_shim->shim_context->mState;
			const auto &plan = *c.lod_plan;
			const UINT slot = plan.slots.blend;
			if (mod.vbs[slot] && mod.vbs[slot] == plan.weights->resource && !mod.vb_offsets[slot] &&
			    mod.vb_strides[slot] == c.lod->blend_stride) {
				auto *mirror = mirror_of(static_cast<ShimBuffer *>(mod.vbs[slot]));
				if (mirror && mirror->size == plan.bytes) {
					weights = mirror;
					api.CmdBindVertexBuffers(cmd, slot, 1, &mirror->buffer, &mirror->offset);
				}
			}
		}
		if (!hunting_only && c.marking == MarkingMode::PINK && pipeline->shaders[DX12_STAGE_PS]) {
			auto pink = pipeline_variant(pipeline, nullptr, pipeline->vb_strides, nullptr, true);
			if (pink.pipeline)
				bind_pipeline(pink.pipeline);
		} else if (!hunting_only && c.marking != MarkingMode::ORIGINAL && pipeline->fix_stages && G->fix_enabled) {
			if (auto variant = fixed_pipeline(pipeline))
				bind_pipeline(variant);
		}
		if (indexed)
			draw_indexed(cmd, count, instances, first, vertex_offset, first_instance);
		else
			draw(cmd, count, instances, first, first_instance);
		if (weights) {
			c.lod->submission = LodSubmission::Blend;
			const UINT slot = c.lod->slots.blend;
			api.CmdBindVertexBuffers(cmd, slot, 1, state->vbs + slot, state->vb_offsets + slot);
		}
		bind_pipeline(pipeline->handle);
		if (G->analyse_frame)
			capture_draw(c.call_info);
	};
	const bool game_drawn = !c.call_info.skip || opened.mod_draws_failed;
	bool recorded_pre_draws = false;
	if (game_drawn) {
		recorded_pre_draws = record_mod_draws();
		mod_batches.clear();
		mod_draws.clear();
		draw_game();
		if (c.lod) {
			if (!state->lod)
				state->lod = std::make_shared<LodBatch>();
			state->lod->append({&*c.lod, 1});
		}
	}

	dx12_shim->hacker_context->Dx12AfterDraw(c);
	const bool recorded_remaining_draws = record_mod_draws();
	if ((recorded_pre_draws || recorded_remaining_draws) && ShimNative())
		reads_shim(VkShimDrawValue());
	if (!game_drawn && opened.mod_draws_failed)
		draw_game();
	else if (!game_drawn && G->analyse_frame) {
		FrameCapture::Begin("Vulkan", cmd, c.call_info, opened.state.pipeline->shaders, false, opened.state.pipeline->entries);
		pass_graphics(opened.state, true);
	}
	stats.idle_draws += game_drawn && stats.mod_draws == mod_draws_before;
	if (G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Outcome(opened.mod_draws_failed ? "fallback" : game_drawn ? "issued" : "skipped");

	if (set_checkpoint && (recorded_pre_draws || recorded_remaining_draws)) {
		Checkpoint *point = checkpoint(cmd, "past the draws of mods and the game's draw they were for");

		point->game_count = count;
		point->game_first = first;
		point->game_base_vertex = vertex_offset;
		set_checkpoint(cmd, point);
	}

	scope = NULL;
	opened.constant_copy = {};
	trace.Finish();
	Dx12CloseForeignScope();

	if (timed) {
		times[2] = ticks();
		stats.wait_ticks += times[1] - times[0];
		stats.engine_ticks += times[2] - times[1];
	}
	submit_early();
	Dx12ShimUnlock();
	return true;
}

// -----------------------------------------------------------------------------

static void link_shader_regex()
{
	std::vector<SeenShader> found;

	AcquireSRWLockShared(&registry_lock);
	if (linked_shaders < seen_shaders.size())
		found.assign(seen_shaders.begin() + linked_shaders, seen_shaders.end());
	ReleaseSRWLockShared(&registry_lock);

	linked_shaders += found.size();
	if (shader_regex_groups.empty())
		return;

	auto link = [](const SeenShader &shader, const ShaderLayout *layout, std::span<const std::wstring> matches) {
		const auto *stage = dx12_stage_names[shader.stage];
		std::string selected;
		const bool multi = layout && layout->single_entry.empty();
		if (multi && ShaderRecords::enabled.load(std::memory_order_relaxed)) {
			if (const auto *record = ShaderRecords::Find(shader.hash, stage); record && record->features.resources_known)
				selected = entry_declarations(*layout, shader.stage, record->features);
		}
		if (link_shader_regex_groups(stage, shader.hash, layout ? &layout->declarations : nullptr,
			    nullptr, matches, multi ? &selected : nullptr,
			    !multi && layout && layout->code ? std::span(*layout->code) : std::span<const uint32_t>{}).classified)
			matched_shaders++;
	};
	// The worker publishes names with the validated module. Only the shim
	// thread may attach command lists, in the original configuration order.
	std::erase_if(patching.pending_links, [&](const auto &pending) {
		const auto &[shader, layout, program] = pending;
		auto state = program->state.load();
		if (state == PATCH_PENDING || state == PATCH_WAITING)
			return false;
		if (unlink_shader_regex_command_lists_and_filter_index(shader.hash))
			++G->shader_override_generation;
		link(shader, layout, state == PATCH_FAILED ? std::span<const std::wstring>{} : std::span<const std::wstring>(program->patched.groups));
		program->linking = false;
		return true;
	});
	ShaderRegexScratch scratch;
	for (const SeenShader &shader : found) {
		ShaderLayout *layout = NULL;
		AcquireSRWLockShared(&registry_lock);
		auto known = shader_layouts.find(shader.hash);
		if (known != shader_layouts.end())
			layout = known->second;
		ReleaseSRWLockShared(&registry_lock);
		if (patching.any && layout && !layout->single_entry.empty() &&
		    std::ranges::any_of(patching.callback_groups, [&](auto *group) {
			    return SpirvGroupMatches(*group, dx12_stage_names[shader.stage], &layout->declarations, scratch);
		    })) {
			auto program = patched_shader(shader.hash, shader.stage, layout->single_entry, layout, {});
			if (program) {
				program->linking = true;
				patching.pending_links.push_back({ shader, layout, std::move(program) });
			} else
				link(shader, layout, {});
		} else
			link(shader, layout, {});
	}
}

// With the lock of dx12/Bridge.h held: what the threads recording go by of
// the configuration and of the shaders there are
static void refresh_wanted()
{
	link_shader_regex();
	if (ShaderRecords::pending.load(std::memory_order_acquire))
		ShaderRecords::LinkCommands();

	if (seen_override_generation == G->shader_override_generation)
		return;
	seen_override_generation = G->shader_override_generation;

	AcquireSRWLockExclusive(&wanted_lock);
	wanted_hashes.clear();
	fix_hashes.clear();
	dispatch_hashes.clear();
	if (ShaderRecords::fixes)
		for (auto hash : ShaderRecords::FixHashes()) {
			fix_hashes.insert(hash);
			wanted_hashes.insert(hash);
			if (ShaderRecords::Find(hash, "cs"))
				dispatch_hashes.insert(hash);
		}
	const auto fingerprint = [](const auto &command) {
		auto *link = dynamic_cast<RunLinkedCommandList *>(command.get());
		return link && link->source != RunLinkedCommandList::Source::ShaderRegex;
	};
	const bool enabled = ShaderRecords::enabled.load(std::memory_order_relaxed);
	for (const auto &[hash, rule] : G->mShaderOverrideMap) {
		wanted_hashes.insert(hash);
		if (enabled && (std::ranges::any_of(rule.command_list.commands, fingerprint) ||
				std::ranges::any_of(rule.post_command_list.commands, fingerprint)) && ShaderRecords::Find(hash, "cs"))
			dispatch_hashes.insert(hash);
	}
	has_dispatches.store(!dispatch_hashes.empty(), std::memory_order_relaxed);
	ReleaseSRWLockExclusive(&wanted_lock);
	InterlockedIncrement(&wanted_generation);
}

void VkModsConfigReloaded()
{
	if (!vk_mods_active)
		return;

	configure_pipeline_cache();
	// The sections the shaders were linked to are gone
	linked_shaders = matched_shaders = 0;
	patching_reloaded();
	refresh_wanted();
	collect_buffer_overrides();
}

static void report()
{
	UINT64 held = 0, held_shared = 0;
	LARGE_INTEGER frequency;
	double per_frame, per_draw;
	const bool native = ShimNative();
	char dx12_frame_text[32] = "";

	QueryPerformanceFrequency(&frequency);
	per_frame = 1000.0 / frequency.QuadPart / 300;
	per_draw = stats.draws ? 1000000.0 / frequency.QuadPart / stats.draws : 0;
	if (!native)
		sprintf_s(dx12_frame_text, " (D3D12 frame %u)", dx12_frame);

	// A note is cut off past a thousand characters
	if (stats.direct_buffers || stats.direct_images)
		VkDumpNote("  Native file allocations used directly: %u buffers, %u images\n", stats.direct_buffers, stats.direct_images);
	VkDumpNote("Mods, frame %u%s, since the last of these lines: the engine saw %u draws and skipped %u, mods drew %u times "
		"of which %u could not be made, %u buffers of mods copied (%llu KB, %u from the GPU), %Iu held; "
		"index regions hashed %u, found as they were %u, by the copy that uploaded them %u, not mapped %u; per frame the draws took %.2f ms "
		"waiting for the lock and %.2f ms in the engine, %.2f us a draw; %Iu shaders linked to ShaderRegex (%Iu by what they declare), "
		"%Iu ShaderOverride hashes, %Iu buffers published\n",
		vk_frame, dx12_frame_text, stats.draws, stats.skipped, stats.mod_draws, stats.mod_draws_failed, stats.mirrored,
		stats.mirrored_bytes >> 10, stats.mirrored_from_gpu, mirrors.size(), stats.regions_hashed, stats.regions_checked,
		stats.regions_uploaded, stats.regions_unmapped, stats.wait_ticks * per_frame, stats.engine_ticks * per_frame,
		stats.engine_ticks * per_draw, linked_shaders, matched_shaders, G->mShaderOverrideMap.size(), published.size());
	VkDumpNote("  Uploads to index buffers hashed when submitted: %ld (%lld KB, %.2f ms per frame); since the start %d of them read "
		"by mapping the memory of their source here (%lld MB, %.1f ms in all, the longest %.2f ms), %d that could not be\n",
		InterlockedExchange(&uploads_hashed, 0), InterlockedExchange64(&uploads_hashed_bytes, 0) >> 10,
		InterlockedExchange64(&upload_ticks, 0) * per_frame, (int)uploads_mapped_here.done, (long long)(uploads_mapped_here.bytes >> 20),
		uploads_mapped_here.ticks * 1000.0 / frequency.QuadPart, uploads_mapped_here.longest * 1000.0 / frequency.QuadPart,
		(int)uploads_mapped_here.refused);
	VkDumpNote("  Constant buffers of the game: shown %u times, read %u times (%llu KB, %.2f ms per frame), bound as the game's buffer %u times, not mapped %u, no buffer seen set at the "
		"binding %u; %Iu held, %u made, %u from %Iu sizes kept for reuse. Descriptor sets: %u allocated, buffers written %u times by vkUpdateDescriptorSets and %u times "
		"by a template; %u layouts of sets the game destroyed kept since the start\n",
		stats.constants_shown, stats.constants_read, stats.constants_bytes >> 10, stats.constants_ticks * per_frame, stats.constants_direct, stats.constants_unmapped,
		stats.constants_unbound, published_constants.size(), stats.constants_made, stats.constants_reused, constants_pool.size(), sets_allocated, sets_written, sets_written_by_template,
		(unsigned)set_layouts_kept);
	for (const Transient &transient : transients)
		held += transient.size;
	for (const SharedBuffer &shared : shared_buffers)
		held_shared += shared.size;
	VkDumpNote("  Storage buffers of the game: shown %u times, not shown %u; %llu KB looked at for the shaders of mods, of which %llu KB "
		"had changed and went to %s, %.2f ms per frame (read %u times by threads of their own, waited for %.2f ms per frame). Buffers of mods for the shaders of the game: %u brought over "
		"(%llu KB), %u of them from the GPU (%u without leaving it, %llu KB), which %u submissions of the game waited %.2f ms per "
		"frame for and %u had the GPU wait for; %u descriptor sets made, %Iu held, %llu MB of buffers for them and %llu MB shared with the D3D12 device "
		"(%u times out of the memory budget for more, given out again early %u of them)\n",
		stats.views_shown, stats.views_missing, stats.compared_bytes >> 10, stats.uploaded_bytes >> 10,
		native ? "the native Vulkan shim" : "the D3D12 device", stats.upload_ticks * per_frame,
		stats.refreshed_apart, stats.refresh_wait_ticks * per_frame,
		stats.brought, stats.brought_bytes >> 10, stats.brought_from_gpu, stats.shared, stats.shared_bytes >> 10,
		stats.submits_waited, stats.submit_ticks * per_frame, stats.submits_chained, stats.sets_made, mod_sets.size(),
		held >> 20, held_shared >> 20, stats.shared_over_budget, stats.shared_tight);
	VkDumpNote("  Submissions reading copies handed to the D3D12 device before them: %u, %u of them waited for the copies\n",
		stats.submits_after_copies, stats.submits_rewaited);
	VkDumpNote("  Of the time in the engine, per frame: %.2f ms telling it what the game has bound, %.2f ms bringing what the mods "
		"draw with to the game's device, %.2f ms recording their draws; %u draws had no mod skip or draw anything\n",
		stats.part_ticks[TIMED_ANSWERS] * per_frame, stats.part_ticks[TIMED_MOD_DRAWS] * per_frame,
		stats.part_ticks[TIMED_RECORDING] * per_frame, stats.idle_draws);
	VkDumpNote("  Pipelines rebuilt for mod vertex inputs or blend states: %u, %u failed, %.2f ms per frame; %u pipelines of the game "
		"kept to be made again, %u could not be, the first structure not known: %d\n",
		stats.variants_made, stats.variants_failed, stats.variant_ticks * per_frame, recipes_kept, recipes_failed,
		(int)recipe_unknown_structure);
	if (patching.any) {
		VkDumpNote("  ShaderRegex sections with SpirvPattern, since the start: %d shaders patched, %d matched by none, %d could "
			"not be, %d of these as kept in the cache; %d pipelines made with them, %d could not be, %.1f ms on their thread. "
			"Draws of mods that want one, since the last of these lines: %u, %u drawn with it; drawn with the game's while its "
			"shader was being patched %u, its pipeline made %u, a texture brought %u, and as it cannot be %u\n",
			(int)shaders_patched, (int)shaders_unmatched, (int)shaders_unpatched, (int)shaders_cached, (int)patch_pipelines_made,
			(int)patch_pipelines_failed, patch_ticks * 1000.0 / frequency.QuadPart, stats.patch_wanted, stats.patch_drawn,
			stats.patch_shader_pending, stats.patch_pipeline_pending, stats.patch_texture_pending, stats.patch_impossible);
	}
	VkDumpNote("  Textures of mods for the pixel shaders of the game: set %u times, %u images made (%llu KB copied, %u times on the GPU by a shared buffer), %u could not be; "
		"%Iu held in %Iu blocks of memory; draws of mods with shaders of their own: %u; textures of the game shown by their hashes "
		"%u times, %d hashed, %d whose upload could not be read; since the start %d uploads read by mapping their "
		"memory here (%lld MB, %.1f ms in all, the longest %.2f ms), %d that could not be\n",
		stats.textures_set, stats.textures_made, stats.textures_bytes >> 10, stats.textures_shared, stats.textures_failed, mod_textures.size(),
		image_blocks.size(), stats.apart_draws, stats.textures_shown, (int)images_hashed, (int)images_not_mapped,
		(int)images_mapped_here.done, (long long)(images_mapped_here.bytes >> 20), images_mapped_here.ticks * 1000.0 / frequency.QuadPart,
		images_mapped_here.longest * 1000.0 / frequency.QuadPart, (int)images_mapped_here.refused);
	VkDeviceSize buffer_bytes = 0, buffer_taken = 0, image_bytes = 0, image_taken = 0, transient_bytes = 0;
	for (const MirrorBlock *block : mirror_blocks) {
		buffer_bytes += block->size;
		buffer_taken += block->space.taken;
	}
	for (const ImageBlock *block : image_blocks) {
		image_bytes += block->size;
		image_taken += block->space.taken;
	}
	for (const Transient &transient : transients)
		transient_bytes += transient.size;
	VkDumpNote("  Memory of ours: %llu MB for buffers in %Iu blocks (%llu MB of it in use, %llu MB by %Iu transient buffers, "
		"%Iu meshes copied), %llu MB for textures in %Iu blocks (%llu MB in use)\n",
		buffer_bytes >> 20, mirror_blocks.size(), buffer_taken >> 20, transient_bytes >> 20, transients.size(), mirrors.size(),
		image_bytes >> 20, image_blocks.size(), image_taken >> 20);
	VkDumpNote("  The draws were stopped for because of: settings %u, a pipeline not looked at yet, command lists doing more than asking "
		"or a condition of one %u, an index count a section asks for %u, a constant buffer a list asks for %u; "
		"about %u more were not stopped for, %u of them with such an index count and indices no section is for\n",
		stats.slow[SLOW_SETTINGS], stats.slow[SLOW_LISTS], stats.slow[SLOW_INDEX_COUNT], stats.slow[SLOW_CONSTANTS],
		(unsigned)InterlockedExchange(&fast_draws, 0), (unsigned)InterlockedExchange(&quiet_draws, 0));
	VkDumpNote("  Frames: %u presents of the game's device, %u of them on another thread than its draws were submitted on; "
		"%u render submissions, %u frames counted by them (%u with nothing presented since the "
		"last; FRAME_NUMBER %u, %s), %u submissions excluded from frame counting; "
		"%u other submissions while something was yet to be brought for the draws\n",
		stats.presents, stats.presents_apart, stats.frame_submits, stats.frames_counted, stats.frames_unpresented,
		G->frame_no.load(std::memory_order_relaxed),
		frames_by_submission ? "counted by the submissions"
			: native ? "counted by the presents of the game" : "counted by the presents of the D3D12 device",
		stats.overlay_submits, (unsigned)InterlockedExchange(&submits_apart, 0));
	VkDumpNote("  What mods were given: the GPU was done with it %.1f frames after on average, by the fences after %llu submissions "
		"(%u could not be followed); %Iu command buffers pending\n",
		stats.frames_over ? (double)stats.frames_behind / stats.frames_over : 0.0, last_serial, stats.fences_failed,
		pending_cmds.size());
	SpatialPoolMisses spatial = TakeSpatialPoolMisses();
	VkDumpNote("  Spatial pools: %u lookups took the slot of a nearby cell, %u found none within the radius (%u of them one "
		"within twice the radius); frame_time %.2f ms\n",
		spatial.nearby, spatial.outside, spatial.within_twice, G->gFrameTime * 1000);
	note_memory("Memory");
	stats = {};
	AcquireSRWLockExclusive(&descriptor_lock);
	sets_allocated = sets_written = sets_written_by_template = 0;
	ReleaseSRWLockExclusive(&descriptor_lock);
}

// What is kept for some frames goes once they are over. With the lock of
// dx12/Bridge.h held.
static void frame_over()
{
	brought.clear();
	forget_dead_buffers();
	forget_unused_constants(false);
	if (mods_device) {
		update_done_frame();
		stats.frames_behind += mods_frame - done_frame;
		stats.frames_over++;
		destroy_retired_mirrors(false);
		destroy_shared_buffers(false);
		destroy_retired_textures(false);
		destroy_idle_transients();
		if (!(mods_frame & 63))
			forget_idle_mirrors();
		free_empty_mirror_blocks();
		free_empty_image_blocks();
		release_unused_mod_sets();
		destroy_variants(false);
		release_patch_sets(VK_NULL_HANDLE);
		destroy_retired_objects(false);
	}
}

VkFramebuffer VkModsLastFramebuffer(VkCommandBuffer cmd)
{
	auto *state = known_cmd_state(cmd);
	return state ? state->last_framebuffer : VK_NULL_HANDLE;
}

// A present hook can draw after the game's render-finished signal without
// signalling a semaphore of its own. Only join work on the image being presented.
VkResult VkModsSignalOverlay(VkQueue queue, VkFramebuffer framebuffer, const VkPresentInfoKHR &present, VkSemaphore *signal)
{
	Dx12ShimLock();
	auto fb = framebuffers.find(framebuffer);
	VkResult result = VK_SUCCESS;
	if (queue_families.contains(queue) && fb != framebuffers.end() && fb->second.size() == 1) {
		AcquireSRWLockShared(&image_lock);
		auto view = game_views.find(fb->second[0]);
		VkImage image = view != game_views.end() ? view->second->image : VK_NULL_HANDLE;
		ReleaseSRWLockShared(&image_lock);
		if (image)
			result = VkShimSignalOverlay(api, mods_device, queue, present, image, signal);
	}
	Dx12ShimUnlock();
	return result;
}

void VkModsPresent(VkQueue queue)
{
	static bool no_engine_reported, engine_reported, device_removed_reported;
	HRESULT removed;
	bool all;

	Dx12ShimLock();
	const bool frame_ended = !frames_by_submission || present_ready_frame.number != rendered_frame.number;
	frame_presented = true;
	if (!frames_by_submission)
		mods_frame++;
	stats.presents++;
	stats.presents_apart += GetCurrentThreadId() != submit_thread;

	if (!dx12_shim) {
		draw_path_active = false;
		Dx12ShimUnlock();
		if (vk_frame >= 600 && !no_engine_reported) {
			no_engine_reported = true;
			VkDumpNote("*** Vulkan detected, but no D3D12 device presents the frames of the game, which is where the engine "
				"for the mods comes from. Nothing is applied. With an NVIDIA driver, see \"Vulkan/OpenGL present method\".\n");
		}
		return;
	}

	if (!scope)
		release_retired_images();

	if (!engine_reported) {
		engine_reported = true;
		VkDumpNote(ShimNative() ? "Vulkan detected: the draws of the game are shown to the engine of the native Vulkan shim\n"
			: "Vulkan detected: the draws of the game are shown to the engine of the D3D12 device that presents its frames\n");
	}

	if (!ShimNative() && !device_removed_reported && FAILED(removed = dx12_shim->device->GetDeviceRemovedReason())) {
		device_removed_reported = true;
		VkDumpNote("*** Frame %u: the D3D12 device that presents the frames has been removed, reason 0x%x. "
			"Nothing new is shown from here on.\n", vk_frame, removed);
	}

	// Whatever was recorded with them has been handed to a queue by now
	finish_transfers(queue, NULL);
	release_idle_readbacks();
	if (frame_ended) {
		if (frames_by_submission) {
			present_ready_frame = rendered_frame;
			Dx12FrameBoundary(FrameBoundarySource::VULKAN_PRESENT, present_ready_frame.number);
		}
		frame_over();
	}
	// No reload follows it with config_initialization_delay = -1
	if (!patching.read)
		patching_reloaded();
	if (shader_recovery) {
		++shader_recovery->frame;
		shader_recovery->run();
	}
	refresh_wanted();
	if (!buffer_filter)
		collect_buffer_overrides();

	all = G->hunting == HUNTING_MODE_ENABLED && !dx12_mods_disabled;
	if (want_all != all) {
		want_all = all;
		InterlockedIncrement(&wanted_generation);
	}

	draw_path_active = !device_lost && (all || (!dx12_mods_disabled && G->fix_enabled && !wanted_hashes.empty()));

	if (!device_lost)
		vk_mod_pipeline_cache.present(vk_frame);
	ShaderStats::report(vk_frame);
	if (G->vk_dump_hashes && !(vk_frame % 300))
		report();

	Dx12ShimUnlock();
}

// -----------------------------------------------------------------------------
// A lost device

void VkModsMemoryBudget(VkDevice device)
{
	Dx12ShimLock();
	if (device == mods_device)
		budget_known = true;
	Dx12ShimUnlock();
}

void VkModsDiagnostics(VkDevice device, PFN_vkGetDeviceFaultInfoEXT fault_info, PFN_vkCmdSetCheckpointNV set_checkpoint_function,
		PFN_vkGetQueueCheckpointDataNV checkpoint_data)
{
	if (device != mods_device)
		return;
	get_fault_info = fault_info;
	get_checkpoints = checkpoint_data;
	// The last, as recording reads it without a lock
	MemoryBarrier();
	set_checkpoint = set_checkpoint_function && checkpoint_data ? set_checkpoint_function : NULL;
}

void VkModsCommandsBegun(VkCommandBuffer cmd)
{
	PFN_vkCmdSetCheckpointNV set = set_checkpoint;

	// Only the device the functions are of has them
	if (set && *(void**)cmd == mods_device_key)
		set(cmd, checkpoint(cmd, "the start of a command buffer"));
}

static void note_checkpoint(VkPipelineStageFlags stage, const void *marker)
{
	const Checkpoint *point = (const Checkpoint*)marker;
	char game[128] = "", mod[512] = "";

	if (point < checkpoints || point >= checkpoints + CHECKPOINTS) {
		VkDumpNote("    stage 0x%x: %p, not a checkpoint of ours\n", stage, marker);
		return;
	}
	if (point->game_count) {
		_snprintf_s(game, _TRUNCATE, ", the game's draw of %u from %u (vertex offset %d)",
			point->game_count, point->game_first, point->game_base_vertex);
	}
	if (point->draws) {
		_snprintf_s(mod, _TRUNCATE, ", draw %u of %u of mods: %u from %u, %u instances, vertex offset %d, "
			"index buffer %p + %llu (%llu bytes from there%s, %u bit), vb0 %p + %llu",
			point->draw + 1, point->draws, point->count, point->start, point->instances, point->base_vertex,
			point->ib, point->ib_offset, point->ib_bytes, point->ib_bytes ? "" : " = not known", point->index_bits,
			point->vb0, point->vb0_offset);
	}
	VkDumpNote("    stage 0x%x: %s, frame %u, command buffer %p%s%s\n", stage, point->what, point->frame, point->cmd, game, mod);
}

// What GPU addresses are bound to, see VkModsAddressBinding: those bound now,
// by where they start, and the last that were let go of. ours is whether it
// was bound or let go of with the lock of dx12/Bridge.h held, which is how
// everything of ours is made and destroyed.
struct AddressRange {
	UINT64 base, size, handle;
	VkObjectType type;
	UINT frame;
	bool ours;
};

const UINT UNBOUND_KEPT = 1 << 16;
static SRWLOCK address_lock = SRWLOCK_INIT;
static std::multimap<UINT64, AddressRange> bound_ranges;
static AddressRange unbound_ranges[UNBOUND_KEPT];
static UINT unbound_next;

void VkModsAddressBinding(bool bound, UINT64 base, UINT64 size, VkObjectType type, UINT64 handle)
{
	AddressRange range = { base, size, handle, type, mods_frame, Dx12ShimLockHeld() };

	AcquireSRWLockExclusive(&address_lock);
	if (bound) {
		bound_ranges.emplace(base, range);
	} else {
		auto same = bound_ranges.equal_range(base);
		for (auto i = same.first; i != same.second; ++i) {
			if (i->second.handle == handle && i->second.type == type) {
				range.ours |= i->second.ours;
				bound_ranges.erase(i);
				break;
			}
		}
		unbound_ranges[unbound_next++ % UNBOUND_KEPT] = range;
	}
	ReleaseSRWLockExclusive(&address_lock);
}

// What one of ours or of the game's an object is, as far as it is still known.
// With the lock of dx12/Bridge.h held.
static const char* whose(VkObjectType type, UINT64 handle)
{
	if (type == VK_OBJECT_TYPE_BUFFER) {
		VkBuffer buffer = (VkBuffer)(uintptr_t)handle;
		bool game;

		for (const auto &mirror : mirrors) {
			if (mirror.second.buffer == buffer)
				return mirror.second.shared ? "a buffer shared with the D3D12 device, as a vertex or index buffer of a mod"
					: "a vertex or index buffer of a mod";
		}
		for (const RetiredMirror &retired : retired_mirrors) {
			if (retired.buffer == buffer)
				return "a vertex or index buffer of a mod, retired";
		}
		for (const Transient &transient : transients) {
			if (transient.buffer == buffer)
				return "a buffer of ours for what mods give the shaders of the game";
		}
		for (const SharedBuffer &shared : shared_buffers) {
			if (shared.buffer == buffer)
				return "a buffer shared with the D3D12 device";
		}
		AcquireSRWLockShared(&memory_lock);
		game = buffers.count(buffer) != 0;
		ReleaseSRWLockShared(&memory_lock);
		if (game)
			return "a buffer of the game";
	} else if (type == VK_OBJECT_TYPE_IMAGE) {
		VkImage image = (VkImage)(uintptr_t)handle;
		bool game;

		for (const auto &texture : mod_textures) {
			if (texture.second.image == image)
				return "an image of a texture of a mod";
		}
		for (const RetiredTexture &retired : retired_textures) {
			if (retired.texture.image == image)
				return "an image of a texture of a mod, retired";
		}
		AcquireSRWLockShared(&image_lock);
		game = game_images.count(image) != 0;
		ReleaseSRWLockShared(&image_lock);
		if (game)
			return "an image of the game";
	} else if (type == VK_OBJECT_TYPE_DEVICE_MEMORY) {
		VkDeviceMemory memory = (VkDeviceMemory)(uintptr_t)handle;

		for (const MirrorBlock *block : mirror_blocks) {
			if (block->memory == memory)
				return "memory of ours for the buffers of mods";
		}
		for (const ImageBlock *block : image_blocks) {
			if (block->memory == memory)
				return "memory of ours for the textures of mods";
		}
		for (const SharedBuffer &shared : shared_buffers) {
			if (shared.memory == memory)
				return "memory shared with the D3D12 device";
		}
	}
	return "nothing known now";
}

static void note_range(const char *what, const AddressRange &range)
{
	VkDumpNote("      %s: object type %d, %llx, 0x%llx + 0x%llx, %s at frame %u (%u frames ago), %s\n", what, range.type,
		range.handle, range.base, range.size, range.ours ? "by us" : "not by us", range.frame, mods_frame - range.frame,
		whose(range.type, range.handle));
}

// With the lock of dx12/Bridge.h held
static void note_address(UINT64 address)
{
	const AddressRange *below = NULL;
	UINT i, found = 0, kept;

	AcquireSRWLockShared(&address_lock);
	if (bound_ranges.empty() && !unbound_next) {
		ReleaseSRWLockShared(&address_lock);
		return;
	}
	for (auto at = bound_ranges.begin(); at != bound_ranges.end() && at->first <= address; ++at) {
		if (address < at->first + at->second.size) {
			note_range("bound there now", at->second);
			found++;
		} else if (!below || at->first + at->second.size > below->base + below->size) {
			below = &at->second;
		}
	}
	if (!found) {
		auto above = bound_ranges.upper_bound(address);
		if (below)
			note_range("nothing bound there; the nearest below", *below);
		if (above != bound_ranges.end())
			note_range("the nearest above", above->second);
	}
	// Latest first
	kept = min(unbound_next, UNBOUND_KEPT);
	for (i = 0, found = 0; i < kept && found < 8; i++) {
		const AddressRange &range = unbound_ranges[(unbound_next - 1 - i) % UNBOUND_KEPT];

		if (range.base <= address && address < range.base + range.size) {
			note_range("let go of there before", range);
			found++;
		}
	}
	if (!found)
		VkDumpNote("      nothing let go of there among the last %u\n", kept);
	ReleaseSRWLockShared(&address_lock);
}

static void note_fault()
{
	static const char *const address_types[] = { "none", "read of memory it may not read", "write of memory it may not write",
		"execution of memory it may not execute", "instruction pointer, not known which", "instruction pointer, invalid",
		"instruction pointer, of the fault" };
	VkDeviceFaultCountsEXT counts = { VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT };
	VkDeviceFaultInfoEXT info = { VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT };
	std::vector<VkDeviceFaultAddressInfoEXT> addresses;
	std::vector<VkDeviceFaultVendorInfoEXT> vendor;
	VkResult result;

	if (!get_fault_info)
		return;
	result = get_fault_info(mods_device, &counts, NULL);
	if (result != VK_SUCCESS) {
		VkDumpNote("  What the fault was could not be asked: %d\n", result);
		return;
	}
	addresses.resize(counts.addressInfoCount);
	vendor.resize(counts.vendorInfoCount);
	info.pAddressInfos = addresses.data();
	info.pVendorInfos = vendor.data();
	counts.vendorBinarySize = 0;
	result = get_fault_info(mods_device, &counts, &info);
	if (result < VK_SUCCESS) {
		VkDumpNote("  What the fault was could not be asked: %d\n", result);
		return;
	}
	VkDumpNote("  The fault, as the driver tells it: %s\n", info.description);
	for (const VkDeviceFaultAddressInfoEXT &address : addresses) {
		VkDumpNote("    %s at 0x%llx (to within 0x%llx)\n", address.addressType < ARRAYSIZE(address_types)
			? address_types[address.addressType] : "an address of a kind not known", address.reportedAddress,
			address.addressPrecision);
		if (address.addressType >= VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT
		    && address.addressType <= VK_DEVICE_FAULT_ADDRESS_TYPE_EXECUTE_INVALID_EXT)
			note_address(address.reportedAddress & ~(address.addressPrecision ? address.addressPrecision - 1 : 0));
	}
	for (const VkDeviceFaultVendorInfoEXT &entry : vendor)
		VkDumpNote("    %s: code 0x%llx, data 0x%llx\n", entry.description, entry.vendorFaultCode, entry.vendorFaultData);
}

// What DRED kept of the D3D12 device. The driver removes it some time after
// the Vulkan device is lost, if at all.
static void note_dred()
{
	HRESULT reason = S_OK;

	for (int waited = 0; waited < 5000; waited += 50) {
		reason = dx12_shim->device->GetDeviceRemovedReason();
		if (reason != S_OK)
			break;
		Sleep(50);
	}
	VkDumpNote("  The D3D12 device: removed reason 0x%x%s\n", reason, reason == S_OK ? " 5 s after the Vulkan device was lost" : "");
	if (reason != S_OK)
		Dx12NoteDred(dx12_shim->device, VkDumpNote);
}

void VkModsDeviceLost(VkQueue queue)
{
	std::vector<VkCheckpointDataNV> data;
	std::vector<VkQueue> queues;
	uint32_t count;

	if (device_lost.exchange(true))
		return;
	draw_path_active = false;

	DesktopGpuFault fault(L"vk");
	Dx12ShimLock();
	if (shader_recovery)
		shader_recovery->lost = true;
	VkDumpNote("*** Frame %u (FRAME_NUMBER %u): the game's Vulkan device has been lost, which a call on queue %p returned. "
		"Nothing is drawn for mods from here on.\n", vk_frame, G->frame_no.load(std::memory_order_relaxed), queue);
	if (dx12_shim && !ShimNative()) {
		UINT64 signalled;
		ID3D12Fence *fence = Dx12ShimFence(&signalled);

		VkDumpNote("  The D3D12 device: removed reason 0x%x; its fence has reached %llu of the %llu signalled, "
			"the last submission of the game that waited for it on the GPU waited for %llu\n",
			dx12_shim->device->GetDeviceRemovedReason(), fence->GetCompletedValue(), signalled, chained_value);
	}
	note_fault();
	note_memory("Now");

	if (get_checkpoints) {
		for (const auto &known : queue_families)
			queues.push_back(known.first);
		if (std::find(queues.begin(), queues.end(), queue) == queues.end())
			queues.push_back(queue);
		for (VkQueue checked : queues) {
			count = 0;
			get_checkpoints(checked, &count, NULL);
			data.assign(count, { VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV });
			if (count)
				get_checkpoints(checked, &count, data.data());
			VkDumpNote("  The last checkpoints the GPU got past on queue %p, by stage of the pipeline:%s\n",
				checked, count ? "" : " none");
			for (uint32_t i = 0; i < count; i++)
				note_checkpoint(data[i].stage, data[i].pCheckpointMarker);
		}
	}
	Dx12ShimUnlock();

	// Without the lock, which the game's other threads still take. dx12_shim
	// does not go away once made.
	if (dx12_shim && !ShimNative())
		note_dred();
}
