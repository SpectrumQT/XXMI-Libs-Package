// Include before util.h (or any header that includes util.h) to get pretty
// version of LockResourceCreationMode:
#include "lock.h"
#include "ShaderStats.h"
#include "ShaderRegex.h"
#include "ShaderRecords.h"

#include "CommandList.h"
#include "CommandSimd.h"
#include "lod/Program.h"
#include "ModAudio.h"
#include <mutex>
#include "desktop/Channel.h"
#include "desktop/Commands.h"
#include "webui/Config.h"

#include "ResourceLoading.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <immintrin.h>
#include <optional>
#include <ranges>
#include <sstream>
#include <utility>
#include <wrl/client.h>
#include <string_view>
#include <system_error>
#include "HackerDevice.h"
#include "HackerContext.h"
#include "Override.h"
#include "D3D11Wrapper.h"
#include "IniHandler.h"
#include "profiling.h"
#include "GpuWatch.h"
#include "ByteCodeReader.h"
#include "cursor.h"
#include "vkeys.h"
#include "dx12/Bridge.h"
#include "dx12/DrawPath.h"
#include "dx12/PipelineRegistry.h"
#include "dx12/PresentPass.h"
#include "dx12/ShimContext.h"
#include "dx12/ShimDevice.h"
#include "vk/VkScope.h"
#include "vk/shim/VkShimBridge.h"


CustomResources customResources;
CustomResourcePools customResourcePools;
std::unordered_map<std::wstring, CustomResourcePool*> custom_resource_pool_path_keys;
CustomShaders customShaders;
ResourceFilters resourceFilters;
ExplicitCommandListSections explicitCommandListSections;
CommandListVariables command_list_globals;
std::vector<CommandListVariable*> persistent_variables;
std::unordered_map<std::wstring, CommandListVariable*> persistent_variable_path_keys;
std::map<std::wstring, float> unknown_variables;
std::vector<CommandList*> registered_command_lists;
VariableWriteLog *variable_write_log;
std::vector<float*> *variable_keep_log;
ParamKeepLog *param_keep_log;
unsigned presentation_owned_depth;
PoolUndoLog *pool_undo_log;
unsigned pool_undo_epoch = 1;
CustomResourceUndoLog *custom_resource_undo_log;
std::vector<PresentationResource> *custom_resource_keep_log;

static CustomResourceSavedState save_custom_resource_state(CustomResource *custom_resource)
{
	const bool video_texture = custom_resource->override_type == CustomResourceType::VIDEO
		&& (!custom_resource->video_binding_overridden || VideoOwnsTexture(custom_resource));
	CustomResourceSavedState state = { custom_resource, custom_resource->resource, custom_resource->view,
		custom_resource->device, custom_resource->stride, custom_resource->source_stride,
		custom_resource->offset, custom_resource->buf_size,
		custom_resource->format, custom_resource->is_null, video_texture, custom_resource->video_binding_overridden,
		custom_resource->vk_buffer_binding, custom_resource->hash_reference,
		custom_resource->hash_reference_size, custom_resource->hash_offset, {}, 0, 0 };
	if (const auto *info = custom_resource->handle_info.get(); info && info->cached_data) {
		state.cached_data = info->cached_data;
		state.cached_data_offset = info->cached_data_offset;
		state.cached_data_size = info->cached_data_size;
	}
	if (state.resource)
		state.resource->AddRef();
	if (state.view)
		state.view->AddRef();
	return state;
}

CustomResourceSavedState SaveCustomResourceState(CustomResource *custom_resource)
{
	auto video_lock = custom_resource->LockVideo();
	return save_custom_resource_state(custom_resource);
}

CustomResource *PresentationResource::Resolve() const
{
	// Undo can restore a proxy. The key still belongs to the pool that accepted the write.
	return pool_key == UINT32_MAX ? resource
		: resource->pool->GetLocalResource(BitCastToFloat(pool_key), false, true);
}

static void save_custom_resource_for_undo(CustomResource *custom_resource)
{
	if (!custom_resource_undo_log || custom_resource->saved_in_undo_epoch == pool_undo_epoch)
		return;
	custom_resource->saved_in_undo_epoch = pool_undo_epoch;
	custom_resource_undo_log->push_back(save_custom_resource_state(custom_resource));
}

void SaveCustomResourceForUndo(CustomResource *custom_resource)
{
	auto video_lock = custom_resource->LockVideo();
	save_custom_resource_for_undo(custom_resource);
}

void RestoreCustomResource(const CustomResourceSavedState &state)
{
	CustomResource *custom_resource = state.custom_resource;
	auto video_lock = custom_resource->LockVideo();

	ID3D11Resource *texture = state.resource;
	ID3D11View *view = state.view;
	ID3D11Device *device = state.device;
	bool is_null = state.is_null;
	if (state.video_texture) {
		VideoResolveBinding(custom_resource->video, texture, view, device);
		is_null = (state.video_binding_overridden && state.is_null) || (!texture && !view);
	}
	custom_resource->video_binding_overridden = state.video_binding_overridden;

	if (custom_resource->view != view) {
		if (custom_resource->view)
			custom_resource->view->Release();
		custom_resource->view = view;
		if (view)
			view->AddRef();
	}
	if (custom_resource->resource != texture) {
		if (custom_resource->resource)
			custom_resource->resource->Release();
		custom_resource->resource = texture;
		if (texture)
			texture->AddRef();
	}
	custom_resource->device = device;
	custom_resource->stride = state.stride;
	if (custom_resource->override_type == CustomResourceType::VIDEO)
		custom_resource->source_stride = state.source_stride;
	custom_resource->offset = state.offset;
	custom_resource->buf_size = state.buf_size;
	custom_resource->format = state.format;
	custom_resource->is_null = is_null;
	custom_resource->vk_buffer_binding = state.vk_buffer_binding;
	custom_resource->hash_reference = state.hash_reference;
	custom_resource->hash_reference_size = state.hash_reference_size;
	custom_resource->hash_offset = state.hash_offset;
	if (state.cached_data) {
		auto info = std::make_unique<ResourceHandleInfo>();
		info->InitializeDataCache(state.cached_data_size, state.cached_data_offset);
		info->cached_data = state.cached_data;
		custom_resource->handle_info = std::move(info);
	} else {
		custom_resource->handle_info.reset();
	}
}

void ReleaseCustomResourceStates(CustomResourceUndoLog &log)
{
	for (CustomResourceSavedState &state : log) {
		if (state.resource)
			state.resource->Release();
		if (state.view)
			state.view->Release();
	}
	log.clear();
}
std::unordered_set<CommandList*> command_lists_profiling;

static unsigned limit_frame(const CommandListState *state)
{
	return state->frame && state->frame->limit_frame ? state->frame->limit_frame : G->frame_no.load(std::memory_order_relaxed);
}
std::unordered_set<CommandListCommand*> command_lists_cmd_profiling;
std::vector<std::shared_ptr<CommandList>> dynamically_allocated_command_lists;


// Adds consistent "3DMigoto" prefix to frame analysis log with appropriate
// level of indentation for the current recursion level. Using a
// macro instead of a function for this to concatenate static strings:
//
// FrameAnalysisLog() is a virtual varargs call that writes nothing unless a
// frame is being analysed or debug logging is on. A command list that runs for
// every draw call gets here dozens of times per draw, so check for that up
// front. All that skips is closing the log file of an analysis that has
// ended, which the next call the game makes on the context does anyway:
#define COMMAND_LIST_LOG(state, fmt, ...) \
	do { \
		if (G->analyse_frame || gLogVerbosity >= LogVerbosity::DEBUG) \
			(state)->mHackerContext->FrameAnalysisLog("3DMigoto%*s " fmt, state->recursion + state->extra_indent, "", __VA_ARGS__); \
	} while (0)

// %f prints the tiny floats an @ identity encodes to as 0.000000,
// so values below 0.001 get nine significant digits instead.
static std::string log_float(float value)
{
	char buf[64];

	sprintf_s(buf, value != 0.0f && fabsf(value) < 0.001f ? "%.9g" : "%f", value);
	return buf;
}


#pragma region CommandListProfiling

struct command_list_profiling_state {
	LARGE_INTEGER list_start_time;
	LARGE_INTEGER cmd_start_time;
	LARGE_INTEGER saved_recursive_time;
};

// Command lists and commands register themselves in the profiling sets the
// first time they run in a collection window. The generation counter lets
// them notice a new window from a cheap compare instead of a set insert on
// every execution, which at thousands of executions per frame was a
// measurable chunk of the "Command lists total" it reports:
static unsigned profiling_generation = 1;

void clear_command_list_profiling()
{
	command_lists_profiling.clear();
	command_lists_cmd_profiling.clear();
	profiling_generation++;
}

static bool profiling_command_lists()
{
	return Profiling::mode == Profiling::Mode::SUMMARY || Profiling::mode == Profiling::Mode::TOP_COMMAND_LISTS;
}

static inline void profile_command_list_start(CommandList *command_list, CommandListState *state,
		command_list_profiling_state *profiling_state)
{
	if (!profiling_command_lists())
		return;

	if (command_list->profiling_generation != profiling_generation) {
		command_list->profiling_generation = profiling_generation;
		command_lists_profiling.insert(command_list);
		command_list->time_spent_inclusive.QuadPart = 0;
		command_list->time_spent_exclusive.QuadPart = 0;
		command_list->executions = 0;
	}

	profiling_state->saved_recursive_time = state->profiling_time_recursive;
	state->profiling_time_recursive.QuadPart = 0;

	QueryPerformanceCounter(&profiling_state->list_start_time);
}

static inline void profile_command_list_end(CommandList *command_list, CommandListState *state,
		command_list_profiling_state *profiling_state)
{
	LARGE_INTEGER list_end_time, duration;

	if (!profiling_command_lists())
		return;

	QueryPerformanceCounter(&list_end_time);
	duration.QuadPart = list_end_time.QuadPart - profiling_state->list_start_time.QuadPart;
	command_list->time_spent_inclusive.QuadPart += duration.QuadPart;
	command_list->time_spent_exclusive.QuadPart += duration.QuadPart - state->profiling_time_recursive.QuadPart;
	command_list->executions++;
	state->profiling_time_recursive.QuadPart = profiling_state->saved_recursive_time.QuadPart + duration.QuadPart;
}

static inline void profile_command_list_cmd_start(CommandListCommand *cmd,
		command_list_profiling_state *profiling_state)
{
	if (Profiling::mode != Profiling::Mode::TOP_COMMANDS)
		return;

	if (cmd->profiling_generation != profiling_generation) {
		cmd->profiling_generation = profiling_generation;
		command_lists_cmd_profiling.insert(cmd);
		cmd->pre_time_spent.QuadPart = 0;
		cmd->post_time_spent.QuadPart = 0;
		cmd->pre_executions = 0;
		cmd->post_executions = 0;
	}

	QueryPerformanceCounter(&profiling_state->cmd_start_time);
}

static inline void profile_command_list_cmd_end(CommandListCommand *cmd, CommandListState *state,
		command_list_profiling_state *profiling_state)
{
	LARGE_INTEGER end_time;

	if (Profiling::mode != Profiling::Mode::TOP_COMMANDS)
		return;

	QueryPerformanceCounter(&end_time);
	if (state->post) {
		cmd->post_time_spent.QuadPart += end_time.QuadPart - profiling_state->cmd_start_time.QuadPart;
		cmd->post_executions++;
	} else {
		cmd->pre_time_spent.QuadPart += end_time.QuadPart - profiling_state->cmd_start_time.QuadPart;
		cmd->pre_executions++;
	}
}

static void forget_active_check_texture_bindings(CommandListState *state, const CommandListCommand *command = nullptr);
void invalidate_resolved_resources(CommandListState *state)
{
	for (unsigned i = 0; i < state->resolved_count; i++)
		state->resolved_resources[i].Release();

	state->resolved_count = 0;
}

// "this" may be a view of any slot in the range.
// A dropped entry in the middle leaves a hole that is only reused once the entries after it are gone.
static void invalidate_resolved_slots(CommandListState *state, ResourceCopyTargetType type, wchar_t shader_type,
		unsigned first, unsigned count = 1)
{
	for (unsigned i = 0; i < state->resolved_count; i++) {
		const ResolvedResourceKey &key = state->resolved_resources[i].key;

		if (key.type == ResourceCopyTargetType::THIS_RESOURCE
				|| (key.type == type && key.shader_type == shader_type && key.slot - first < count))
			state->resolved_resources[i].Release();
	}

	while (state->resolved_count && state->resolved_resources[state->resolved_count - 1].key.type == ResourceCopyTargetType::INVALID)
		state->resolved_count--;
}

// Drops every resolve on the way in and again when it goes out of scope,
// for a function that binds, has more than one way out and evaluates expressions in between.
// OWN_SLOT is for a bind that drops only the resolves of its own slot, which it does itself.
enum class ResolvedInvalidation { ALL, OWN_SLOT };

struct InvalidateResolvedAround {
	CommandListState *state;
	bool enabled;

	InvalidateResolvedAround(CommandListState *state, ResolvedInvalidation mode) : state(state), enabled(mode == ResolvedInvalidation::ALL)
	{
		if (enabled)
			invalidate_resolved_resources(state);
	}
	~InvalidateResolvedAround()
	{
		if (enabled)
			invalidate_resolved_resources(state);
	}
};

// A cb bind the runtime may have rejected is dropped from the cache by the flush,
// so the resolves of that slot are as stale as after a write.
struct ResolvedSlotInvalidator : SlotCache::DropListener {
	CommandListState *state;

	ResolvedSlotInvalidator(CommandListState *state) : state(state) {}

	void OnSlotDropped(wchar_t shader_type, unsigned slot) override
	{
		invalidate_resolved_slots(state, ResourceCopyTargetType::CONSTANT_BUFFER, shader_type, slot);
	}
};

static void flush_slot_cache(CommandListState *state)
{
	if (!state->slot_cache)
		return;
	ResolvedSlotInvalidator invalidator(state);

	state->slot_cache->Flush(state->mOrigContext1, invalidator);
}

static void forget_command_bindings(CommandListState *state)
{
	state->mHackerContext->ForgetCheckTextureOverrideResults();
	state->mHackerContext->ForgetGameBindings();
}

unsigned CommandListState::resolve_srv_range(wchar_t stage, unsigned first, unsigned count) const
{
	if (binding_scope && stage == binding_scope->mapped_stage)
		return UINT_MAX;
	if (pixel_slots && stage == L'p' && !mHackerContext->mCurrentPixelShaderHandle)
		return pixel_slots->resolve_range(first, count);
	return first;
}

static void forget_written_slots(CommandListCommand *command, CommandListState *state)
{
	if (state->binding_scope) {
		forget_command_bindings(state);
		return;
	}
	unsigned first = command->bound_first_slot;
	if (command->bound_type == ResourceCopyTargetType::SHADER_RESOURCE)
		first = state->resolve_srv_range(command->bound_shader_type, first, command->bound_slot_count);
	if (first == UINT_MAX) {
		forget_command_bindings(state);
		return;
	}
	state->mHackerContext->ForgetCheckTextureOverrideResults(command->bound_type,
			command->bound_shader_type, first, command->bound_slot_count);
	state->mHackerContext->ForgetGameBindings(command->bound_type,
			command->bound_shader_type, first, command->bound_slot_count);
}

static void run_binding(CommandListCommand *command, CommandListState *state)
{
	if (state->active_check_texture_bindings)
		forget_active_check_texture_bindings(state, command);
	command->run(state);
	forget_written_slots(command, state);
}

static void begin_binding_changes(CommandListState *state)
{
	// A command may read temporary bindings and restore them before returning.
	if (state->active_check_texture_bindings)
		forget_active_check_texture_bindings(state);
	forget_command_bindings(state);
}

static void run_with_binding_changes(CommandListCommand *command, CommandListState *state)
{
	begin_binding_changes(state);
	command->run(state);
	forget_command_bindings(state);
}

struct CommandProgram {
	enum class Op : uint8_t {
		BranchFalse, CachedBranch, Select, Path, Jump, Call, Link, Assign, Parameter, Bind, Execute, ExecuteWithChanges,
		Draw, VulkanCompute, VulkanBinding
	};
	struct Instruction {
		CommandListCommand *command;
		Op op;
		uint16_t cache{};
		uint32_t operand;
		uint32_t target{};
		uint32_t batch{};

		Instruction(CommandListCommand *command, Op op, uint32_t operand = 0)
			: command(command), op(op), operand(operand) {}
	};
	struct Value {
		CommandListExpression *expression;
		const float *right{}, *left{};
		const ExpressionStep *operation{};

		explicit Value(CommandListExpression &expression);
		float evaluate(CommandListState *state, HackerDevice *device = nullptr) const;
	};
	struct CachePlan {
		static constexpr size_t max_inputs = 4;
		struct Slot {
			uint64_t id;
			UINT inputs[max_inputs];
			unsigned control;
			union {
				uint32_t next;
				float value;
			};
		};
		uint64_t id{};
		std::array<CommandListOperand *, max_inputs> inputs{};

		bool track(CommandListEvaluatable *node);
		Slot &lookup(bool &hit) const;
	};
	struct Path {
		struct Input {
			const float *variable;
			int param;
			float DirectX::XMFLOAT4::*component;

			bool operator==(const Input &) const = default;
			UINT bits() const {
				return std::bit_cast<UINT>(variable ? *variable : G->iniParams[param].*component);
			}
		};
		static constexpr unsigned max_inputs = 32;
		uint64_t id{};
		std::vector<Input> inputs;
		std::vector<uint32_t> dependencies;

		bool track(CommandListEvaluatable *node, uint32_t &mask, const std::vector<Input> &writes);
		uint32_t run(const CommandProgram &program, uint32_t start, CommandListState *state) const;
	};
	struct Selection {
		const float *variable;
		unsigned first;
		uint32_t fallback;
		std::vector<uint32_t> targets;
	};
	std::vector<Selection> selections;
	std::vector<Path> paths;
	std::vector<Instruction> code;
	std::vector<Value> values;
	std::vector<CommandList*> calls;
	std::vector<CachePlan> caches;
	struct DrawBatch {
		struct Input {
			CommandListOperand *operand;
			UINT bits{};
		};
		std::vector<Input> inputs;
		std::vector<ModDraw> draws;
		DrawCommand *first{};
		uint32_t end{}, next{};
		unsigned control{};
		bool indexed{};

		bool track(CommandListEvaluatable *node);
	};
	mutable std::vector<DrawBatch> batches;
	struct VulkanCommands;
	std::unique_ptr<VulkanCommands> vulkan;

	unsigned inline_depth{};
	bool guarded = false;
	void compile(CommandList &list, unsigned depth = 0, unsigned nested = 0);
	void compile_call(CommandList &target, bool post, unsigned depth, unsigned nested);
	void specialize();
	void plan_draws();
	ModDraw arguments(const Instruction &instruction, CommandListState *state) const;
	void draw(const Instruction &instruction, CommandListState *state, ShimShader *compute) const;
	bool try_draw_batch(const Instruction &instruction, size_t &pc, CommandListState *state) const;
	void plan_caches();
	void plan_selections();
	size_t plan_path(uint32_t start);
	void assign(const Instruction &instruction, CommandListState *state) const;
	float assignment_value(const Instruction &inst, CommandListState *state) const;
	uint32_t branch(uint32_t pc, CommandListState *state, HackerDevice *device = nullptr) const;
	bool can_run(const CommandList &list, const CommandListState &state) const;
	void execute(CommandListState *state, ShimShader *compute = nullptr) const;
	static void call(CommandList &list, CommandListState *state, bool recursive);
};

struct CommandProgram::VulkanCommands {
	struct Binding {
		enum Kind : uint8_t { Srv, ComputeUav, Constant, Region, Snapshot };
		const CustomResource *source;
		Dx12ShaderStage stage;
		Kind kind;
		UINT slot;
		mutable UINT64 source_id{}, destination_id{};

		bool apply(ResourceCopyOperation &copy, CommandListState *state) const;
	};
	std::vector<Binding> bindings;
	bool dispatch_only = false;

	bool compile_binding(ResourceCopyOperation &copy);
	static void run_compute(RunCustomShaderCommand &cmd, CommandListState *state);
	void bind(const Instruction &instruction, CommandListState *state) const;
};

bool CommandProgram::can_run(const CommandList &list, const CommandListState &state) const
{
	return !state.binding_scope && state.post == list.post && state.recursion + int(inline_depth) < MAX_COMMAND_LIST_RECURSION &&
		(!vulkan || (state.shim && ShimNative()));
}

static std::optional<PixelSlotMap> match_material(CommandListState *state, const CommandList &list);
static void collect_material_conditions(CommandList &list);

static void _RunCommandList(CommandList *command_list, CommandListState *state, bool recursive=true)
{
	CommandList::Commands::iterator i;
	command_list_profiling_state profiling_state;

	command_list = command_list->ResolveCommandList();
	
	if (state->recursion > MAX_COMMAND_LIST_RECURSION) {
		LogOverlayW(LOG_WARNING, L"Command list recursion limit exceeded! Circular reference?\n - [%ls]\n", command_list->ini_section.c_str());
		return;
	}

	if (command_list->commands.empty())
		return;
	std::optional<PixelSlotMap> slots;
	if (!state->pixel_slots && command_list->material_scope() &&
	    state->mHackerContext->IsDx12ShimContext() && !state->mHackerContext->mCurrentPixelShaderHandle) {
		if (!state->post)
			slots = match_material(state, *command_list);
		if (command_list->material_peer && state->mHackerContext->InDrawCommandLists(state->call_info)) {
			// The pre commands may already have replaced the textures used for identification.
			auto &saved = state->mHackerContext->material_restores;
			const auto *post = state->post ? command_list : command_list->material_peer;
			auto it = std::ranges::find_if(saved, [post](const auto &entry) { return entry.first == post; });
			if (state->post) {
				if (it != saved.end())
					slots = it->second;
			} else if (it != saved.end()) {
				if (slots)
					it->second = *slots;
				else
					saved.erase(it);
			} else if (slots) {
				saved.emplace_back(post, *slots);
			}
		}
		if (slots)
			state->pixel_slots = &*slots;
	}
	if (command_list->program && command_list->program->can_run(*command_list, *state) &&
			state->pass == CommandListPass::NORMAL && !G->analyse_frame &&
			Profiling::mode == Profiling::Mode::NONE && !Profiling::Spike::threshold && !GpuWatch::enabled &&
			gLogVerbosity < LogVerbosity::DEBUG) {
		state->recursion += recursive;
		command_list->program->execute(state);
		state->recursion -= recursive;
		if (slots)
			state->pixel_slots = nullptr;
		return;
	}
	// The branches of an if and linked lists are part of the section
	// that runs them
	Profiling::Spike::SectionTime section_time(recursive ? command_list->ini_section.c_str() : nullptr, command_list->post);

	if (recursive) {
		COMMAND_LIST_LOG(state, "%s {\n", state->post ? "post" : "pre");
		state->recursion++;
	}

	profile_command_list_start(command_list, state, &profiling_state);

	// Read per list, not per command: these are off for nearly every command
	// list a game runs, and the call and the string it would name are then
	// pure overhead on each command of the list:
	const bool profile_commands = Profiling::mode == Profiling::Mode::TOP_COMMANDS;
	const bool spike_commands = Profiling::Spike::threshold && dx12_shim;
	auto *trace = G->analyse_frame ? DesktopAnalysis::commands : nullptr;

	for (i = command_list->commands.begin(); i < command_list->commands.end() && !state->aborted; i++) {
		bool presentation_owned = false;
		if (state->pass != CommandListPass::NORMAL && !(*i)->frame_state) {
			if (state->pass == CommandListPass::BOUNDARY)
				continue;
			presentation_owned = true;
			presentation_owned_depth++;
		}
		if (profile_commands)
			profile_command_list_cmd_start(i->get(), &profiling_state);
		Profiling::Spike::CommandScope spike_command(
			spike_commands, spike_commands ? (*i)->ini_line.c_str() : nullptr);
		const bool record = trace && !dynamic_cast<ShaderResourceBatch*>(i->get()) &&
			!dynamic_cast<ConstantAssignmentBatch*>(i->get()) && !dynamic_cast<CheckTextureOverrideBatch*>(i->get());
		DesktopAnalysis::CommandBatch::Item item(record ? trace : nullptr, (*i)->ini_line, state->post, &command_list->ini_section);
		if ((*i)->leaves_bindings_alone)
			(*i)->run(state);
		else if ((*i)->binds_known_slots)
			run_binding(i->get(), state);
		else
			run_with_binding_changes(i->get(), state);
		if (profile_commands)
			profile_command_list_cmd_end(i->get(), state, &profiling_state);
		if (presentation_owned)
			presentation_owned_depth--;
	}

	profile_command_list_end(command_list, state, &profiling_state);
	if (slots)
		state->pixel_slots = nullptr;

	if (recursive) {
		state->recursion--;
		COMMAND_LIST_LOG(state, "}\n");
	}
}

#pragma endregion CommandListProfiling


#pragma region InputLayoutOverride

static void RealignInputLayoutOffsets(
	std::vector<D3D11_INPUT_ELEMENT_DESC>& elements, size_t modified_index, UINT original_offset, DXGI_FORMAT original_format, INT size_delta
)
{
	const UINT inputSlot = elements[modified_index].InputSlot;

	//LogInfo("RealignInputLayoutOffsets: index=%zu slot=%u originalOffset=%u sizeDelta=%d\n", modifiedIndex, inputSlot, originalOffset, sizeDelta);

	for (size_t i = 0; i < elements.size(); ++i)
	{
		if (i == modified_index)
			continue;

		D3D11_INPUT_ELEMENT_DESC& element = elements[i];

		if (element.InputSlot != inputSlot)
			continue;

		if (element.AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT)
			continue;

		UINT boundary = original_offset + dxgi_format_size(original_format);

		if (element.AlignedByteOffset >= boundary) {
			//LogInfo("  Element %zu offset %u -> %u\n", i, element.AlignedByteOffset, static_cast<UINT>(static_cast<INT>(element.AlignedByteOffset) + sizeDelta));
			element.AlignedByteOffset = static_cast<UINT>(static_cast<INT>(element.AlignedByteOffset) + size_delta);
		}
	}
}

static bool MatchesInputLayoutOverride(const D3D11_INPUT_ELEMENT_DESC& element, const InputLayoutElementOverride::Match& match)
{
	//LogInfo("Matching override: semantic=%s index=%u slot=%u format=%s offset=%u | "
	//	"match: semantic=%s index=%u slot=%u format=%s offset=%u\n",
	//	element.SemanticName ? element.SemanticName : "<null>",
	//	element.SemanticIndex,
	//	element.InputSlot,
	//	TexFormatStr(element.Format),
	//	element.AlignedByteOffset,
	//	match.semantic_name.empty() ? "<any>" : match.semantic_name.c_str(),
	//	match.semantic_index,
	//	match.input_slot,
	//	TexFormatStr(match.format),
	//	match.aligned_byte_offset);

	if (!match.semantic_name.empty())
	{
		if (!element.SemanticName)
			return false;

		if (strcmp(match.semantic_name.c_str(), element.SemanticName))
			return false;
	}

	if (match.semantic_index != UINT32_MAX && match.semantic_index != element.SemanticIndex)
		return false;

	if (match.input_slot != UINT32_MAX && match.input_slot != element.InputSlot)
		return false;

	if (match.format != DXGI_FORMAT_UNKNOWN && match.format != element.Format)
		return false;

	if (match.format_byte_size != UINT32_MAX && match.format_byte_size != dxgi_format_size(element.Format))
		return false;

	if (match.aligned_byte_offset != UINT32_MAX && match.aligned_byte_offset != element.AlignedByteOffset)
		return false;

	return true;
}

static void ApplyInputLayoutOverride(D3D11_INPUT_ELEMENT_DESC& element, const InputLayoutElementOverride::Replace& replace)
{
	//LogInfo("Applying override to %s\n", element.SemanticName ? element.SemanticName : "<null>");

	if (!replace.semantic_name.empty())
	{
		//LogInfo("  SemanticName: %s -> %s\n", element.SemanticName ? element.SemanticName : "<null>", replace.semantic_name.c_str());
		element.SemanticName = replace.semantic_name.c_str();
	}

	if (replace.semantic_index != UINT32_MAX)
	{
		//LogInfo("  SemanticIndex: %u -> %u\n", element.SemanticIndex, replace.semantic_index);
		element.SemanticIndex = replace.semantic_index;
	}

	if (replace.format != DXGI_FORMAT_UNKNOWN)
	{
		//LogInfo("  Format: %s -> %s\n", TexFormatStr(element.Format), TexFormatStr(replace.format));
		element.Format = replace.format;
	}

	if (replace.aligned_byte_offset != UINT32_MAX)
	{
		//LogInfo("  Offset: %u -> %u\n", element.AlignedByteOffset, replace.aligned_byte_offset);
		element.AlignedByteOffset = replace.aligned_byte_offset;
	}
}

static bool ApplyInputLayoutOverrides(std::vector<D3D11_INPUT_ELEMENT_DESC>& elements, CommandListState* state)
{
	bool modified = false;

	//LogInfo("ApplyInputLayoutOverrides: element count=%zu\n", elements.size());

	for (size_t i = 0; i < elements.size(); ++i)
	{
		D3D11_INPUT_ELEMENT_DESC& element = elements[i];

		const DXGI_FORMAT original_format = element.Format;
		const UINT original_offset = element.AlignedByteOffset;

		bool element_modified = false;

		for (const auto& element_override : state->input_layout_overrides)
		{
			if (!MatchesInputLayoutOverride(element, element_override->match))
				continue;

			ApplyInputLayoutOverride(element, element_override->replace);
			element_modified = true;
		}

		if (!element_modified)
			continue;

		//LogInfo("Element %zu modified\n", i);

		if ((element.Format != original_format) && (original_offset != D3D11_APPEND_ALIGNED_ELEMENT))
		{
			INT size_delta = static_cast<INT>(dxgi_format_size(element.Format)) - static_cast<INT>(dxgi_format_size(original_format));

			//LogInfo("Format changed: old=%s new=%s sizeDelta=%d\n",
			//	TexFormatStr(original_format), TexFormatStr(element.Format), size_delta);

			if (size_delta != 0)
				RealignInputLayoutOffsets(elements, i, original_offset, original_format, size_delta);
		}

		modified = true;
	}

	return modified;
}

static void UpdateInputLayout(const wchar_t* ini_section, CommandListState* state)
{
	//LogInfo("UpdateInputLayout called\n");

	HackerInputLayout* current_layout = nullptr;

	if (dx12_shim)
		state->mHackerContext->Dx12PublishInputLayout();

	state->mHackerContext->IAGetInputLayout(reinterpret_cast<ID3D11InputLayout**>(&current_layout));

	if (!current_layout)
		return;

	//LogInfo("Original InputLayout elements: %u\n", current_layout->GetElementCount());
	//for (UINT i = 0; i < current_layout->GetElementCount(); i++)
	//{
	//	const auto& e = current_layout->GetElements()[i];

	//	LogInfo("[%u] %s index=%u slot=%u format=%s offset=%u\n",
	//		i,
	//		e.SemanticName ? e.SemanticName : "<null>",
	//		e.SemanticIndex,
	//		e.InputSlot,
	//		TexFormatStr(e.Format),
	//		e.AlignedByteOffset);
	//}

	std::vector<D3D11_INPUT_ELEMENT_DESC> elements(current_layout->GetElements(), current_layout->GetElements() + current_layout->GetElementCount());

	//LogInfo("ApplyInputLayoutOverrides: override count=%zu\n", state->input_layout_overrides.size());

	//for (size_t i = 0; i < state->input_layout_overrides.size(); i++)
	//{
	//	const auto& o = state->input_layout_overrides[i];

	//	LogInfo("Override[%zu]: semantic='%s' index=%u slot=%u format=%s\n",
	//		i,
	//		o->match.semantic_name.empty() ? "<empty>" : o->match.semantic_name.c_str(),
	//		o->match.semantic_index,
	//		o->match.input_slot,
	//		TexFormatStr(o->replace.format));
	//}

	if (ApplyInputLayoutOverrides(elements, state))
	{
		ID3D11InputLayout* new_layout = nullptr;

		HRESULT hr = state->mHackerDevice->CreateCustomInputLayout(
			elements.data(), static_cast<UINT>(elements.size()), current_layout->GetShaderSignature(), current_layout->GetShaderSignatureSize(), &new_layout
		);

		if (SUCCEEDED(hr) && new_layout)
		{

			//HackerInputLayout* new_lay = static_cast<HackerInputLayout*>(new_layout);

			//LogInfo("NEW InputLayout elements: %u\n", new_lay->GetElementCount());
			//for (UINT i = 0; i < new_lay->GetElementCount(); i++)
			//{
			//	const auto& e = new_lay->GetElements()[i];

			//	LogInfo("[%u] %s index=%u slot=%u format=%s offset=%u\n",
			//		i,
			//		e.SemanticName ? e.SemanticName : "<null>",
			//		e.SemanticIndex,
			//		e.InputSlot,
			//		TexFormatStr(e.Format),
			//		e.AlignedByteOffset);
			//}

			state->mHackerContext->DeferInputLayoutOverride(static_cast<HackerInputLayout*>(new_layout));
		}
		else
		{
			LogOverlayW(LOG_WARNING, L"Failed to create modified InputLayout\n - [%ls]\n", ini_section);
		}
	}

	current_layout->Release();

	state->input_layout_overrides.clear();
}

#pragma endregion InputLayoutOverride


#pragma region CommandListRuntimePart1

bool HackerContext::FlushIniParams()
{
	if (!mHackerDevice->mIniTexture)
		return false;
	auto *context = GetPassThroughOrigContext1();
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_INI_PARAMS);
	const size_t bytes = sizeof(DirectX::XMFLOAT4) * G->iniParams.size();
	if (IsDx12ShimContext() && !ShimNative()) {
		const auto *texture = ShimResourceOf(mHackerDevice->mIniTexture);
		if ((texture->write_pending || (texture->version && texture->version == texture->shadow_version)) &&
		    texture->shadow.size() == bytes && !memcmp(texture->shadow.data(), G->iniParams.data(), bytes))
			return true;
	}
	D3D11_MAPPED_SUBRESOURCE mappedResource;
	if (FAILED(context->Map(mHackerDevice->mIniTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource))) {
		LogInfo("CommandListFlushState: Map failed\n");
		return false;
	}
	const size_t private_bytes = material_params.size() * sizeof(DirectX::XMFLOAT4);
	memcpy(mappedResource.pData, G->iniParams.data(), bytes - private_bytes);
	if (private_bytes)
		memcpy(static_cast<BYTE*>(mappedResource.pData) + (bytes - private_bytes), material_params.data(), private_bytes);
	context->Unmap(mHackerDevice->mIniTexture, 0);
	Profiling::iniparams_updates++;
	return true;
}

static void CommandListFlushState(CommandListState* state)
{
	if (state->update_params && state->mHackerContext->FlushIniParams())
		state->update_params = false;
}

static bool direct_shim_commands()
{
	// The Vulkan fallback still transfers resources between two devices.
	return ShimNative() || !VkModsHaveDevice();
}

static HWND CommandListWindow(const CommandListState *state)
{
	if (state->present)
		return state->present->window.hwnd;
	return ShimNative() ? VkShimPresentWindow() : G->hWnd;
}

static void RunCommandListComplete(HackerDevice *mHackerDevice,
		HackerContext *mHackerContext,
		CommandList *command_list,
		DrawCallInfo *call_info,
		ID3D11Resource **resource,
		ID3D11View *view,
		bool post, const CommandListFrame *frame = nullptr,
		CommandListPass pass = CommandListPass::NORMAL, PresentInput *present = nullptr)
{
	// Empty command lists are common (the built-in Clear* lists and shader
	// overrides that only use the old style filters are empty unless the
	// user defines them) and _RunCommandList() would return immediately for
	// them anyway, so bail out before constructing the state:
	auto *list = command_list->ResolveCommandList();
	if (list->commands.empty()) {
		if (present && pass != CommandListPass::BOUNDARY)
			present->window.clear();
		return;
	}
	// A shader patch can require the draw even when its callbacks have no work.
	// Read the guards at entry, since pre commands may change the post conditions.
	if (call_info && list->program && list->program->guarded && list->post == post &&
			!list->material_scope() && !list->runtime_populated && pass == CommandListPass::NORMAL &&
			mHackerContext->IsDx12ShimContext() && !G->analyse_frame && !GpuWatch::enabled &&
			Profiling::mode == Profiling::Mode::NONE && gLogVerbosity < LogVerbosity::DEBUG &&
			list->program->branch(0, nullptr, mHackerDevice) == list->program->code.size())
		return;
	Profiling::Spike::Scope spike(Profiling::Spike::COMMAND_LIST, command_list->ini_section.c_str());
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_OTHER, true);

	CommandListState state;
	state.mHackerDevice = mHackerDevice;
	state.mHackerContext = mHackerContext;
	state.mOrigDevice1 = mHackerDevice->GetPassThroughOrigDevice1();
	state.mOrigContext1 = mHackerContext->GetPassThroughOrigContext1();
	// Shim bindings already track inherited game views and buffer windows.
	if (!mHackerContext->IsDx12ShimContext())
		state.slot_cache = &mHackerContext->mSlotCache;
	else if (state.mOrigContext1 == dx12_shim->shim_context && !G->analyse_frame && direct_shim_commands())
		state.shim = dx12_shim->shim_context;

	state.call_info = call_info;
	state.resource = resource;
	state.view = view;
	state.view_resource_pending = view != nullptr;
	state.post = post;
	state.frame = frame;
	state.pass = pass;
	state.present = present;

	// Every resource this run reads is resolved once,
	// however many conditions and properties ask for it, until something binds:
	ResolvedResourceScope resolved(&state);

	if (!post && !state.input_layout_overrides.empty())
		UpdateInputLayout(command_list->ini_section.c_str(), &state);

	_RunCommandList(command_list, &state);
	if (present && pass != CommandListPass::BOUNDARY)
		present->window.publish(present->regions);
	CommandListFlushState(&state);
}

// No run is live at a scope boundary, so there are no resolves to invalidate.
struct NoopDropListener : SlotCache::DropListener {
	void OnSlotDropped(wchar_t shader_type, unsigned slot) override {}
};
static NoopDropListener scope_drop_listener;

void FlushSlotCache(HackerContext *mHackerContext)
{
	mHackerContext->mSlotCache.Flush(mHackerContext->GetPassThroughOrigContext1(), scope_drop_listener);
}

void EndSlotCacheScope(HackerContext *mHackerContext)
{
	FlushSlotCache(mHackerContext);
	mHackerContext->mSlotCache.Reset();
}

void RunCommandListInScope(HackerDevice *mHackerDevice,
		HackerContext *mHackerContext,
		CommandList *command_list,
		DrawCallInfo *call_info,
		bool post, const CommandListFrame *frame, CommandListPass pass)
{
	ID3D11Resource **resource = NULL;
	if (call_info)
		resource = (ID3D11Resource**)call_info->indirect_buffer;

	RunCommandListComplete(mHackerDevice, mHackerContext, command_list,
		call_info, resource, NULL, post, frame, pass);
}

void RunPresentCommandList(HackerDevice *device, HackerContext *context,
		const PresentWindow &window, WheelDeltas wheel, const CommandListFrame *frame, CommandListPass pass)
{
	PresentInput input{window, wheel};
	RunCommandListComplete(device, context, &G->present_command_list, nullptr, nullptr, nullptr,
		false, frame, pass, &input);
	EndSlotCacheScope(context);
}

void RunCommandList(HackerDevice *mHackerDevice,
		HackerContext *mHackerContext,
		CommandList *command_list,
		DrawCallInfo *call_info,
		bool post, const CommandListFrame *frame, CommandListPass pass)
{
	RunCommandListInScope(mHackerDevice, mHackerContext, command_list, call_info, post, frame, pass);
	EndSlotCacheScope(mHackerContext);
}

void RunResourceCommandList(HackerDevice *mHackerDevice,
		HackerContext *mHackerContext,
		CommandList *command_list,
		ID3D11Resource **resource,
		bool post)
{
	RunCommandListComplete(mHackerDevice, mHackerContext, command_list,
			NULL, resource, NULL, post);
	EndSlotCacheScope(mHackerContext);
}

void RunViewCommandList(HackerDevice *mHackerDevice,
		HackerContext *mHackerContext,
		CommandList *command_list,
		ID3D11View *view,
		bool post)
{
	ID3D11Resource *res = NULL;
	if (command_list->ResolveCommandList()->commands.empty())
		return;

	RunCommandListComplete(mHackerDevice, mHackerContext, command_list,
			NULL, &res, view, post);
	EndSlotCacheScope(mHackerContext);

	if (res)
		res->Release();
}

static void note_frame_state_commands(CommandList *list);
static void classify_present_readbacks();
static void analyse_shim_custom_shaders();

enum class ExpressionInputs { Globals, Draw, GraphicsCondition };
static bool expression_is_stateless(CommandListEvaluatable *evaluatable, ExpressionInputs inputs = ExpressionInputs::Globals);

namespace ModAudio {
static std::unordered_map<wstring, unsigned> names;
struct Condition {
	unsigned index;
	CommandListExpression expression;
};
static std::vector<Condition> conditions;

struct Modulation {
	CommandListExpression volume, rate;

	Levels evaluate(HackerDevice *device)
	{
		return {volume.evaluatable ? volume.evaluate(nullptr, device) : 1,
				rate.evaluatable ? rate.evaluate(nullptr, device) : 1};
	}
};
static std::vector<std::shared_ptr<Modulation>> modulations;

void ResetCommands()
{
	names.clear();
	conditions.clear();
	modulations.clear();
}

bool RegisterSound(const wstring &name, unsigned index, const wstring &condition, const wstring &ini_namespace,
		const wstring &volume, const wstring &rate)
{
	auto parse = [&](CommandListExpression &expression, const wstring &input) {
		return input.empty() || (expression.parse(&input, &ini_namespace, nullptr) &&
				expression_is_stateless(expression.evaluatable.get()));
	};
	std::shared_ptr<Modulation> modulation;
	if (!volume.empty() || !rate.empty()) {
		modulation = std::make_shared<Modulation>();
		if (!parse(modulation->volume, volume) || !parse(modulation->rate, rate))
			return false;
	}
	if (!condition.empty()) {
		CommandListExpression expression;
		if (!parse(expression, condition))
			return false;
		conditions.push_back({index, std::move(expression)});
	}
	modulations.push_back(std::move(modulation));
	auto id = name;
	std::transform(id.begin(), id.end(), id.begin(), ::towlower);
	names.emplace(std::move(id), index);
	return true;
}

void Frame(HackerDevice *device)
{
	if (names.empty() || dx12_mods_disabled || !G->gConfigInitialized || G->gReloadConfigPending || !BeginFrame())
		return;
	for (auto &[index, expression] : conditions) {
		float result = expression.evaluate(nullptr, device);
		if (!std::isfinite(result))
			continue;
		bool value = result != 0;
		if (ConditionFired(index, value))
			UpdateCondition(index, value, modulations[index] ? modulations[index]->evaluate(device) : Levels{});
	}
	for (auto index : ActiveModulations())
		UpdateLevels(index, modulations[index]->evaluate(device));
}

class SoundCommand final : public CommandListCommand {
public:
	enum class Action { Play, Stop, Trigger };
	Command command;
	Action action;
	std::unique_ptr<CommandListExpression> argument, rate;
	std::shared_ptr<Modulation> modulation;

	explicit SoundCommand(unsigned index) : command(index), modulation(modulations[index]) { leaves_bindings_alone = true; }

	bool optimise(HackerDevice *device) override
	{
		bool changed = argument && argument->optimise(device);
		return (rate && rate->optimise(device)) || changed;
	}

	void run(CommandListState *state) override
	{
		if (dx12_mods_disabled)
			return;
		if (state->frame && state->frame->replay &&
				(!state->frame->first_picture || !presentation_owned_depth))
			return;
		float value = argument ? argument->evaluate(state) : 1;
		if (!std::isfinite(value))
			return;
		if (action == Action::Stop) {
			if (!argument)
				command.stop();
			else if (value >= 0 && double(value) < UINT32_MAX)
				command.stop(unsigned(value));
			return;
		}
		auto levels = modulation ? modulation->evaluate(state->mHackerDevice) : Levels{};
		unsigned frame = state->frame ? state->frame->number : G->frame_no.load(std::memory_order_relaxed);
		if (action == Action::Trigger)
			command.trigger(value != 0, state->call_info != nullptr, frame, levels);
		else
			command.play(value, state->call_info != nullptr, frame, rate ? rate->evaluate(state) : 1, levels);
	}
};
}

void LodProgram::compile_textures()
{
	using Type = ResourceCopyTargetType;
	using Mode = ResourceCopyTargetEvaluationMode;
	std::unordered_map<const CustomResource *, const CustomResource *> copies;
	std::unordered_map<std::filesystem::path, uint32_t> files;
	std::vector<ResourceCopyOperation *> inputs, outputs;
	for (auto *list : registered_command_lists) {
		for (const auto &command : list->commands) {
			auto *op = dynamic_cast<ResourceCopyOperation *>(command.get());
			if (!op)
				continue;
			auto &dst = op->dst;
			const auto *src = op->src.StaticCustomResource();
			if (auto *target = dst.StaticCustomResource()) {
				// A generated texture can start as a copy of the material and then be
				// modified through a UAV. Multiple possible initializers have no unique origin.
				if (!src || src->filename.empty() || src->written_by_command_list ||
				    op->options != ResourceCopyOptions::COPY || op->src.evaluation_mode != Mode::RESOURCE ||
				    dst.evaluation_mode != Mode::RESOURCE)
					src = nullptr;
				auto [it, first] = copies.try_emplace(target, src);
				if (!first && it->second != src)
					it->second = nullptr;
				continue;
			}
			if (list->post || !src || op->options != ResourceCopyOptions::REFERENCE ||
			    op->src.evaluation_mode != Mode::RESOURCE || dst.evaluation_mode != Mode::RESOURCE ||
			    dst.slot_expression || dst.slot_filter)
				continue;
			if (dst.type == Type::THIS_RESOURCE && !src->filename.empty() && !src->written_by_command_list) {
				files.try_emplace(std::filesystem::path(src->filename).lexically_normal(), 0);
				inputs.push_back(op);
			} else if (dst.type == Type::SHADER_RESOURCE && dst.shader_type == L'p') {
				outputs.push_back(op);
			}
		}
	}
	uint32_t next = 0;
	for (auto *op : outputs) {
		const auto *source = op->src.StaticCustomResource();
		if (auto copy = copies.find(source); copy != copies.end())
			source = copy->second;
		if (!source || source->written_by_command_list || source->filename.empty())
			continue;
		auto file = files.find(std::filesystem::path(source->filename).lexically_normal());
		if (file == files.end())
			continue;
		if (!file->second)
			file->second = ++next;
		op->dst.lod_texture = file->second;
	}
	for (auto *op : inputs)
		op->dst.lod_texture = files.at(std::filesystem::path(op->src.StaticCustomResource()->filename).lexically_normal());
	texture_bindings = next != 0;
}

void optimise_command_lists(HackerDevice *device)
{
	for (auto &condition : ModAudio::conditions)
		condition.expression.optimise(device);
	for (auto &modulation : ModAudio::modulations) {
		if (!modulation)
			continue;
		if (modulation->volume.evaluatable)
			modulation->volume.optimise(device);
		if (modulation->rate.evaluatable)
			modulation->rate.optimise(device);
	}
	bool making_progress;
	bool ignore_cto_pre, ignore_cto_post;
	size_t i;
	CommandList::Commands::iterator new_end;
	DWORD start;

	LogInfo("Optimising command lists...\n");
	start = GetTickCount();

	for (CommandList *command_list : registered_command_lists) {
		for (i = 0; i < command_list->commands.size(); i++)
			command_list->commands[i]->optimise(device);
	}

	do {
		making_progress = false;
		ignore_cto_pre = true;
		ignore_cto_post = true;

		// If all TextureOverride sections have empty command lists of
		// either pre or post, we can treat checktextureoverride as a
		// noop. This is intended to catch the case where we only have
		// "pre" commands in the TextureOverride sections to optimise
		// out the implicit "post checktextureoverride" commands, as
		// these can add up if they are used on very common shaders
		// (e.g. in DOAXVV this can easily save 0.2fps on a 4GHz CPU,
		// more on a slower CPU since this command is used in the
		// shadow map shaders)
		//
		// FIXME: This should itself ignore any checktextureoverrides
		// inside these command lists
		for (auto &tolkv : G->mTextureOverrideMap) {
			for (TextureOverride &to : tolkv.second) {
				ignore_cto_pre = ignore_cto_pre && to.command_list.noop();
				ignore_cto_post = ignore_cto_post && to.post_command_list.noop();
			}
		}
		for (auto &tof : G->mFuzzyTextureOverrides) {
			ignore_cto_pre = ignore_cto_pre && tof->texture_override->command_list.noop();
			ignore_cto_post = ignore_cto_post && tof->texture_override->post_command_list.noop();
		}

		// Nested branches are registered after their parents. Visit them
		// first so an empty else-if chain collapses in a single pass.
		for (CommandList *command_list : std::views::reverse(registered_command_lists)) {
			for (i = 0; i < command_list->commands.size(); ) {
				if (command_list->commands[i]->noop(command_list->post, ignore_cto_pre, ignore_cto_post)) {
					LogInfo("Optimised out %s %S\n",
							command_list->post ? "post" : "pre",
							command_list->commands[i]->ini_line.c_str());
					command_list->commands.erase(command_list->commands.begin() + i);
					making_progress = true;
					continue;
				}
				i++;
			}
		}

		// TODO: Merge adjacent commands if possible, e.g. all the
		// commands in BuiltInCommandListUnbindAllRenderTargets would
		// be good candidates to merge into a single command. We could
		// add a special command for that particular case, but would be
		// nice if this sort of thing worked more generally.
	} while (making_progress);

	for (CommandList *command_list : registered_command_lists) {
		merge_shader_resource_batches(command_list);
		merge_check_texture_override_batches(command_list);
		merge_constant_assignment_batches(command_list);
		note_bound_slots(command_list);
		note_frame_state_commands(command_list);
	}
	const bool shim = dx12_shim && device == dx12_shim->hacker_device && direct_shim_commands();
	if (shim)
		analyse_shim_custom_shaders();

	if (dx12_shim && device == dx12_shim->hacker_device) {
		classify_present_readbacks();
		for (auto *list : registered_command_lists)
			if (!list->post && !list->branch_body)
				collect_material_conditions(*list);
		std::vector<std::pair<CommandList*, CommandList*>> callers;
		for (auto *list : registered_command_lists) {
			if (list->post || list->branch_body || !list->material_conditions.empty())
				continue;
			for (auto &cmd : list->commands) {
				auto *run = dynamic_cast<RunExplicitCommandList*>(cmd.get());
				if (run && !run->command_list_section->command_list.material_conditions.empty())
					callers.emplace_back(list, &run->command_list_section->command_list);
			}
		}
		for (auto [caller, classifier] : callers)
			caller->material_conditions.append_range(classifier->material_conditions);
		// Section pairs are registered together once their storage is stable.
		for (auto [pre, post] : registered_command_lists | std::views::pairwise) {
			if (!pre->material_conditions.empty() && post->post && !post->branch_body &&
			    !post->commands.empty() && pre->ini_section == post->ini_section) {
				pre->material_peer = post;
				post->material_peer = pre;
			}
		}
	}

	// Branch bodies belong to their parent. Compiling every nested else-if
	// as an entry point as well would make long chains quadratic.
	for (auto *list : registered_command_lists)
		if (!list->branch_body && !list->commands.empty() && !list->runtime_populated)
			list->Compile();

	if (G->lod_program)
		G->lod_program->link();
	WebUI::FinalizeActions();
	Profiling::update_cto_warning(!ignore_cto_post);

	LogInfo("Command List Optimiser finished after %ums\n", GetTickCount() - start);
	registered_command_lists.clear();
	dynamically_allocated_command_lists.clear();
}

static bool AddCommandToList(CommandListCommand *command,
		CommandList *explicit_command_list,
		CommandList *sensible_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wchar_t *section,
		const wchar_t *key, wstring *val)
{
	if (section && key) {
		command->ini_line = L"[" + wstring(section) + L"] " + wstring(key);
		if (val)
			command->ini_line += L" = " + *val;
	}

	if (explicit_command_list) {
		// User explicitly specified "pre" or "post", so only add the
		// command to that list
		explicit_command_list->commands.push_back(std::shared_ptr<CommandListCommand>(command));
	} else if (sensible_command_list) {
		// User did not specify which command list to add it to, but
		// the command they specified has a sensible default, so add it
		// to that list:
		sensible_command_list->commands.push_back(std::shared_ptr<CommandListCommand>(command));
	} else {
		// The command's default is to add it to both lists (e.g. the
		// checktextureoverride directive will call command lists in
		// another ini section with both pre and post lists, so the
		// principal of least unexpected behaviour says we add it to
		// both so that both those command lists will be called)
		//
		// Using a std::shared_ptr here to handle adding the same
		// pointer to two lists and have it garbage collected only once
		// both are destroyed:
		std::shared_ptr<CommandListCommand> p(command);
		pre_command_list->commands.push_back(p);
		if (post_command_list)
			post_command_list->commands.push_back(p);
	}

	return true;
}

#pragma endregion CommandListRuntimePart1


#pragma region LocalVariables

int find_local_variable(const wstring& name, CommandListScope* scope, CommandListVariable** var)
{
	CommandListScope::iterator it;

	if (!scope)
		return false;

	if (name.length() < 2 || name[0] != L'$')
		return false;

	for (it = scope->begin(); it != scope->end(); it++) {
		auto match = it->find(name);
		if (match != it->end()) {
			*var = match->second;
			return true;
		}
	}

	return false;
}

bool declare_local_variable(const wchar_t* section, wstring& name,
	CommandList* pre_command_list, const wstring* ini_namespace)
{
	CommandListVariable* var = NULL;

	if (!valid_variable_name(name)) {
		LogOverlayW(LOG_WARNING, L"Illegal local variable name:  \"%ls\"\n - [%ls]\n", name.c_str(), section);
		return false;
	}

	if (find_local_variable(name, pre_command_list->scope, &var)) {
		// Could allow this at different scope levels, but... no.
		// You can declare local variables of the same name in
		// independent scopes (if {local $tmp} else {local $tmp}), but
		// we won't allow masking a local variable from a parent scope,
		// because that's usually a bug. Choose a different name son.
		LogOverlayW(LOG_WARNING, L"Illegal redeclaration of local variable \"%ls\"\n - [%ls]\n", name.c_str(), section);
		return false;
	}

	if (parse_command_list_var_name(name, ini_namespace, &var)) {
		// Not making this fatal since this could clash between say a
		// global in the d3dx.ini and a local variable in another ini.
		// Just issue a notice in hunting mode and carry on.
		LogOverlayW(LOG_NOTICE, L"Local \"%ls\" masks a global variable with the same name\n - [%ls]\n", name.c_str(), section);
	}

	pre_command_list->static_vars.emplace_front(name, 0.0f, VariableFlags::NONE);
	pre_command_list->scope->front()[name] = &pre_command_list->static_vars.front();

	return true;
}

#pragma endregion LocalVariables


#pragma region CommandParsers

static bool ParseCheckTextureOverride(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	int ret;

	CheckTextureOverrideCommand *operation = new CheckTextureOverrideCommand();

	// Parse value as consistent with texture filtering and resource copying
	ret = operation->target.ParseTarget(val->c_str(), true, ini_namespace, pre_command_list->scope, true, true);
	if (ret && operation->target.type == ResourceCopyTargetType::POOL && !operation->target.IsRange())
	{
		// A whole pool has no resource of its own to check, only its elements do:
		LogOverlayW(LOG_WARNING, L"checktextureoverride needs a pool element or a pool range: %ls\n", val->c_str());
		ret = false;
	}
	if (ret) {
		// A matched [TextureOverride] may assign to "this", which is the
		// checked custom resource:
		if (operation->target.type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
			CustomResource* checked = operation->target.GetCustomResource(nullptr);
			if (checked)
				checked->written_by_command_list = true;
		}

		// If the user indicated an explicit command list we will run the pre
		// and post lists of the target list together.
		if (explicit_command_list)
			operation->run_pre_and_post_together = true;
		else if (post_command_list)
			G->implicit_post_checktextureoverride_used = true;

		return AddCommandToList(operation, explicit_command_list, NULL, pre_command_list, post_command_list, section, key, val);
	}

	delete operation;
	return false;
}

static bool ParseResetPerFrameLimits(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	CustomResources::iterator res;
	CustomShaders::iterator shader;
	wstring namespaced_section;

	ResetPerFrameLimitsCommand *operation = new ResetPerFrameLimitsCommand();

	if (!wcsncmp(val->c_str(), L"resource", 8)) {
		wstring resource_id(val->c_str());

		res = customResources.end();
		if (get_namespaced_section_name_lower(&resource_id, ini_namespace, &namespaced_section))
			res = customResources.find(namespaced_section);
		if (res == customResources.end())
			res = customResources.find(resource_id);
		if (res == customResources.end())
			goto bail;

		operation->resource = &res->second;
	}

	if (!wcsncmp(val->c_str(), L"customshader", 12) || !wcsncmp(val->c_str(), L"builtincustomshader", 19)) {
		wstring shader_id(val->c_str());

		shader = customShaders.end();
		if (get_namespaced_section_name_lower(&shader_id, ini_namespace, &namespaced_section))
			shader = customShaders.find(namespaced_section);
		if (shader == customShaders.end())
			shader = customShaders.find(shader_id);
		if (shader == customShaders.end())
			goto bail;

		operation->shader = &shader->second;
	}

	return AddCommandToList(operation, explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

bail:
	delete operation;
	return false;
}

static bool ParseClearView(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	CustomResources::iterator res;
	CustomShaders::iterator shader;
	wistringstream token_stream(*val);
	wstring token;
	int ret, len1;
	int idx = 0;
	unsigned uval;
	float fval;

	ClearViewCommand *operation = new ClearViewCommand();

	while (getline(token_stream, token, L' ')) {
		if (operation->target.type == ResourceCopyTargetType::INVALID) {
			ret = operation->target.ParseTarget(token.c_str(), true, ini_namespace, pre_command_list->scope);
			if (ret)
				continue;
		}

		if (idx < 4) {
			// Try parsing value as a hex string. If this matches
			// we know the user didn't intend to use floats. This
			// is necessary to allow integer values that require
			// more than 24 significant bits to be used, which
			// would be lost if we only parsed the string as a
			// float, e.g. 0xffffffff cannot be stored as a float
			ret = swscanf_s(token.c_str(), L"0x%x%n", &uval, &len1);
			if (ret != 0 && ret != EOF && len1 == token.length()) {
				operation->uval[idx] = uval;
				operation->fval[idx] = *(float*)&uval;
				operation->clear_uav_uint = true;
				idx++;
				continue;
			}

			// On the other hand, if parsing the value as a float
			// matches the user might have intended it to be a
			// float or an integer. We will assume they want floats
			// by default, but store it in both arrays in case we
			// later determine that we need to use an integer clear.
			ret = swscanf_s(token.c_str(), L"%f%n", &fval, &len1);
			if (ret != 0 && ret != EOF && len1 == token.length()) {
				operation->fval[idx] = fval;
				operation->uval[idx] = (UINT)fval;
				idx++;
				continue;
			}
		}
		if (!wcscmp(token.c_str(), L"int")) {
			operation->clear_uav_uint = true;
			continue;
		}
		if (!wcscmp(token.c_str(), L"depth")) {
			operation->clear_depth = true;
			continue;
		}
		if (!wcscmp(token.c_str(), L"stencil")) {
			operation->clear_stencil = true;
			continue;
		}

		goto bail;
	}

	if (operation->target.type == ResourceCopyTargetType::INVALID)
		goto bail;
	if (operation->target.type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
		CustomResource* cleared = operation->target.GetCustomResource(nullptr);
		if (cleared)
			cleared->written_by_command_list = true;
	}

	// Use the first value specified as the depth value when clearing a
	// DSV, and the second as the stencil value, unless we are only
	// clearing the stencil side, in which case use the first:
	operation->dsv_depth = operation->fval[0];
	operation->dsv_stencil = operation->uval[1];
	if (operation->clear_stencil && !operation->clear_depth)
		operation->dsv_stencil = operation->uval[0];

	// Propagate the final specified value to the remaining channels. This
	// allows a single value to be specified to clear all channels in RTVs
	// and UAVs. Note that this is done after noting the DSV values because
	// we never want to propagate the depth value to the stencil value:
	for (idx = max(1, idx); idx < 4; idx++) {
		operation->uval[idx] = operation->uval[idx - 1];
		operation->fval[idx] = operation->fval[idx - 1];
	}

	return AddCommandToList(operation, explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

bail:
	delete operation;
	return false;
}


static bool ParseRunShader(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	RunCustomShaderCommand *operation = new RunCustomShaderCommand();
	CustomShaders::iterator shader;
	wstring namespaced_section;

	// Value should already have been transformed to lower case from
	// ParseCommandList, so our keys will be consistent in the
	// unordered_map:
	wstring shader_id(val->c_str());

	shader = customShaders.end();
	if (get_namespaced_section_name_lower(&shader_id, ini_namespace, &namespaced_section))
		shader = customShaders.find(namespaced_section);
	if (shader == customShaders.end())
		shader = customShaders.find(shader_id);
	if (shader == customShaders.end())
		goto bail;

	operation->custom_shader = &shader->second;
	return AddCommandToList(operation, explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

bail:
	delete operation;
	return false;
}

static ExplicitCommandListSection* FindExplicitCommandListSection(const wchar_t* val, const wstring* ini_namespace)
{
	ExplicitCommandListSections::iterator it;

	wstring namespaced_section;

	// We need value in lower case so our keys will be consistent in the
	// unordered_map. ParseCommandList will have already done this, but the
	// Key/Preset parsing code will not have, and rather than require it to
	// we do it here:
	wstring section_id(val);
	std::transform(section_id.begin(), section_id.end(), section_id.begin(), ::towlower);

	it = explicitCommandListSections.end();
	if (get_namespaced_section_name_lower(&section_id, ini_namespace, &namespaced_section))
		it = explicitCommandListSections.find(namespaced_section);
	if (it == explicitCommandListSections.end())
		it = explicitCommandListSections.find(section_id);
	if (it == explicitCommandListSections.end())
		return nullptr;

	return &it->second;
}

bool ParseRunExplicitCommandList(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	RunExplicitCommandList *operation = new RunExplicitCommandList();

	operation->command_list_section = FindExplicitCommandListSection(val->c_str(), ini_namespace);

	if (!operation->command_list_section)
		goto bail;

	// If the user indicated an explicit command list we will run the pre
	// and post lists of the target list together. This tends to make
	// things a little less surprising for "post run = CommandListFoo"
	if (explicit_command_list)
		operation->run_pre_and_post_together = true;

	return AddCommandToList(operation, explicit_command_list, NULL, pre_command_list, post_command_list, section, key, val);

bail:
	delete operation;
	return false;
}

bool ParseCopyCommandListCommand(const wchar_t* section,
	const wchar_t* key, wstring* val,
	CommandList* explicit_command_list,
	CommandList* pre_command_list,
	CommandList* post_command_list,
	const wstring* ini_namespace)
{
	CopyCommandListCommand* operation = new CopyCommandListCommand();

	if (!wcsncmp(val->c_str(), L"null", 4))
	{
		operation->src = nullptr;
	}
	else
	{
		const wchar_t* name_pos = nullptr;
		ResourceCopyOptions options = parse_enum_option_string_prefix<const wchar_t*, ResourceCopyOptions>(ResourceCopyOptionNames, const_cast<wchar_t*>(val->c_str()), &name_pos);

		if (options != ResourceCopyOptions::INVALID && options != ResourceCopyOptions::REFERENCE) {
			LogOverlayW(LOG_WARNING, L"CommandList copy source contains invalid options: \"%ls = %ls\"\n - [%ls] @ [%ls]\n",
				key, val->c_str(), section, ini_namespace->c_str());
		}

		if (!name_pos)
			goto bail;

		if (!wcsncmp(name_pos, L"commandlist", 11)) {
			operation->src = FindExplicitCommandListSection(name_pos, ini_namespace);
			if (!operation->src)
				goto bail;
		}
	}

	operation->dst = FindExplicitCommandListSection(key, ini_namespace);
	if (!operation->dst)
		goto bail;

	// Destination CommandList from *different* namespace must be empty.
	// Otherwise it'll be too easy to accidentally break libraries.
	if (operation->src && (!operation->dst->command_list.commands.empty() || !operation->dst->post_command_list.commands.empty()))
	{
		wstring dst_namespace;
		bool found = get_section_namespace(operation->dst->command_list.ini_section.c_str(), &dst_namespace);
		if (found && (*ini_namespace != dst_namespace))
		{
			LogOverlayW(LOG_WARNING, L"Overriding non-empty CommandList from different namespace is not allowed: \"%ls = %ls\"\n - [%ls] @ [%ls]\n",
				key, val->c_str(), section, ini_namespace->c_str());
			goto bail;
		}
	}

	operation->dst->command_list.runtime_populated = true;
	operation->dst->post_command_list.runtime_populated = true;

	return AddCommandToList(operation, explicit_command_list, NULL, pre_command_list, post_command_list, section, key, val);

bail:
	delete operation;
	return false;
}

static bool ParsePreset(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		bool exclude, const wstring *ini_namespace)
{
	PresetCommand *operation = new PresetCommand();
	wstring prefixed_section, namespaced_section;

	PresetOverrideMap::iterator i;

	// Value should already have been transformed to lower case from
	// ParseCommandList, so our keys will be consistent in the
	// unordered_map:
	wstring preset_id(val->c_str());

	// The original preset code did not accept the "Preset" prefix on the
	// prefix command, as in it would only accept 'preset = Foo', not
	// 'preset = PresetFoo'. While I agree that the later is redundant
	// since the word preset now appears twice, it is more consistent with
	// the way we have referenced other sections in the command list (ps-t0
	// = ResourceBar, run = CustomShaderBaz, etc), and it makes it easier
	// to search for 'PresetFoo' to find both where it is used and where it
	// is referenced, so it is good to support here... but for backwards
	// compatibility and less redundancy for those that prefer not to say
	// "preset" twice we support both ways.
	prefixed_section = wstring(L"preset") + preset_id;

	// And now with namespacing, we have four permutations to try...
	i = presetOverrides.end();
	// First, add the 'Preset' (i.e. the user did not) and try namespaced:
	if (get_namespaced_section_name_lower(&prefixed_section, ini_namespace, &namespaced_section))
		i = presetOverrides.find(namespaced_section);
	// Second, try namespaced without adding the prefix:
	if (i == presetOverrides.end()) {
		if (get_namespaced_section_name_lower(&preset_id, ini_namespace, &namespaced_section))
			i = presetOverrides.find(namespaced_section);
	}
	// Third, add the 'Preset' and try global:
	if (i == presetOverrides.end())
		i = presetOverrides.find(prefixed_section);
	// Finally, don't add the prefix and try global:
	if (i == presetOverrides.end())
		i = presetOverrides.find(preset_id);
	if (i == presetOverrides.end())
		goto bail;

	operation->preset = &i->second;
	operation->exclude = exclude;

	return AddCommandToList(operation, explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

bail:
	delete operation;
	return false;
}

static bool ParseDrawCommandArgs(const wchar_t* section, wstring *val, DrawCommand *operation, bool indirect, int nargs, const wstring *ini_namespace, CommandListScope *scope)
{
	size_t start = 0, end;
	wstring sub;
	int i;

	if (indirect) {
		end = val->find(L',', start);
		if (end == wstring::npos)
			return false;

		sub = val->substr(start, end);
		if (!operation->indirect_buffer.ParseTarget(sub.c_str(), true, ini_namespace, scope))
			return false;

		if (operation->indirect_buffer.type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
			CustomResource* custom_resource = operation->indirect_buffer.GetCustomResource(nullptr, true);
			if (!custom_resource->AddFlags((D3D11_BIND_FLAG)0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, true)) {
				LogOverlayW(LOG_WARNING, L"To use resources with incompatible flags explicitly add 'copy' keyword, e.g. 'vs-cb0 = copy ResourceRWBufferCB'\n - [%ls] @ [%ls]\n", section, ini_namespace);
				return false;
			}
		}

		start = end + 1;
	}

	for (i = 0; i < nargs; i++) {
		end = val->find(L',', start);

		sub = val->substr(start, end - start);
		if (!operation->args[i].parse(&sub, ini_namespace, scope))
			return false;

		if (end == wstring::npos)
			return (i+1 == nargs);
		start = end + 1;
	}

	return false;
}

static bool ParseDrawCommand(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	DrawCommand *operation = new DrawCommand();
	bool ok = true;

	if (!wcscmp(key, L"draw")) {
		if (!wcscmp(val->c_str(), L"from_caller")) {
			operation->type = DrawCommandType::FROM_CALLER;
		} else if (!wcscmp(val->c_str(), L"auto")) {
			operation->type = DrawCommandType::AUTO_VERTEX_COUNT;
		} else {
			operation->type = DrawCommandType::DRAW;
			ok = ParseDrawCommandArgs(section, val, operation, false, 2, ini_namespace, pre_command_list->scope);
		}
	} else if (!wcscmp(key, L"drawauto")) {
		operation->type = DrawCommandType::DRAW_AUTO;
	} else if (!wcscmp(key, L"drawindexed")) {
		if (!wcscmp(val->c_str(), L"auto")) {
			operation->type = DrawCommandType::AUTO_INDEX_COUNT;
		} else {
			operation->type = DrawCommandType::DRAW_INDEXED;
			ok = ParseDrawCommandArgs(section, val, operation, false, 3, ini_namespace, pre_command_list->scope);
		}
	} else if (!wcscmp(key, L"drawindexedinstanced")) {
		if (!wcscmp(val->c_str(), L"auto")) {
			operation->type = DrawCommandType::AUTO_INDEX_INSTANCE_COUNT;
		}
		else {
			operation->type = DrawCommandType::DRAW_INDEXED_INSTANCED;
			ok = ParseDrawCommandArgs(section, val, operation, false, 5, ini_namespace, pre_command_list->scope);
		}
	} else if (!wcscmp(key, L"drawinstanced")) {
		operation->type = DrawCommandType::DRAW_INSTANCED;
		ok = ParseDrawCommandArgs(section, val, operation, false, 4, ini_namespace, pre_command_list->scope);
	} else if (!wcscmp(key, L"dispatch")) {
		operation->type = DrawCommandType::DISPATCH;
		ok = ParseDrawCommandArgs(section, val, operation, false, 3, ini_namespace, pre_command_list->scope);
	} else if (!wcscmp(key, L"drawindexedinstancedindirect")) {
		operation->type = DrawCommandType::DRAW_INDEXED_INSTANCED_INDIRECT;
		ok = ParseDrawCommandArgs(section, val, operation, true, 1, ini_namespace, pre_command_list->scope);
	} else if (!wcscmp(key, L"drawinstancedindirect")) {
		operation->type = DrawCommandType::DRAW_INSTANCED_INDIRECT;
		ok = ParseDrawCommandArgs(section, val, operation, true, 1, ini_namespace, pre_command_list->scope);
	} else if (!wcscmp(key, L"dispatchindirect")) {
		operation->type = DrawCommandType::DISPATCH_INDIRECT;
		ok = ParseDrawCommandArgs(section, val, operation, true, 1, ini_namespace, pre_command_list->scope);
	}

	if (operation->type == DrawCommandType::INVALID || !ok)
		goto bail;

	operation->ini_section = section;
	return AddCommandToList(operation, explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

bail:
	delete operation;
	return false;
}

static bool ParseFrameAnalysisDump(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list,
		CommandList *post_command_list,
		const wstring *ini_namespace)
{
	FrameAnalysisDumpCommand *operation = new FrameAnalysisDumpCommand();
	wchar_t *buf;
	size_t size = val->size() + 1;
	const wchar_t *target = NULL;

	// parse_enum_option_string replaces spaces with NULLs, so it can't
	// operate on the buffer in the wstring directly. I could potentially
	// change it to work without modifying the string, but for now it's
	// easier to just make a copy of the string:
	buf = new wchar_t[size];
	wcscpy_s(buf, size, val->c_str());

	operation->analyse_options = parse_enum_option_string<const wchar_t *, FrameAnalysisOptions, wchar_t*>
		(FrameAnalysisOptionNames, buf, &target);

	if (!target)
		goto bail;

	if (!operation->target.ParseTarget(target, true, ini_namespace, pre_command_list->scope, true, true))
		goto bail;

	// A whole pool has no resource of its own to dump, only its elements do:
	if (operation->target.type == ResourceCopyTargetType::POOL
		&& operation->target.evaluation_mode != ResourceCopyTargetEvaluationMode::POOL_RANGE)
	{
		LogOverlayW(LOG_WARNING, L"dump needs a pool element or a pool range: %ls\n", target);
		goto bail;
	}

	operation->target_name = L"[" + wstring(section) + L"]-" + wstring(target);
	// target_name will be used in the filenames, so replace any reserved characters:
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'<', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'>', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L':', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'"', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'/', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'\\',L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'|', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'?', L'_');
	std::replace(operation->target_name.begin(), operation->target_name.end(), L'*', L'_');

	delete [] buf;
	return AddCommandToList(operation, explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

bail:
	delete [] buf;
	delete operation;
	return false;
}

bool ParseStoreCommand(const wchar_t* section,
	const wchar_t* key, wstring* val,
	CommandList* explicit_command_list,
	CommandList* pre_command_list, CommandList* post_command_list,
	const wstring* ini_namespace)
{
	auto operation = std::make_unique<StoreCommand>(!wcscmp(key, L"store_async"));
	CommandArgumentReader args(key, *val, section, ini_namespace, pre_command_list->scope);

	wstring dst_var_token;

	if (!args.PeekToken(&dst_var_token, CommandArgumentReader::PeekMode::Argument) || dst_var_token.empty())
		return args.Fail();

	// TODO C++20: if (dst_var_token.ends_with(L']') && dst_var_token.starts_with(L"$pool")) 
	if (dst_var_token.back() == L']' && dst_var_token.compare(0, 5, L"$pool") == 0)
	{
		// DST var is pool variable, e.g. `$PoolFoo[$index]`.
		if (!args.GetTarget(&operation->pool_var, true))
			return args.Fail();
	}
	else
	{
		// DST var is regular INI variable, e.g. `$foo`.
		if (!args.GetVariable(operation->var, false))
			return args.Fail();
	}

	if (!args.ConsumeSeparator(SeparatorMode::Comma))
		return args.Fail();

	if (!args.GetTarget(&operation->src, true))
		return args.Fail();

	if (!args.ConsumeSeparator(SeparatorMode::Comma))
		return args.Fail();

	if (!args.GetExpression(&operation->offset_expression))
		return false; // Expression parser already emitted its own syntax error.

	if (!args.Finished())
		return args.Fail();

	operation->ini_section = section;

	return AddCommandToList(operation.release(), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);
}

static bool is_frame_state_expression(const CommandListEvaluatable *node);

class CaptureMouseCommand : public CommandListCommand {
public:
	int input;
	std::unique_ptr<CommandListExpression> bounds[4];
	std::unique_ptr<CommandListExpression> panel;
	CommandListVariable *output = nullptr;
	uint32_t wheel_id = 0;

	void run(CommandListState *state) override
	{
		if (!state->present)
			return;
		WheelTarget target{wheel_id, INT_MIN};
		if (output) {
			float id = panel ? panel->evaluate(state) : 0;
			constexpr float max_exact_id = 1 << FLT_MANT_DIG;
			bool valid = std::abs(id) <= max_exact_id && std::trunc(id) == id;
			if (valid && panel)
				target.panel = (int)id;
			float steps = 0;
			if (valid && !G->disable_input) {
				auto &wheel = state->present->wheel;
				auto it = std::ranges::find(wheel, target, &WheelDelta::target);
				if (it != wheel.end())
					steps = (float)std::exchange(it->delta, 0) / WHEEL_DELTA;
			}
			LogVariableWrite(&output->fval);
			if ((output->flags & VariableFlags::PERSIST) && output->fval != steps)
				G->user_config_dirty = true;
			output->fval = steps;
			if (!valid)
				return;
		}
		if (state->pass == CommandListPass::BOUNDARY || G->disable_input)
			return;
		float x = bounds[0]->evaluate(state);
		float y = bounds[1]->evaluate(state);
		float right = x + bounds[2]->evaluate(state);
		float bottom = y + bounds[3]->evaluate(state);
		if (std::isfinite(x) && std::isfinite(y) && std::isfinite(right) && std::isfinite(bottom)
				&& right > x && bottom > y)
			state->present->regions.push_back({input, x, y, right, bottom, target});
	}
};

bool ParseCommandListGeneralCommands(const wchar_t *section,
		const wchar_t *key, wstring *val,
		CommandList *explicit_command_list,
		CommandList *pre_command_list, CommandList *post_command_list,
		const wstring *ini_namespace)
{
	if (!wcscmp(key, L"play_sound") || !wcscmp(key, L"stop_sound") || !wcscmp(key, L"trigger_sound")) {
		using Action = ModAudio::SoundCommand::Action;
		auto *list = explicit_command_list ? explicit_command_list : pre_command_list;
		CommandArgumentReader args(key, *val, section, ini_namespace, list->scope);
		wstring name, qualified;
		if (!args.GetToken(&name, CommandArgumentReader::PeekMode::Argument))
			return args.Fail();
		auto &sounds = ModAudio::names;
		auto it = sounds.end();
		if (get_namespaced_section_name_lower(&name, ini_namespace, &qualified))
			it = sounds.find(qualified);
		if (it == sounds.end())
			it = sounds.find(name);
		if (it == sounds.end())
			return false;
		auto sound = std::make_unique<ModAudio::SoundCommand>(it->second);
		sound->action = !wcscmp(key, L"stop_sound") ? Action::Stop :
				!wcscmp(key, L"trigger_sound") ? Action::Trigger : Action::Play;
		if (sound->action == Action::Trigger || !args.Finished()) {
			if (!args.ConsumeSeparator(SeparatorMode::Comma) || !args.GetExpression(&sound->argument))
				return args.Fail();
		}
		if (sound->action == Action::Play && !args.Finished()) {
			if (!args.ConsumeSeparator(SeparatorMode::Comma) || !args.GetExpression(&sound->rate))
				return args.Fail();
		}
		if (!args.Finished())
			return args.Fail();
		if (!sound->command.enabled())
			return true;
		return AddCommandToList(sound.release(), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);
	}
	if (!wcscmp(key, L"capture_mouse")) {
		CommandArgumentReader args(key, *val, section, ini_namespace, pre_command_list->scope);
		wstring name;
		if (!args.GetToken(&name))
			return args.Fail();
		auto command = std::make_unique<CaptureMouseCommand>();
		if (!_wcsicmp(name.c_str(), L"move"))
			command->input = MouseRegion::MOVE;
		else if (!_wcsicmp(name.c_str(), L"wheel"))
			command->input = MouseRegion::WHEEL;
		else {
			int button = ParseVKey(name.c_str());
			if (button != VK_LBUTTON && button != VK_RBUTTON && button != VK_MBUTTON
					&& button != VK_XBUTTON1 && button != VK_XBUTTON2)
				return false;
			command->input = button;
		}
		for (auto &bound : command->bounds) {
			if (!args.ConsumeSeparator(SeparatorMode::Comma) || !args.GetExpression(&bound))
				return args.Fail();
		}
		if (command->input == MouseRegion::WHEEL) {
			if (!args.ConsumeSeparator(SeparatorMode::Comma) || !args.GetVariable(command->output, false))
				return args.Fail();
			if (!args.Finished()) {
				if (!args.ConsumeSeparator(SeparatorMode::Comma) || !args.GetExpression(&command->panel))
					return args.Fail();
				if (!is_frame_state_expression(command->panel->evaluatable.get()))
					return false;
			}
			static std::atomic<uint32_t> next_id{0};
			command->wheel_id = ++next_id;
		}
		if (!args.Finished())
			return args.Fail();
		command->leaves_bindings_alone = true;
		return AddCommandToList(command.release(), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);
	}

	if (!wcscmp(key, L"material") || !wcscmp(key, L"material_textures") || !wcscmp(key, L"material_effects") || !wcscmp(key, L"material_color") ||
	    !wcscmp(key, L"capture_emission") || !wcscmp(key, L"clear_emission") || !wcscmp(key, L"expire_emission")) {
		auto *command = ParseMaterialCommand(key, *val, ini_namespace);
		return command && AddCommandToList(command, explicit_command_list, pre_command_list, nullptr, nullptr, section, key, val);
	}

	if (!wcscmp(key, L"checktextureoverride"))
		return ParseCheckTextureOverride(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);

	if (!wcscmp(key, L"run")) {
		if (!wcsncmp(val->c_str(), L"customshader", 12) || !wcsncmp(val->c_str(), L"builtincustomshader", 19))
			return ParseRunShader(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);

		if (!wcsncmp(val->c_str(), L"commandlist", 11) || !wcsncmp(val->c_str(), L"builtincommandlist", 18))
			return ParseRunExplicitCommandList(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);
	}

	if (!wcscmp(key, L"preset"))
		return ParsePreset(section, key, val, explicit_command_list, pre_command_list, post_command_list, false, ini_namespace);
	if (!wcscmp(key, L"exclude_preset"))
		return ParsePreset(section, key, val, explicit_command_list, pre_command_list, post_command_list, true, ini_namespace);

	if (!wcscmp(key, L"handling")) {
		// skip only makes sense in pre command lists, since it needs
		// to run before the original draw call:
		if (!wcscmp(val->c_str(), L"skip"))
			return AddCommandToList(new SkipCommand(section), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

		// abort defaults to both command lists, to abort command list
		// execution both before and after the draw call:
		if (!wcscmp(val->c_str(), L"abort"))
			return AddCommandToList(new AbortCommand(section), explicit_command_list, NULL, pre_command_list, post_command_list, section, key, val);
	}

	if (!wcscmp(key, L"reset_per_frame_limits"))
		return ParseResetPerFrameLimits(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);

	if (!wcscmp(key, L"clear"))
		return ParseClearView(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);

	if (!wcscmp(key, L"analyse_options"))
		return AddCommandToList(new FrameAnalysisChangeOptionsCommand(val), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

	if (!wcscmp(key, L"dump"))
		return ParseFrameAnalysisDump(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);

	if (!wcscmp(key, L"special")) {
		if (!wcscmp(val->c_str(), L"upscaling_switch_bb"))
			return AddCommandToList(new UpscalingFlipBBCommand(section), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

		if (!wcscmp(val->c_str(), L"draw_3dmigoto_overlay"))
			return AddCommandToList(new Draw3DMigotoOverlayCommand(section), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);
	}

	if (!wcscmp(key, L"store") || !wcscmp(key, L"store_async")) {
		return ParseStoreCommand(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);
	}

	if (!wcsncmp(key, L"commandlist", 11))
		return ParseCopyCommandListCommand(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);

	if (!wcscmp(val->c_str(), L"snapshotinitialtextures"))
		return AddCommandToList(new SnapshotInitialTexturesOperation(), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

	if (!wcscmp(val->c_str(), L"restoreinitialtextures"))
		return AddCommandToList(new RestoreInitialTexturesOperation(), explicit_command_list, pre_command_list, NULL, NULL, section, key, val);

	return ParseDrawCommand(section, key, val, explicit_command_list, pre_command_list, post_command_list, ini_namespace);
}

#pragma endregion CommandParsers


#pragma region Commands

static std::string slot_log_name(const ResourceCopyTarget &target, unsigned slot);
static CustomResource* pool_element(CustomResourcePool *pool, int pool_first, unsigned index, bool is_assignment);
static bool game_binding_known_miss(HackerContext *context, ResourceCopyTargetType type, int srv_stage_index, unsigned slot);
static bool can_use_game_bindings()
{
	return !dx12_shim && !G->track_region_hashes && !G->analyse_frame
		&& !game_has_unwrapped_context.load(std::memory_order_relaxed);
}
static void GetShaderResourcesBatch(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT first, UINT count, ID3D11ShaderResourceView **views);

static void GetCommandListSrvs(CommandListState *state, wchar_t shader_type, UINT first, UINT count, ID3D11ShaderResourceView **views)
{
	if (state->slot_cache)
		state->slot_cache->GetShaderResources(state->mOrigContext1, shader_type, first, count, views);
	else
		GetShaderResourcesBatch(state->mOrigContext1, shader_type, first, count, views);
}
static void BindCommandListSrvs(CommandListState *state, wchar_t shader_type, UINT first, UINT count,
	ID3D11ShaderResourceView *const *views, const bool *assigned = nullptr);

// Whether the target names a fixed slot of the pipeline, so that it resolves
// to the same resource for as long as the bindings are left alone. Custom
// resources, "this", slot ranges and slots or pool indices given as
// expressions can change what they refer to without any binding changing:
static bool is_static_pipeline_slot(const ResourceCopyTarget &target)
{
	if (target.IsRange())
		return false;

	switch (target.type) {
		case ResourceCopyTargetType::CONSTANT_BUFFER:
		case ResourceCopyTargetType::SHADER_RESOURCE:
		case ResourceCopyTargetType::VERTEX_BUFFER:
		case ResourceCopyTargetType::INDEX_BUFFER:
		case ResourceCopyTargetType::STREAM_OUTPUT:
		case ResourceCopyTargetType::RENDER_TARGET:
		case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
		case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
			return !target.slot_expression;
		default:
			return false;
	}
}

bool CheckTextureOverrideCommand::RecallMatches(CommandListState *state, TextureCheckSlot slot, TextureOverrideMatches *matches)
{
	const CheckTextureOverrideResult *result;

	result = state->mHackerContext->FindCheckTextureOverrideResult(slot, state->call_info);
	if (!result)
		return false;

	if (result->count)
		COMMAND_LIST_LOG(state, "%S: same matches as earlier in this draw call\n", ini_line.c_str());
	else
		COMMAND_LIST_LOG(state, "%S: matched nothing earlier in this draw call\n", ini_line.c_str());

	// Copied, as the command lists of the matches may bind to the slot and
	// with that have the result forgotten while they are still running:
	for (unsigned i = 0; i < result->count; i++)
		matches->push_back(result->matches[i]);

	return true;
}

static bool can_infer_skin_blend(const CommandListState *state, UINT slot = UINT_MAX)
{
	if (state->post || !state->call_info || state->call_info->skip)
		return false;
	const auto type = state->call_info->type;
	if (G->lod_program) {
		const auto *direct = state->mHackerContext->LodBlend(state->call_info);
		if (direct && (slot == UINT_MAX || slot == direct->slots.blend))
			return true;
	}
	if (type == DrawCall::Draw && !state->mHackerContext->IsDx12ShimContext() &&
	    (slot == UINT_MAX || slot == 1 || slot == 2) &&
	    LodProgram::skin_layouts.load(std::memory_order_relaxed) && !state->call_info->FirstVertex)
		return true;
	if (slot != UINT_MAX && slot != 2)
		return false;
	if (G->lod_program && state->mHackerContext->IsDx12ShimContext() && (Dx12InSkinDispatch() ||
	    (state->checked_texcoord && type == DrawCall::DrawIndexedInstanced)))
		return true;
	if (G->skin_blend_by_texcoord.empty())
		return false;
	if (type == DrawCall::Draw)
		return !state->mHackerContext->IsDx12ShimContext() && !state->call_info->FirstVertex;
	return state->checked_texcoord && (type == DrawCall::DrawIndexed || type == DrawCall::DrawIndexedInstanced);
}

static const SkinBlendOverride *skin_blend_override(const CommandListState *state)
{
	auto *context = state->mOrigContext1;
	const bool skinning = state->call_info->type == DrawCall::Draw;
	uint32_t uv = state->checked_texcoord;
	if (skinning) {
		Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
		context->IAGetVertexBuffers(1, 1, &buffer, nullptr, nullptr);
		if (!buffer)
			return nullptr;
		uv = GetResourceHash(buffer.Get());
	}
	const auto found = G->skin_blend_by_texcoord.find(uv);
	if (found == G->skin_blend_by_texcoord.end() || !found->second.blend)
		return nullptr;

	const auto &match = found->second;
	if (state->mHackerContext->IsDx12ShimContext()) {
		if (!Dx12MatchesSkinOutput(match.output, match.blend))
			return nullptr;
	} else {
		Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
		if (skinning)
			context->SOGetTargets(1, &buffer);
		else
			context->IAGetVertexBuffers(0, 1, &buffer, nullptr, nullptr);
		if (!buffer || GetResourceHash(buffer.Get()) != match.output)
			return nullptr;
	}
	return &match;
}

static void match_skin_blend(CommandListState *state, TextureOverrideMatches &matches, UINT slot)
{
	const bool shim = state->mHackerContext->IsDx12ShimContext();
	if (slot == 2 && !G->skin_blend_by_texcoord.empty() && !(shim && Dx12InSkinDispatch())) {
		if (const auto *match = skin_blend_override(state); match && !match->palette_only)
			find_texture_override_for_hash(match->blend, &matches, state->call_info);
	}
	if (matches.empty() && G->lod_program) {
		const auto *plan = state->mHackerContext->LodBlend(state->call_info);
		if (plan && (slot != plan->slots.blend || !state->mHackerContext->PrepareLodBlend()))
			return;
		if (plan && plan->command) {
			matches.push_back(plan->command.get());
			return;
		}
		if (!shim && !plan && state->call_info->type == DrawCall::Draw && !state->binding_scope)
			state->mHackerContext->CheckLodSkin(state->call_info, slot);
		const auto hash = plan ? plan->blend : shim ? Dx12LodBlend(state->checked_texcoord) : 0;
		if (hash)
			find_texture_override_for_hash(hash, &matches, state->call_info);
	}
}

bool HackerContext::PrepareLodMesh(const LodMesh &mesh)
{
	if (!lod_checks[0] || !lod_checks[1] || (mesh.layout != LodMesh::Layout::SeparateUV && !lod_checks[2]))
		return false;
	if (IsDx12ShimContext()) {
		const auto &mod = *dx12_shim->shim_context->mState;
		if (mod.ib || mod.ib_unbound || mod.vbs[0] || mod.vbs[1] || mod.vbs[2])
			return false;
	} else {
		ID3D11Buffer *buffers[3];
		UINT strides[3], offsets[3];
		mOrigContext1->IAGetVertexBuffers(0, 3, buffers, strides, offsets);
		bool unchanged = true;
		for (unsigned i = 0; i < 3; ++i) {
			unchanged &= buffers[i] == mLodBindings.streams[i] && strides[i] == mLodBindings.strides[i] &&
				offsets[i] == mLodBindings.offsets[i];
			if (buffers[i])
				buffers[i]->Release();
		}
		if (!unchanged)
			return false;
		Microsoft::WRL::ComPtr<ID3D11Buffer> index;
		DXGI_FORMAT format;
		UINT offset;
		mOrigContext1->IAGetIndexBuffer(&index, &format, &offset);
		if (index.Get() != mLodBindings.index || format != mLodBindings.format || offset != mLodBindings.index_offset)
			return false;
	}
	return mesh.layout != LodMesh::Layout::Indexed || PrepareLodBuffers(mesh);
}

bool HackerContext::PrepareLodBuffers(const LodMesh &mesh, ID3D11Buffer **buffers)
{
	const UINT strides[]{mesh.stride, mesh.uv_stride, 32};
	for (unsigned i = 0; i < 3; ++i) {
		auto &source = *mesh.vertex_buffers[i];
		source.expire(mOrigDevice1, mOrigContext1);
		source.Substantiate(mOrigDevice1, D3D11_BIND_VERTEX_BUFFER, D3D11_RESOURCE_MISC_FLAG(0));
		if (!source.resource || source.is_null || source.offset || source.stride != strides[i])
			return false;
		D3D11_BUFFER_DESC desc;
		auto *buffer = static_cast<ID3D11Buffer *>(source.resource);
		buffer->GetDesc(&desc);
		if (!(desc.BindFlags & D3D11_BIND_VERTEX_BUFFER) || desc.ByteWidth < mesh.vertices * strides[i])
			return false;
		if (buffers)
			buffers[i] = buffer;
	}
	return true;
}

bool HackerContext::RunLodMeshCheck(CheckTextureOverrideCommand &check, CommandListState *state, ResourceCopyTarget &target)
{
	const auto &mesh = *mLodDraw->lod_mesh;
	const bool index = target.type == ResourceCopyTargetType::INDEX_BUFFER;
	if (target.slot_expression)
		return false;
	const UINT slot = index ? UINT_MAX : target.slot;
	if (!index && slot == 2 && mesh.layout == LodMesh::Layout::SeparateUV &&
	    (!mLodDraw->pending_skin || !mLodBindings.previous_skin))
		return false;
	if (state->post) {
		auto found = std::ranges::find(lod_posts, std::pair{&check, slot});
		if (found == lod_posts.end())
			return false;
		lod_posts.erase(found);
	}

	const auto run = [&](CheckTextureOverrideCommand &command, ResourceCopyTarget &checked, TextureOverrideMatches &matches) {
		if (!state->post && !command.run_pre_and_post_together &&
		    std::ranges::any_of(matches, [](auto *section) { return !section->post_command_list.noop(); }))
			lod_posts.emplace_back(&command, checked.type == ResourceCopyTargetType::INDEX_BUFFER ? UINT_MAX : checked.slot);
		command.RunMatches(state, matches, &checked);
	};
	const TextureOverride *streams[]{mesh.position, mesh.uv, mesh.weights};
	TextureOverrideMatches matches;
	if (index) {
		const auto &parts = mesh.parts[state->call_info->FirstIndex != 0];
		if (parts.empty())
			return false;
		if (!state->post && mLodDraw->pending_skin) {
			if (!IsDx12ShimContext() && !BindLodSkin(mesh))
				return false;
			if (mesh.skin)
				for (auto *assignment : mesh.skin->assignments)
					assignment->run(state);
			mLodDraw->pending_skin = false;
			if (!IsDx12ShimContext()) {
				ResourceCopyTarget uv;
				uv.type = ResourceCopyTargetType::VERTEX_BUFFER;
				uv.slot = 1;
				TextureOverrideMatches binding;
				binding.push_back(const_cast<TextureOverride *>(mesh.uv));
				run(*lod_checks[1], uv, binding);
			}
		}
		// Separate stream overrides must take effect together, before the index list can skip the game draw.
		if (!state->post && mesh.position) {
			if (!PrepareLodMesh(mesh))
				return false;
			ResourceCopyTarget vertex;
			vertex.type = ResourceCopyTargetType::VERTEX_BUFFER;
			for (unsigned i = 0; i < std::size(streams); ++i) {
				vertex.slot = i;
				TextureOverrideMatches binding;
				binding.push_back(const_cast<TextureOverride *>(streams[i]));
				run(*lod_checks[i], vertex, binding);
			}
		}
		for (auto *section : parts)
			matches.push_back(const_cast<TextureOverride *>(section));
	} else {
		if (mLodDraw->pending_skin && !IsDx12ShimContext() && !state->post && slot < 3) {
			lod_checks[slot] = &check;
			return true;
		}
		if (slot >= std::size(streams) || !streams[slot])
			return false;
		if (!state->post && mesh.position) {
			lod_checks[slot] = &check;
			return true;
		}
		matches.push_back(const_cast<TextureOverride *>(streams[slot]));
	}
	run(check, target, matches);
	return true;
}

void CheckTextureOverrideCommand::run(CommandListState *state)
{
	Profiling::Spike::Scope override_timing(Profiling::Spike::OVERRIDE_CHECK);
	if (target.IsRange()) {
		RunRange(state);
		return;
	}

	TextureOverrideMatches matches;
	std::optional<ResourceCopyTarget> resolved;
	auto *checked = &target;
	const bool vertex = target.type == ResourceCopyTargetType::VERTEX_BUFFER;
	if (vertex && target.slot_expression && target.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE) {
		checked = &resolved.emplace();
		checked->type = target.type;
		checked->slot = target.ResolveSlot(state);
		if (checked->slot == UINT_MAX)
			return;
	}
	const UINT vertex_slot = vertex && !checked->slot_expression ? checked->slot : UINT_MAX;
	if (state->shim && state->call_info && !state->post && vertex_slot == 0)
		Dx12CheckSkinPosition();
	const bool skin_vertex = vertex && dx12_shim && state->mOrigContext1 == dx12_shim->shim_context && Dx12InSkinDispatch();
	Dx12NativeSkinWeightCheck native_weights(skin_vertex ? vertex_slot : UINT_MAX);

	// This command usually sits in both the pre and post command lists of
	// whatever runs it, which makes every draw call look up the same
	// bindings twice, at several calls into DirectX each, only to find for
	// nearly all of them that nothing matches either time. What a lookup
	// matched (the binding, the sections that could match it and the draw
	// call all being the same) cannot differ later in the same draw call
	// unless something touched the binding in between, so only look it up
	// the first time:
	// A previous vb2 miss can become a match after checking vb1 without rebinding vb2.
	const bool infer_blend = vertex_slot != UINT_MAX && can_infer_skin_blend(state, vertex_slot);
	const auto *mesh = (vertex || target.type == ResourceCopyTargetType::INDEX_BUFFER) && !state->binding_scope ?
		state->mHackerContext->ReplacementMesh(state->call_info) : nullptr;
	const bool memoise = static_slot && !mesh && !infer_blend && !state->binding_scope && !native_weights.Active() &&
		(!state->pixel_slots || srv_stage_index < 0 || target.ResolveSlot(state) == target.slot);

	if (!memoise || !RecallMatches(state, TextureCheckSlot(target), &matches)) {
		COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

		if (memoise && can_use_game_bindings() && game_binding_known_miss(state->mHackerContext, target.type, srv_stage_index, target.slot)) {
			state->mHackerContext->NoteCheckTextureOverrideResult(TextureCheckSlot(target), state->call_info, matches);
			return;
		}
		if (srv_stage_index >= 0) {
			// As FindTextureOverrides() for a texture slot, less
			// asking the view for a resource known to match nothing:
			ID3D11ShaderResourceView *view = NULL;
			ID3D11Resource *resource = NULL;

			GetCommandListSrvs(state, target.shader_type, target.ResolveSlot(state), 1, &view);
			if (view) {
				if (!TextureOverrideViewKnownMiss(view))
					view->GetResource(&resource);
				if (resource) {
					target.MatchTextureOverrides(state, ResourceCopyInfo(resource, nullptr), &matches);
					NoteTextureOverrideViewResource(view, resource);
					resource->Release();
				}
				view->Release();
			}
		} else {
			if (mesh && state->post && state->mHackerContext->RunLodMeshCheck(*this, state, *checked))
				return;
			bool bound = false;
			checked->FindTextureOverrides(state, &bound, &matches);
			if (mesh && !state->post && bound && matches.empty() &&
			    state->mHackerContext->RunLodMeshCheck(*this, state, *checked))
				return;
			if (infer_blend && bound && matches.empty())
				match_skin_blend(state, matches, vertex_slot);
		}

		// Before running the matches, see RecallMatches():
		if (memoise)
			state->mHackerContext->NoteCheckTextureOverrideResult(TextureCheckSlot(target), state->call_info, matches);
	}

	if (!matches.empty())
		RunMatches(state, matches, checked);
	else if (G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Result("no_match");
}

void CheckTextureOverrideCommand::RunRange(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	// A range checks every slot or element in turn, as the equivalent single
	// lines would. "this" refers to the one being checked:
	int first = (int)target.slot;
	unsigned count = 1;
	if (!target.ResolveRange(state, &first, &count))
		return;

	for (unsigned s = 0; s < count; s++) {
		TextureOverrideMatches matches;
		// Each slot or element of a range is checked through a local target,
		// rather than rewriting the command's own, which every context
		// running it shares:
		ResourceCopyTarget range_target;

		if (target.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_RANGE) {
			// Range bounds are element indices on every pool type, and
			// checking an element does not count as updating it:
			CustomResource *element = pool_element(target.custom_resource_pool, first, s, false);

			range_target.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
			range_target.SetCustomResource(element);
			COMMAND_LIST_LOG(state, "  checktextureoverride = %S\n", element ? element->name.c_str() : L"null");
		} else {
			range_target.type = target.type;
			range_target.shader_type = target.shader_type;
			range_target.slot = (unsigned)first + s;
			COMMAND_LIST_LOG(state, "  checktextureoverride = %s\n", slot_log_name(range_target, range_target.slot).c_str());
		}

		const bool shim_vertex = range_target.type == ResourceCopyTargetType::VERTEX_BUFFER
			&& dx12_shim && state->mOrigContext1 == dx12_shim->shim_context;
		Dx12NativeSkinWeightCheck native_weights(shim_vertex ? range_target.slot : UINT_MAX);
		range_target.FindTextureOverrides(state, NULL, &matches);

		if (!matches.empty())
			RunMatches(state, matches, &range_target);
	}
}

struct LodTextureBindings {
	struct Entry { uint32_t texture, slot; };
	Entry entries[16];
	unsigned count;

	void record(uint32_t texture, unsigned slot)
	{
		if (count > std::size(entries))
			return;
		for (unsigned i = 0; i < count; ++i) {
			if (entries[i].slot == slot) {
				entries[i].texture = texture;
				return;
			}
		}
		if (!texture)
			return;
		if (count < std::size(entries))
			entries[count] = {texture, slot};
		++count;
	}

	unsigned resolve(uint32_t texture, unsigned logical) const
	{
		unsigned physical = UINT_MAX;
		if (count > std::size(entries))
			return logical;
		for (unsigned i = 0; i < count; ++i) {
			if (entries[i].texture != texture)
				continue;
			if (physical != UINT_MAX)
				return logical;
			physical = entries[i].slot;
		}
		return physical == UINT_MAX ? logical : physical;
	}
};

void CheckTextureOverrideCommand::RunMatches(CommandListState *state, TextureOverrideMatches &matches, ResourceCopyTarget *checked)
{
	if (G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Result("matched");
	ResourceCopyTarget *saved_this = NULL;
	bool saved_post;

	auto *checked_target = checked ? checked : &target;
	if (checked_target->type == ResourceCopyTargetType::VERTEX_BUFFER && checked_target->slot == 1 && !checked_target->slot_expression)
		state->checked_texcoord = matches.size() == 1 ? matches[0]->desktop_hash.value_or(0) : 0;
	std::optional<ResourceCopyTarget> physical;
	if (state->binding_scope && !checked_target->slot_expression &&
			(checked_target->type == ResourceCopyTargetType::SHADER_RESOURCE ||
			 checked_target->type == ResourceCopyTargetType::CONSTANT_BUFFER)) {
		physical.emplace();
		physical->type = checked_target->type;
		physical->shader_type = checked_target->shader_type;
		physical->slot = checked_target->ResolveSlot(state);
		checked_target = &*physical;
	}
	const UINT skin_slot = checked_target->type == ResourceCopyTargetType::VERTEX_BUFFER && !checked_target->slot_expression && dx12_shim
		&& state->mOrigContext1 == dx12_shim->shim_context ? checked_target->slot : UINT_MAX;

	saved_this = state->this_target;
	state->this_target = checked_target;
	if (desktop_channel_enabled) {
		uint32_t ids[16];
		size_t id_count = 0;
		uint32_t hash = 0;
		for (auto it = matches.rbegin(); it != matches.rend(); ++it) {
			const auto *match = *it;
			uint32_t ini_id = match->desktop_ini_id;
			if (!ini_id)
				continue;
			DesktopChannelRecordIniHit(ini_id);
			if (match->desktop_hash && !match->allows_duplicate_hash() && id_count < ARRAYSIZE(ids)
					&& std::find(ids, ids + id_count, ini_id) == ids + id_count) {
				ids[id_count++] = ini_id;
				hash = *match->desktop_hash;
			}
		}
		if (id_count >= 2) {
			std::reverse(ids, ids + id_count);
			DesktopChannelRecordConflict(DesktopProtocol::OVERRIDE_TEXTURE, hash, ids, id_count);
		}
	}
	const auto *saved_override = state->texture_override;
	auto *saved_textures = state->lod_textures;
	LodTextureBindings textures;
	const bool index = checked_target->type == ResourceCopyTargetType::INDEX_BUFFER;
	const auto *saved_slots = state->pixel_slots;
	const auto *saved_bindings = state->binding_scope;
	state->binding_scope = nullptr;
	state->pixel_slots = nullptr;
	const auto run = [&] {
		for (auto *match : matches) {
			Dx12InferredSkinOverride inferred(skin_slot, match);
			if (inferred.Skip())
				continue;
			state->texture_override = match;
			if (index) {
				state->lod_textures = nullptr;
				if (!state->post && state->call_info && G->lod_program && G->lod_program->texture_bindings &&
				    !saved_slots && !saved_bindings) {
					auto &tags = G->lod_program->declarations;
					auto tag = tags.find(match);
					if (tag == tags.end() || tag->second.enabled) {
						textures.count = 0;
						state->lod_textures = &textures;
					}
				}
			}
			_RunCommandList(state->post ? &match->post_command_list : &match->command_list, state);
		}
	};
	if (run_pre_and_post_together) {
		saved_post = state->post;
		state->post = false;
		run();
		state->post = true;
		run();
		state->post = saved_post;
	} else {
		run();
	}
	state->texture_override = saved_override;
	state->lod_textures = saved_textures;
	state->pixel_slots = saved_slots;
	state->binding_scope = saved_bindings;

	invalidate_resolved_resources(state);
	state->this_target = saved_this;
}

bool CheckTextureOverrideCommand::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	if (run_pre_and_post_together)
		return (ignore_cto_pre && ignore_cto_post);

	if (post)
		return ignore_cto_post;
	return ignore_cto_pre;
}

static bool note_checked_slot(CheckTextureOverrideCommand *check, CommandListCheckedSlots *slots)
{
	if (!is_static_pipeline_slot(check->target))
		return false;

	auto note_register = [&](auto &registers, unsigned &count) {
		for (unsigned i = 0; i < count; i++) {
			auto &reg = registers[i];
			if (reg.shader_type == check->target.shader_type && reg.slot == check->target.slot) {
				reg.conditions &= slots->path;
				return true;
			}
		}
		if (count == std::size(registers))
			return false;
		registers[count++] = { check->target.shader_type, slots->path, check->target.slot };
		return true;
	};
	switch (check->target.type) {
		case ResourceCopyTargetType::VERTEX_BUFFER: {
			const auto slot = check->target.slot;
			if (slot >= std::size(slots->vb_conditions))
				return false;
			auto &required = slots->vb_conditions[slot];
			required = (slots->vbs & (1u << slot)) ? required & slots->path : slots->path;
			slots->vbs |= 1u << slot;
			return true;
		}
		case ResourceCopyTargetType::INDEX_BUFFER:
			slots->ib_conditions = slots->ib ? slots->ib_conditions & slots->path : slots->path;
			slots->ib = true;
			return true;
		case ResourceCopyTargetType::CONSTANT_BUFFER:
			return note_register(slots->cbs, slots->cb_count);
		case ResourceCopyTargetType::SHADER_RESOURCE:
			return note_register(slots->textures, slots->texture_count);
		default:
			return false;
	}
}

static bool known_on_game_draw(CommandListEvaluatable *evaluatable, float *value, bool dx12_graphics = false);
static const std::shared_ptr<CommandListEvaluatable>& guard_on_game_draw(const std::shared_ptr<CommandListEvaluatable> &evaluatable, bool nonzero);

static bool note_assignment(CommandListVariable *var, int param_idx, float DirectX::XMFLOAT4::*param_component,
		CommandListExpression *expression, float val, CommandListCheckedSlots *slots)
{
	CommandListCheckedAssignment assignment = { var, param_idx, param_component, expression, val };
	unsigned i;

	if (var && (var->flags & VariableFlags::LOCAL_PRE_INITIALIZER))
		return !expression || expression_is_stateless(expression->evaluatable.get(), ExpressionInputs::Draw);

	if (expression && !expression_is_stateless(expression->evaluatable.get()))
		return false;

	for (i = 0; i < slots->assignment_count; i++) {
		if (slots->assignments[i] == assignment)
			return true;
	}
	if (slots->assignment_count == ARRAYSIZE(slots->assignments))
		return false;
	slots->assignments[slots->assignment_count++] = assignment;
	return true;
}

static bool note_guard(CommandListExpression *expression, bool nonzero, CommandListCheckedSlots *slots)
{
	unsigned i;

	for (i = 0; i < slots->guard_count; i++) {
		if (slots->guards[i].expression == expression)
			return slots->guards[i].nonzero == nonzero;
	}
	if (slots->guard_count == ARRAYSIZE(slots->guards))
		return false;
	slots->guards[slots->guard_count].expression = expression;
	slots->guards[slots->guard_count].nonzero = nonzero;
	slots->guard_count++;
	return true;
}

static bool branch_only_checks_texture_overrides(CommandList *pre, CommandList *post, CommandListCheckedSlots *slots, unsigned depth)
{
	CommandListCheckedSlots saved = *slots;

	if ((!pre || CommandListOnlyChecksTextureOverrides(pre, slots, depth))
	    && (!post || CommandListOnlyChecksTextureOverrides(post, slots, depth)))
		return true;

	*slots = saved;
	return false;
}

static bool if_only_checks_texture_overrides(IfCommand *branch, CommandListCheckedSlots *slots, unsigned depth)
{
	CommandListExpression *guard = &branch->expression;
	float known;
	auto *condition = guard->evaluatable.get();
	const bool graphics = slots->dx12_graphics && expression_is_stateless(condition, ExpressionInputs::GraphicsCondition);
	if (known_on_game_draw(condition, &known, graphics)) {
		if (known)
			return branch_only_checks_texture_overrides(branch->true_commands_pre.get(),
					branch->true_commands_post.get(), slots, depth + 1);
		return branch_only_checks_texture_overrides(branch->false_commands_pre.get(),
				branch->false_commands_post.get(), slots, depth + 1);
	}

	// Evaluating the condition changes nothing, and either branch may be
	// the one that runs, unless only one of them will do and the condition
	// is one that can be watched:
	using Conditions = CommandListCheckedSlots::Conditions;
	const Conditions parent = slots->path;
	Conditions positive = 0;
	if (expression_is_stateless(guard->evaluatable.get())) {
		unsigned i = 0;
		while (i < slots->condition_count && slots->conditions[i] != guard)
			++i;
		if (i < std::size(slots->conditions)) {
			if (i == slots->condition_count)
				slots->conditions[slots->condition_count++] = guard;
			positive = 1u << (2 * i);
		}
	}
	slots->path = parent | positive;
	bool if_true = branch_only_checks_texture_overrides(branch->true_commands_pre.get(),
			branch->true_commands_post.get(), slots, depth + 1);
	slots->path = parent | (positive << 1);
	bool if_false = branch_only_checks_texture_overrides(branch->false_commands_pre.get(),
			branch->false_commands_post.get(), slots, depth + 1);
	slots->path = parent;

	if (!if_true && !if_false)
		return false;
	if (if_true == if_false)
		return true;

	const auto &undecided = guard_on_game_draw(branch->expression.evaluatable, if_true);
	if (!expression_is_stateless(undecided.get()))
		return false;
	if (undecided != branch->expression.evaluatable) {
		branch->undecided_on_game_draw.evaluatable = undecided;
		guard = &branch->undecided_on_game_draw;
	}
	return note_guard(guard, if_true, slots);
}

bool CommandListOnlyChecksTextureOverrides(CommandList *command_list, CommandListCheckedSlots *slots, unsigned depth)
{
	// A redirect can change the commands after the draw filter has been cached.
	if (depth > 8 || command_list->runtime_populated)
		return false;

	for (auto &command : command_list->commands) {
		CommandListCommand *cmd = command.get();

		if (IfCommand *branch = dynamic_cast<IfCommand*>(cmd)) {
			if (!if_only_checks_texture_overrides(branch, slots, depth))
				return false;
		} else if (ShaderResourceBatch *batch = dynamic_cast<ShaderResourceBatch*>(cmd)) {
			// The optimiser folds an if/elif/else chain that drives
			// one slot into a batch, so judge each by the chain it
			// was folded from. A plain binding fails as it would
			// outside a batch:
			for (auto &op : batch->operations) {
				auto folded = dynamic_cast<ConditionalSlotCopyOperation*>(op.get());
				IfCommand *branch = folded ? dynamic_cast<IfCommand*>(folded->source_if.get()) : NULL;

				if (!branch || !if_only_checks_texture_overrides(branch, slots, depth))
					return false;
			}
		} else if (RunExplicitCommandList *run = dynamic_cast<RunExplicitCommandList*>(cmd)) {
			if (!run->command_list_section
			    || !CommandListOnlyChecksTextureOverrides(&run->command_list_section->command_list, slots, depth + 1)
			    || !CommandListOnlyChecksTextureOverrides(&run->command_list_section->post_command_list, slots, depth + 1))
				return false;
		} else if (RunLinkedCommandList *linked = dynamic_cast<RunLinkedCommandList*>(cmd)) {
			if (linked->scoped() || !linked->link || !CommandListOnlyChecksTextureOverrides(linked->link, slots, depth + 1))
				return false;
		} else if (CheckTextureOverrideCommand *check = dynamic_cast<CheckTextureOverrideCommand*>(cmd)) {
			if (!note_checked_slot(check, slots))
				return false;
		} else if (CheckTextureOverrideBatch *batch = dynamic_cast<CheckTextureOverrideBatch*>(cmd)) {
			for (auto &merged : batch->checks) {
				if (!note_checked_slot(merged.command.get(), slots))
					return false;
			}
		} else if (VariableAssignment *variable = dynamic_cast<VariableAssignment*>(cmd)) {
			if (!note_assignment(variable->var, -1, NULL, &variable->expression, 0, slots))
				return false;
		} else if (ParamOverride *param = dynamic_cast<ParamOverride*>(cmd)) {
			if (!note_assignment(NULL, param->param_idx, param->param_component, &param->expression, 0, slots))
				return false;
		} else if (ConstantAssignmentBatch *constants = dynamic_cast<ConstantAssignmentBatch*>(cmd)) {
			for (auto &constant : constants->assignments) {
				if (!note_assignment(constant.var, constant.param_idx, constant.param_component, NULL, constant.val, slots))
					return false;
			}
		} else if (!dynamic_cast<CommandPlaceholder*>(cmd) && !dynamic_cast<FrameAnalysisDumpCommand*>(cmd)) {
			return false;
		}
	}

	return true;
}

ClearViewCommand::ClearViewCommand() :
	dsv_depth(0.0),
	dsv_stencil(0),
	clear_depth(false),
	clear_stencil(false),
	clear_uav_uint(false)
{
	memset(fval, 0, sizeof(fval));
	memset(uval, 0, sizeof(uval));
}

static bool UAVSupportsFloatClear(ID3D11UnorderedAccessView *uav)
{
	D3D11_UNORDERED_ACCESS_VIEW_DESC desc;

	// UAVs can be cleared as a float if their format is a float, snorm or
	// unorm, otherwise the clear will fail silently. I didn't include
	// partially typed or block compressed formats in the below list
	// because I doubt they would work (but haven't checked).

	uav->GetDesc(&desc);

	switch (desc.Format) {
		case DXGI_FORMAT_UNKNOWN:
			// Common case
			return false;
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R32G32B32_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_UNORM:
		case DXGI_FORMAT_R16G16B16A16_SNORM:
		case DXGI_FORMAT_R32G32_FLOAT:
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R11G11B10_FLOAT:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_SNORM:
		case DXGI_FORMAT_R16G16_FLOAT:
		case DXGI_FORMAT_R16G16_UNORM:
		case DXGI_FORMAT_R16G16_SNORM:
		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R8G8_UNORM:
		case DXGI_FORMAT_R8G8_SNORM:
		case DXGI_FORMAT_R16_FLOAT:
		case DXGI_FORMAT_D16_UNORM:
		case DXGI_FORMAT_R16_UNORM:
		case DXGI_FORMAT_R16_SNORM:
		case DXGI_FORMAT_R8_UNORM:
		case DXGI_FORMAT_R8_SNORM:
		case DXGI_FORMAT_A8_UNORM:
		case DXGI_FORMAT_R1_UNORM:
		case DXGI_FORMAT_R8G8_B8G8_UNORM:
		case DXGI_FORMAT_G8R8_G8B8_UNORM:
		case DXGI_FORMAT_B5G6R5_UNORM:
		case DXGI_FORMAT_B5G5R5A1_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8X8_UNORM:
		case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		case DXGI_FORMAT_B4G4R4A4_UNORM:
			return true;
		default:
			return false;
	}
}

void ResetPerFrameLimitsCommand::run(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	if (shader)
		shader->executions_this_frame = 0;

	if (resource)
		resource->copies_this_frame = 0;
}

void PresetCommand::run(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	if (exclude)
		preset->Exclude();
	else
		preset->Trigger(this);
}

// Non-indexed auto draws assume vb0 holds one element per vertex.
static UINT auto_draw_count(ID3D11DeviceContext *context, ShimContext *shim, bool indexed)
{
	UINT stride, offset, bytes;
	DXGI_FORMAT format;
	if (shim) {
		auto *buffer = indexed ? shim->BorrowIndexBuffer(&format, &offset) : shim->BorrowVertexBuffer(0, &stride, &offset);
		if (!buffer)
			return 0;
		bytes = static_cast<ShimBuffer*>(buffer)->mDesc.ByteWidth;
	} else {
		Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
		if (indexed)
			context->IAGetIndexBuffer(&buffer, &format, &offset);
		else
			context->IAGetVertexBuffers(0, 1, &buffer, &stride, &offset);
		if (!buffer)
			return 0;
		D3D11_BUFFER_DESC desc;
		buffer->GetDesc(&desc);
		bytes = desc.ByteWidth;
	}
	if (indexed)
		stride = format == DXGI_FORMAT_R16_UINT ? 2 : format == DXGI_FORMAT_R32_UINT ? 4 : 0;
	return stride && offset < bytes ? (bytes - offset) / stride : 0;
}

void DrawCommand::do_indirect_draw_call(CommandListState *state, const char *name,
		void (__stdcall ID3D11DeviceContext::*IndirectDrawCall)(THIS_
		ID3D11Buffer *pBufferForArgs,
		UINT AlignedByteOffsetForArgs))
{
	ResourceCopyInfo info;
	UINT arg = (UINT)args[0].evaluate(state);

	ID3D11Resource *resource = indirect_buffer.GetResource(state, &info);
	if (info.view)
		info.view->Release();

	if (!resource) {
		COMMAND_LIST_LOG(state, "[%S] %s(%p, %u) -> INDIRECT BUFFER IS NULL\n",
				ini_section.c_str(), name, resource, arg);
		return;
	}

	COMMAND_LIST_LOG(state, "[%S] %s(%p, %u)\n", ini_section.c_str(), name, resource, arg);

	(state->mOrigContext1->*IndirectDrawCall)((ID3D11Buffer*)resource, arg);

	resource->Release();
}

void DrawCommand::eval_args(int nargs, INT result[5], CommandListState *state)
{
	for (int i = 0; i < nargs; i++)
		result[i] = (INT)args[i].evaluate(state);
}

static bool prepare_draw(const DrawCommand &draw, CommandListState *state)
{
	auto *mHackerContext = state->mHackerContext;
	auto *info = state->call_info;
	// If this command list was triggered from something currently skipped
	// due to hunting, we also skip any custom draw calls, so that if we
	// are replacing the original draw call we will still be able to see
	// the object being hunted.
	if (info && info->hunting_skip) {
		COMMAND_LIST_LOG(state, "[%S] Draw -> SKIPPED DUE TO HUNTING\n", draw.ini_section.c_str());
		return false;
	}

	// Plug input layout override right before a custom draw call.
	if (!state->input_layout_overrides.empty()) {
		UpdateInputLayout(draw.ini_section.c_str(), state);
		state->mHackerContext->OverrideInputLayout();
	}

	// Ensure IniParams are visible:
	CommandListFlushState(state);

	flush_slot_cache(state);
	if (mHackerContext->GuardShaderResources(draw.type == DrawCommandType::DISPATCH || draw.type == DrawCommandType::DISPATCH_INDIRECT
		|| (draw.type == DrawCommandType::FROM_CALLER && info && (info->type == DrawCall::Dispatch || info->type == DrawCall::DispatchIndirect))))
		invalidate_resolved_resources(state);

	Profiling::injected_draw_calls++;

	return true;
}

void DrawCommand::run(CommandListState *state)
{
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_DRAW);
	HackerContext *mHackerContext = state->mHackerContext;
	ID3D11DeviceContext *mOrigContext1 = state->mOrigContext1;
	DrawCallInfo *info = state->call_info;
	INT eargs[5];

	if (!prepare_draw(*this, state)) {
		if (G->analyse_frame && DesktopAnalysis::commands)
			DesktopAnalysis::commands->Result("rejected");
		return;
	}
	if (G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Result("requested");

	const bool dx12_override = state->texture_override && dx12_shim && mOrigContext1 == dx12_shim->shim_context;
	const auto *saved_override = dx12_override ? Dx12SetSkinDrawOverride(state->texture_override) : nullptr;
	auto dispatch = [state, mOrigContext1](UINT x, UINT y, UINT z) {
		if (state->shim)
			state->shim->RecordDispatch(x, y, z);
		else
			mOrigContext1->Dispatch(x, y, z);
	};
	switch (type) {
		case DrawCommandType::DRAW:
			eval_args(2, eargs, state);
			COMMAND_LIST_LOG(state, "[%S] Draw(%u, %u)\n", ini_section.c_str(), eargs[0], eargs[1]);
			mOrigContext1->Draw(eargs[0], eargs[1]);
			break;
		case DrawCommandType::DRAW_AUTO:
			COMMAND_LIST_LOG(state, "[%S] DrawAuto()\n", ini_section.c_str());
			mOrigContext1->DrawAuto();
			break;
		case DrawCommandType::DRAW_INDEXED:
			eval_args(3, eargs, state);
			COMMAND_LIST_LOG(state, "[%S] DrawIndexed(%u, %u, %i)\n", ini_section.c_str(), eargs[0], eargs[1], (INT)eargs[2]);
			mOrigContext1->DrawIndexed(eargs[0], eargs[1], (INT)eargs[2]);
			break;
		case DrawCommandType::DRAW_INDEXED_INSTANCED:
			eval_args(5, eargs, state);
			COMMAND_LIST_LOG(state, "[%S] DrawIndexedInstanced(%u, %u, %u, %i, %u)\n", ini_section.c_str(), eargs[0], eargs[1], eargs[2], (INT)eargs[3], eargs[4]);
			mOrigContext1->DrawIndexedInstanced(eargs[0], eargs[1], eargs[2], (INT)eargs[3], eargs[4]);
			break;
		case DrawCommandType::DRAW_INSTANCED:
			eval_args(4, eargs, state);
			COMMAND_LIST_LOG(state, "[%S] DrawInstanced(%u, %u, %u, %u)\n", ini_section.c_str(), eargs[0], eargs[1], eargs[2], eargs[3]);
			mOrigContext1->DrawInstanced(eargs[0], eargs[1], eargs[2], eargs[3]);
			break;
		case DrawCommandType::DISPATCH:
			eval_args(3, eargs, state);
			COMMAND_LIST_LOG(state, "[%S] Dispatch(%u, %u, %u)\n", ini_section.c_str(), eargs[0], eargs[1], eargs[2]);
			dispatch(eargs[0], eargs[1], eargs[2]);
			break;
		case DrawCommandType::DRAW_INDEXED_INSTANCED_INDIRECT:
			do_indirect_draw_call(state, "DrawIndexedInstancedIndirect", &ID3D11DeviceContext::DrawIndexedInstancedIndirect);
			break;
		case DrawCommandType::DRAW_INSTANCED_INDIRECT:
			do_indirect_draw_call(state, "DrawInstancedIndirect", &ID3D11DeviceContext::DrawInstancedIndirect);
			break;
		case DrawCommandType::DISPATCH_INDIRECT:
			do_indirect_draw_call(state, "DispatchIndirect", &ID3D11DeviceContext::DispatchIndirect);
			break;
		case DrawCommandType::FROM_CALLER:
			if (!info) {
				COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> NO ACTIVE DRAW CALL\n", ini_section.c_str());
				break;
			}
			switch (info->type) {
				case DrawCall::DrawIndexedInstanced:
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DrawIndexedInstanced(%u, %u, %u, %i, %u)\n", ini_section.c_str(), info->IndexCount, info->InstanceCount, info->FirstIndex, info->FirstVertex, info->FirstInstance);
					mOrigContext1->DrawIndexedInstanced(info->IndexCount, info->InstanceCount, info->FirstIndex, info->FirstVertex, info->FirstInstance);
					break;
				case DrawCall::DrawInstanced:
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DrawInstanced(%u, %u, %u, %u)\n", ini_section.c_str(), info->VertexCount, info->InstanceCount, info->FirstVertex, info->FirstInstance);
					mOrigContext1->DrawInstanced(info->VertexCount, info->InstanceCount, info->FirstVertex, info->FirstInstance);
					break;
				case DrawCall::DrawIndexed:
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DrawIndexed(%u, %u, %i)\n", ini_section.c_str(), info->IndexCount, info->FirstIndex, info->FirstVertex);
					mOrigContext1->DrawIndexed(info->IndexCount, info->FirstIndex, info->FirstVertex);
					break;
				case DrawCall::Draw:
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> Draw(%u, %u)\n", ini_section.c_str(), info->VertexCount, info->FirstVertex);
					mOrigContext1->Draw(info->VertexCount, info->FirstVertex);
					break;
				case DrawCall::DrawInstancedIndirect:
					if (!info->indirect_buffer) {
						LogOverlay(LOG_DIRE, "BUG: draw = from_caller -> DrawInstancedIndirect missing args\n");
						break;
					}
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DrawInstancedIndirect(0x%p, %u)\n", ini_section.c_str(), *info->indirect_buffer, info->args_offset);
					mOrigContext1->DrawInstancedIndirect(*info->indirect_buffer, info->args_offset);
					break;
				case DrawCall::DrawIndexedInstancedIndirect:
					if (!info->indirect_buffer) {
						LogOverlay(LOG_DIRE, "BUG: draw = from_caller -> DrawIndexedInstancedIndirect missing args\n");
						break;
					}
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DrawIndexedInstancedIndirect(0x%p, %u)\n", ini_section.c_str(), *info->indirect_buffer, info->args_offset);
					mOrigContext1->DrawIndexedInstancedIndirect(*info->indirect_buffer, info->args_offset);
					break;
				case DrawCall::DispatchIndirect:
					if (!info->indirect_buffer) {
						LogOverlay(LOG_DIRE, "BUG: draw = from_caller -> DispatchIndirect missing args\n");
						break;
					}
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DispatchIndirect(0x%p, %u)\n", ini_section.c_str(), *info->indirect_buffer, info->args_offset);
					mOrigContext1->DispatchIndirect(*info->indirect_buffer, info->args_offset);
					break;
				case DrawCall::Dispatch:
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> Dispatch(%u, %u, %u)\n", ini_section.c_str(), info->ThreadGroupCountX, info->ThreadGroupCountY, info->ThreadGroupCountZ);
					dispatch(info->ThreadGroupCountX, info->ThreadGroupCountY, info->ThreadGroupCountZ);
					break;
				case DrawCall::DrawAuto:
					COMMAND_LIST_LOG(state, "[%S] Draw = from_caller -> DrawAuto()\n", ini_section.c_str());
					mOrigContext1->DrawAuto();
					break;
				default:
					LogOverlay(LOG_DIRE, "BUG: draw = from_caller -> unknown draw call type\n");
					break;
			}
			break;
		case DrawCommandType::AUTO_VERTEX_COUNT:
		case DrawCommandType::AUTO_INDEX_COUNT:
		case DrawCommandType::AUTO_INDEX_INSTANCE_COUNT: {
			const bool indexed = type != DrawCommandType::AUTO_VERTEX_COUNT;
			const bool instanced = type == DrawCommandType::AUTO_INDEX_INSTANCE_COUNT;
			if (instanced && !info) {
				COMMAND_LIST_LOG(state, "[%S] drawindexedinstanced = auto -> NO ACTIVE DRAW CALL\n", ini_section.c_str());
				break;
			}
			auto *shim = state->shim;
			const UINT auto_count = auto_draw_count(mOrigContext1, shim, indexed);
			if (instanced) {
				COMMAND_LIST_LOG(state, "[%S] drawindexedinstanced = auto -> DrawIndexedInstanced(%u, %u, 0, 0, %u)\n", ini_section.c_str(), auto_count, info->InstanceCount, info->FirstInstance);
			} else if (indexed) {
				COMMAND_LIST_LOG(state, "[%S] drawindexed = auto -> DrawIndexed(%u, 0, 0)\n", ini_section.c_str(), auto_count);
			} else {
				COMMAND_LIST_LOG(state, "[%S] draw = auto -> Draw(%u, 0)\n", ini_section.c_str(), auto_count);
			}
			if (!auto_count)
				COMMAND_LIST_LOG(state, "  Unable to determine %s count\n", indexed ? "index" : "vertex");
			else if (shim && Dx12InDrawScope())
				Dx12ScopeDraw(indexed, auto_count, instanced ? info->InstanceCount : 1, 0, 0, instanced ? info->FirstInstance : 0);
			else if (instanced)
				mOrigContext1->DrawIndexedInstanced(auto_count, info->InstanceCount, 0, 0, info->FirstInstance);
			else if (indexed)
				mOrigContext1->DrawIndexed(auto_count, 0, 0);
			else
				mOrigContext1->Draw(auto_count, 0);
			break;
		}
	}

	if (dx12_override)
		Dx12SetSkinDrawOverride(saved_override);

	if (state->resolved_count && mHackerContext->IsDx12ShimContext())
		invalidate_resolved_resources(state);

	if (GpuWatch::enabled) {
		UINT64 hashes[5];
		state->mHackerContext->GetShaderHashes(hashes);
		GpuWatch::mark_section(mOrigContext1, ini_section.c_str(), hashes);
	}
}

static bool is_shim_device(ID3D11Device *device);

struct StoreCommand::Readback {
	struct Slot {
		Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
		UINT capacity = 0;
	};
	struct Target {
		CustomResourcePool *pool = nullptr;
		uint32_t key = 0;
		bool operator==(const Target &) const = default;
	};
	std::mutex mutex;
	std::atomic<bool> invalidated{false};
	std::array<Slot, 4> slots;
	unsigned head = 0, count = 0, discard = 0;
	ID3D11Device *device = nullptr;
	Microsoft::WRL::ComPtr<ID3D11Resource> source;
	UINT64 offset = 0;
	Target destination;

	void invalidate()
	{
		std::unique_lock lock(mutex, std::try_to_lock);
		if (lock) {
			discard = count;
			source.Reset();
		} else {
			invalidated = true;
		}
	}

	bool poll(CommandListState *state, ID3D11Resource *resource, Target output,
			UINT copy_offset, UINT copy_size, UINT value_offset, float &value);
};

StoreCommand::StoreCommand(bool asynchronous)
{
	if (asynchronous)
		async = std::make_unique<Readback>();
}

StoreCommand::~StoreCommand() = default;

bool StoreCommand::Readback::poll(CommandListState *state, ID3D11Resource *resource, Target output,
		UINT copy_offset, UINT copy_size, UINT value_offset, float &value)
{
	// One parsed command can run on different devices. Never stall a draw behind another context.
	std::unique_lock lock(mutex, std::try_to_lock);
	if (!lock) {
		invalidated = true;
		return false;
	}
	auto *context = state->mOrigContext1;
	if (device != state->mOrigDevice1) {
		slots = {};
		head = count = discard = 0;
		device = state->mOrigDevice1;
	}
	if (invalidated.exchange(false) || source.Get() != resource || offset != copy_offset + value_offset || destination != output) {
		// Keep obsolete copies in flight so changing offsets cannot grow the queue.
		discard = count;
		source = resource;
		offset = copy_offset + value_offset;
		destination = output;
	}

	bool ready = false;
	while (count) {
		auto *buffer = slots[head].buffer.Get();
		D3D11_MAPPED_SUBRESOURCE mapped{};
		HRESULT hr = context->Map(buffer, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
			break;
		if (SUCCEEDED(hr)) {
			if (!discard) {
				memcpy(&value, static_cast<const uint8_t*>(mapped.pData) + value_offset, sizeof(value));
				ready = true;
			}
			context->Unmap(buffer, 0);
		}
		if (discard)
			--discard;
		head = (head + 1) % slots.size();
		--count;
	}
	if (count == slots.size())
		return ready;
	auto &slot = slots[(head + count) % slots.size()];
	if (slot.capacity < copy_size) {
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = copy_size;
		desc.Usage = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
		LockResourceCreationMode();
		HRESULT hr = device->CreateBuffer(&desc, nullptr, &buffer);
		UnlockResourceCreationMode();
		if (FAILED(hr))
			return ready;
		slot.buffer = std::move(buffer);
		slot.capacity = copy_size;
	}
	D3D11_BOX box{copy_offset, 0, 0, copy_offset + copy_size, 1, 1};
	context->CopySubresourceRegion(slot.buffer.Get(), 0, 0, 0, 0, resource, 0, &box);
	++count;
	return ready;
}

void StoreCommand::run(CommandListState* state)
{
	HackerContext* hacker_context = state->mHackerContext;
	ID3D11DeviceContext* orig_context = state->mOrigContext1;
	if (async && state->frame && state->frame->replay &&
			(!state->frame->first_picture || !presentation_owned_depth))
		return;
	auto *queue = async && !state->shim && !is_shim_device(state->mOrigDevice1) &&
			orig_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? async.get() : nullptr;
	if (async && !queue)
		async->invalidate();

	Microsoft::WRL::ComPtr<ID3D11View> src_view;
	Microsoft::WRL::ComPtr<ID3D11Resource> src_resource;
	ResourceCopyInfo src_info;
	src_resource.Attach(src.GetResource(state, &src_info));
	src_view.Attach(src_info.view);

	if (!src_resource)
	{
		if (queue)
			queue->invalidate();
		LogInfo("StoreCommand: Failed to acquire source resource\n");
		return;
	}

	D3D11_RESOURCE_DIMENSION dimension;
	src_resource->GetType(&dimension);
	float index = offset_expression->evaluate(state);
	if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER || !(index >= 0 && double(index) <= UINT_MAX)) {
		if (queue)
			queue->invalidate();
		SetOutputValue(state, 0);
		return;
	}
	D3D11_BUFFER_DESC src_desc = {};
	static_cast<ID3D11Buffer*>(src_resource.Get())->GetDesc(&src_desc);

	const UINT value_index = static_cast<UINT>(index);
	const UINT value_size = sizeof(float);

	// StoreCommand historically treats the source as a flat sequence of 4-byte values.
	// The requested offset is therefore a value index, regardless of whether the underlying buffer is structured.
	const UINT64 value_byte_offset = static_cast<UINT64>(value_index) * value_size;

	float value;

	// Prefer reading requested value from the CPU-side cache whenever it is available.
	if (TryReadValueFromCache(src_resource.Get(), value_byte_offset, value))
	{
		if (queue)
			queue->invalidate();
		SetOutputValue(state, value);
		return;
	}

	UINT64 copy_offset = 0;
	UINT64 copy_size = 0;
	UINT value_offset = 0;

	// Calculate the GPU copy region required to retrieve the value.
	if (!CalculateCopyRegion(src_desc, value_size, value_byte_offset, &copy_offset, &copy_size, &value_offset) ||
			copy_offset > src_desc.ByteWidth || copy_size > src_desc.ByteWidth - copy_offset)
	{
		if (queue)
			queue->invalidate();
		SetOutputValue(state, 0.0f);
		return;
	}

	if (queue) {
		// Resolving a pool variable for assignment can evict a different key before a result exists.
		Readback::Target target;
		if (pool_var.pool_dynamic_index_expression) {
			target.pool = pool_var.custom_resource_pool->ResolvePool();
			target.key = std::bit_cast<uint32_t>(pool_var.pool_dynamic_index_expression->evaluate(state));
		}
		if (!queue->poll(state, src_resource.Get(), target, UINT(copy_offset), UINT(copy_size), value_offset, value))
			return;
		if (!target.pool) {
			SetOutputValue(state, value);
		} else if (auto *output = target.pool->GetVariable(std::bit_cast<float>(target.key), false, false, true)) {
			LogVariableWrite(&output->fval);
			output->fval = value;
		}
		return;
	}

	// Fall back to GPU readback when the value is not available in the cache.
	if (ReadValueFromGPU(hacker_context, orig_context, src_resource.Get(), copy_offset, copy_size, value_offset, value))
	{
		SetOutputValue(state, value);
	}
	else
	{
		SetOutputValue(state, 0.0f);
	}
}

// Calculate the source copy region needed to retrieve a value from the buffer.
bool StoreCommand::CalculateCopyRegion(
	const D3D11_BUFFER_DESC& src_desc,
	const UINT value_size,
	UINT64 value_byte_offset,
	UINT64* copy_offset,
	UINT64* copy_size,
	UINT* value_offset)
{
	const bool is_structured = (src_desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) != 0;

	if (!is_structured)
	{
		// Non-structured buffers have no structure-alignment restriction,
		// so only the requested 4-byte value needs to be copied.
		*copy_offset = value_byte_offset;
		*copy_size = value_size;
		*value_offset = 0;
		return true;
	}

	const UINT stride = src_desc.StructureByteStride;

	if (stride == 0)
		return false;

	// CopySubresourceRegion requires a structured-buffer copy region to contain complete structure elements.
	// Find the first structure touched by the requested value.
	const UINT64 first_struct_offset = (value_byte_offset / stride) * stride;

	// The requested value occupies [value_byte_offset, value_end_offset).
	const UINT64 value_end_offset = value_byte_offset + value_size;

	// Round the end of the requested value up to a structure boundary.
	// This allows the requested 4-byte value to span multiple structures
	// when StructureByteStride is smaller than value_size.
	const UINT64 copy_end_offset = ((value_end_offset + stride - 1) / stride) * stride;

	// Copy whole structures, potentially more than one, while retaining
	// the requested value's byte offset within the copied staging data.
	*copy_offset = first_struct_offset;
	*copy_size = copy_end_offset - first_struct_offset;
	*value_offset = static_cast<UINT>(value_byte_offset - first_struct_offset);

	return true;
}

// Read a value from the source buffer through the CPU-readable staging buffer.
bool StoreCommand::ReadValueFromGPU(
	HackerContext* hacker_context,
	ID3D11DeviceContext* orig_context,
	ID3D11Resource* src_resource,
	UINT64 copy_offset,
	UINT64 copy_size,
	UINT value_offset,
	float& value)
{
	D3D11_BOX box = {};
	box.left = static_cast<UINT>(copy_offset);
	box.right = static_cast<UINT>(copy_offset + copy_size);
	box.top = 0;
	box.bottom = 1;
	box.front = 0;
	box.back = 1;

	// Acquire a cached staging buffer. Buffers are pooled by size and reused
	// across calls to avoid repeated CreateBuffer() overhead.
	//
	// The staging buffer is always a linear CPU-readable buffer. It does not
	// need to be structured even when the source buffer is structured.
	//
	// Its size is the complete copy region, which may contain multiple
	// structures when the requested value crosses a structure boundary.
	ID3D11Buffer* staging = hacker_context->GetReadbackBuffer(static_cast<UINT>(copy_size));

	if (!staging)
	{
		LogInfo("StoreCommand: Failed to acquire readback buffer\n");
		return false;
	}

	// Copy the required source region into the CPU-readable staging buffer.
	orig_context->CopySubresourceRegion(staging, 0, 0, 0, 0, src_resource, 0, &box);

	// Map the staging buffer so the requested value can be read by the CPU.
	D3D11_MAPPED_SUBRESOURCE map = {};

	HRESULT hr = orig_context->Map(staging, 0, D3D11_MAP_READ, 0, &map);

	if (FAILED(hr))
	{
		LogInfo("StoreCommand: Map(D3D11_MAP_READ) failed (hr=0x%08X)\n", hr);
		return false;
	}

	// The staging buffer starts at copy_offset in the source resource.
	// value_offset points from the beginning of the staging buffer to the
	// requested 4-byte value.
	const uint8_t* data = static_cast<const uint8_t*>(map.pData);

	// Read the value before Unmap(), since the mapped pointer becomes
	// invalid after the staging resource is unmapped.
	memcpy(&value, data + value_offset, sizeof(float));

	orig_context->Unmap(staging, 0);

	return true;
}

// Try to read the requested value directly from the CPU-side resource cache.
// Returns false when the resource has no cached snapshot or the requested range is not fully covered by it.
bool StoreCommand::TryReadValueFromCache(ID3D11Resource* resource, UINT64 byte_offset, float& value)
{
	CriticalSectionGuard(&G->mCriticalSection);

	ResourceHandleInfo* handle_info = GetBufferHashInfo(resource);

	if (!handle_info ||
		!handle_info->cached_data ||
		byte_offset > handle_info->cached_data_size ||
		sizeof(float) > handle_info->cached_data_size - byte_offset)
	{
		return false;
	}

	const uint8_t* cached_data = handle_info->GetCachedData((size_t)byte_offset, sizeof(float));
	memcpy(&value, cached_data + byte_offset, sizeof(float));

	return true;
}

void StoreCommand::SetOutputValue(CommandListState* state, float value)
{
	CommandListVariable* dst_var = var ? var : pool_var.GetPoolVariable(state, true);
	if (!dst_var)
		return;
	LogVariableWrite(&dst_var->fval);
	dst_var->fval = value;
}

void SkipCommand::run(CommandListState *state)
{
	if (G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Result(state->call_info ? "skip" : "no_draw");
	COMMAND_LIST_LOG(state, "[%S] handling = skip\n", ini_section.c_str());

	if (state->call_info) {
		state->call_info->skip = true;
		if (state->shim && state->texture_override && !state->post && Dx12InSkinDispatch() &&
		    state->this_target && state->this_target->type == ResourceCopyTargetType::VERTEX_BUFFER &&
		    !state->this_target->slot_expression && !state->this_target->slot)
			Dx12SkipSkinPosition(state->texture_override);
	} else
		COMMAND_LIST_LOG(state, "  No active draw call to skip\n");
}

void AbortCommand::run(CommandListState *state)
{
	if (G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Result("abort");
	COMMAND_LIST_LOG(state, "[%S] handling = abort\n", ini_section.c_str());

	state->aborted = true;
}

FrameAnalysisChangeOptionsCommand::FrameAnalysisChangeOptionsCommand(wstring *val)
{
	wchar_t *buf;
	size_t size = val->size() + 1;

	// parse_enum_option_string replaces spaces with NULLs, so it can't
	// operate on the buffer in the wstring directly. I could potentially
	// change it to work without modifying the string, but for now it's
	// easier to just make a copy of the string:
	buf = new wchar_t[size];
	wcscpy_s(buf, size, val->c_str());

	analyse_options = parse_enum_option_string<const wchar_t *, FrameAnalysisOptions, wchar_t*>
		(FrameAnalysisOptionNames, buf, NULL);

	delete [] buf;
}

void FrameAnalysisChangeOptionsCommand::run(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	state->mHackerContext->FrameAnalysisTrigger(analyse_options);
}

bool FrameAnalysisChangeOptionsCommand::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	return (G->hunting == HUNTING_MODE_DISABLED || G->frame_analysis_registered == false);
}

struct ViewInfo {
	DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
	bool is_buffer_view = false;
	UINT first_element = 0;
	UINT num_elements = 0;
};

static ViewInfo GetViewInfo(ResourceCopyTargetType type, ID3D11View* view)
{
	ViewInfo info;

	if (!view)
		return info;

	switch (type) 
	{
	case ResourceCopyTargetType::SHADER_RESOURCE: 
	{
		D3D11_SHADER_RESOURCE_VIEW_DESC desc;
		static_cast<ID3D11ShaderResourceView*>(view)->GetDesc(&desc);

		info.format = desc.Format;

		if (desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFER ||
			desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX) {
			info.is_buffer_view = true;
			info.first_element = desc.Buffer.FirstElement;
			info.num_elements = desc.Buffer.NumElements;
		}

		break;
	}
	case ResourceCopyTargetType::RENDER_TARGET: 
	{
		D3D11_RENDER_TARGET_VIEW_DESC desc;
		static_cast<ID3D11RenderTargetView*>(view)->GetDesc(&desc);

		info.format = desc.Format;

		if (desc.ViewDimension == D3D11_RTV_DIMENSION_BUFFER) {
			info.is_buffer_view = true;
			info.first_element = desc.Buffer.FirstElement;
			info.num_elements = desc.Buffer.NumElements;
		}

		break;
	}
	case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
	{
		D3D11_DEPTH_STENCIL_VIEW_DESC desc;
		static_cast<ID3D11DepthStencilView*>(view)->GetDesc(&desc);

		info.format = desc.Format;

		// DSVs cannot represent buffers.
		break;
	}
	case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
	{
		D3D11_UNORDERED_ACCESS_VIEW_DESC desc;
		static_cast<ID3D11UnorderedAccessView*>(view)->GetDesc(&desc);

		info.format = desc.Format;

		if (desc.ViewDimension == D3D11_UAV_DIMENSION_BUFFER) {
			info.is_buffer_view = true;
			info.first_element = desc.Buffer.FirstElement;
			info.num_elements = desc.Buffer.NumElements;
		}

		break;
	}
	}

	return info;
}

static DXGI_FORMAT GetTextureFormat(ID3D11Resource* resource, D3D11_RESOURCE_DIMENSION dimension)
{
	switch (dimension) 
	{
	case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
	{
		D3D11_TEXTURE1D_DESC desc;
		static_cast<ID3D11Texture1D*>(resource)->GetDesc(&desc);
		return desc.Format;
	}
	case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
	{
		D3D11_TEXTURE2D_DESC desc;
		static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
		return desc.Format;
	}
	case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
	{
		D3D11_TEXTURE3D_DESC desc;
		static_cast<ID3D11Texture3D*>(resource)->GetDesc(&desc);
		return desc.Format;
	}
	default:
		// Buffers do not have a DXGI_FORMAT in their resource description.
		return DXGI_FORMAT_UNKNOWN;
	}
}

static D3D11_RESOURCE_DIMENSION FillInMissingInfo(ResourceCopyTargetType type, ID3D11Resource *resource, ResourceCopyInfo *info, UINT *view_byte_count = nullptr)
{
	D3D11_RESOURCE_DIMENSION dimension;
	resource->GetType(&dimension);

	// Some of these values may already have been supplied by the caller.
	// Only fill in missing values, preserving explicitly provided information.

	// First get information intrinsic to the resource itself.
	if (dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
		D3D11_BUFFER_DESC desc;
		static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);

		// Do not allow an existing buffer size to exceed the actual resource size.
		// Otherwise, use the complete buffer.
		if (info->size)
			info->size = min(info->size, desc.ByteWidth);
		else
			info->size = desc.ByteWidth;

		// Structured buffers provide their element size directly.
		if (!info->stride)
			info->stride = desc.StructureByteStride;
	}

	if (info->view) {
		// Extract format and, when applicable, buffer range information from the view.
		const ViewInfo view_info = GetViewInfo(type, info->view);

		// Preserve a caller-provided format; otherwise prefer the format of the view,
		// since a view may reinterpret the underlying resource.
		if (info->format == DXGI_FORMAT_UNKNOWN)
			info->format = view_info.format;

		// For typed buffers, the DXGI format determines the element size.
		// Structured buffers already obtained their stride from the resource description above.
		if (!info->stride)
			info->stride = dxgi_format_size(info->format);

		// FirstElement and NumElements are meaningful only for buffer views.
		// Calculate these after determining the stride because both values are expressed in elements rather than bytes.
		if (view_info.is_buffer_view) {
			if (view_byte_count)
				*view_byte_count = view_info.num_elements * info->stride;
			if (!info->offset)
				info->offset =
				view_info.first_element * info->stride;

			if (!info->size)
				info->size =
				view_info.num_elements * info->stride + info->offset;
		}
	}
	else if (info->format == DXGI_FORMAT_UNKNOWN) {
		// With no view available, fall back to the texture's native format.
		// This is important for resources such as the back buffer, which may not have an associated view.
		info->format = GetTextureFormat(resource, dimension);
	}

	if (!info->stride) {
		// This catches unstructured typed buffers, such as Index Buffers,
		// which may not have a structured stride but do have a DXGI format.
		info->stride = dxgi_format_size(info->format);

		// Constant Buffers and other unformatted, unstructured buffers have
		// neither a format-derived element size nor StructureByteStride.
		// In that case, treat the whole buffer as one element.
		if (!info->stride)
			info->stride = info->size;
	}

	return dimension;
}

void FrameAnalysisDumpCommand::run(CommandListState *state)
{
	ResourceCopyInfo info;

	// Fast exit if frame analysis is currently inactive:
	if (!G->analyse_frame)
		return;

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	// A range dumps every slot or pool element in turn:
	int first = 0;
	unsigned count = 1;
	if (target.IsRange() && !target.ResolveRange(state, &first, &count))
		return;

	for (unsigned i = 0; i < count; i++) {
		wstring name = target_name;
		// Each element of a range is named by a local target, rather than
		// rewriting the command's own, which every context running it shares:
		ResourceCopyTarget element;
		ResourceCopyTarget &source = target.IsRange() ? element : target;

		if (target.IsRange()) {
			int index = first + (int)i;

			name += L"-" + std::to_wstring(index);
			if (target.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_RANGE) {
				// GetResource(id, template_lookup, use_ring_index, is_assignment).
				// Range bounds are element indices on every pool type, so
				// bypass fifo / spatial key lookup, and dumping an element
				// does not count as updating it:
				element.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
				element.SetCustomResource(target.custom_resource_pool->GetResource((float)index, false, true, false));
			} else {
				element.type = target.type;
				element.shader_type = target.shader_type;
				element.slot = (unsigned)index;
			}
		}

		ID3D11Resource *resource = source.GetResource(state, &info);
		if (!resource) {
			COMMAND_LIST_LOG(state, "  No resource to dump (%S)\n", name.c_str());
			continue;
		}

		// Fill in any missing info before handing it to frame analysis. The
		// format is particularly important to try to avoid saving TYPELESS
		// resources:
		FillInMissingInfo(target.type, resource, &info);

		state->mHackerContext->FrameAnalysisDump(resource, analyse_options, name.c_str(), info.format, info.stride, info.offset);

		resource->Release();
		if (info.view)
			info.view->Release();
		info = ResourceCopyInfo();
	}
}

bool FrameAnalysisDumpCommand::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	return (G->hunting == HUNTING_MODE_DISABLED || G->frame_analysis_registered == false);
}

UpscalingFlipBBCommand::UpscalingFlipBBCommand(wstring section) :
	ini_section(section)
{
	G->upscaling_command_list_using_explicit_bb_flip = true;
}

UpscalingFlipBBCommand::~UpscalingFlipBBCommand()
{
	G->upscaling_command_list_using_explicit_bb_flip = false;
}

void UpscalingFlipBBCommand::run(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "[%S] special = upscaling_switch_bb\n", ini_section.c_str());

	G->bb_is_upscaling_bb = false;
}

void Draw3DMigotoOverlayCommand::run(CommandListState *state)
{
	COMMAND_LIST_LOG(state, "[%S] special = draw_3dmigoto_overlay\n", ini_section.c_str());

	HackerSwapChain *mHackerSwapChain = state->mHackerDevice->GetHackerSwapChain();
	if (mHackerSwapChain && mHackerSwapChain->mOverlay) {
		mHackerSwapChain->mOverlay->DrawOverlay();
		G->suppress_overlay = true;
	} else if (dx12_shim && Dx12DrawOverlay()) {
		G->suppress_overlay = true;
	}
}

void CopyCommandListCommand::run(CommandListState* state)
{
	// Operation enters "failed" state when recursively resolved SRC root is DST.
	// It allows to bail on cyclic reference to avoid runtime overhead from warnings spam.
	if (failed_root) {
		if (src && failed_root != src->command_list.ResolveCommandList())
			failed_root = nullptr;  // Recover from "failed" state if SRC root changed.
		else
			return;
	}

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	if (!dst->command_list.SetSourceCommandList(src ? &src->command_list : nullptr)) {
		if (!src) {
			assert(false); // Should never happen.
			return;
		}
		// Cyclic reference encountered. Enter "failed" state.
		failed_root = src->command_list.ResolveCommandList();
		return;
	}

	if (!dst->post_command_list.SetSourceCommandList(src ? &src->post_command_list : nullptr)) {
		if (!src) {
			assert(false); // Should never happen.
			return;
		}
		// Cyclic reference encountered. Enter "failed" state.
		failed_root = src->command_list.ResolveCommandList();  // Both pre and post are synced.
		return;
	}
}

#pragma endregion Commands


#pragma region CustomShader

struct Dx12ComputeCache {
	struct Input {
		UINT slot;
		UINT64 id = 0, version = 0;
	};
	struct Copy {
		ResourceCopyOperation *operation;
		UINT64 id = 0, version = 0;
	};
	struct Parameter {
		ParamOverride *assignment;
		UINT preceding_dispatches;
		UINT last = 0;
	};
	struct Prefix {
		Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
		CommandList resume;
		UINT dispatches = 0;
		UINT previous_candidate = 0;
		bool reused = false;
		UINT64 source, source_version;
	};

	ResourceCopyOperation *reset = nullptr;
	std::vector<Copy> copies;
	std::vector<Input> inherited;
	std::vector<Parameter> parameters;
	std::vector<UINT> rows;
	std::vector<DirectX::XMFLOAT4> previous;
	CommandList replay;
	std::unique_ptr<Prefix> prefix;
	UINT dispatches = 0;
	UINT64 output_id = 0, output_version = 0;

	static std::unique_ptr<Dx12ComputeCache> Match(CommandList &list, const ShimShader &shader);
	void RunAndSavePrefix(CommandList &list, CommandListState *state, UINT count, D3D11_BUFFER_DESC desc);
	void Run(CommandList &list, CommandListState *state, const ShimShader &shader);
};

CustomShader::CustomShader() :
	vs_override(false), hs_override(false), ds_override(false),
	gs_override(false), ps_override(false), cs_override(false),
	vs(NULL), hs(NULL), ds(NULL), gs(NULL), ps(NULL), cs(NULL),
	vs_bytecode(NULL), hs_bytecode(NULL), ds_bytecode(NULL),
	gs_bytecode(NULL), ps_bytecode(NULL), cs_bytecode(NULL),
	blend_override(0), blend_state(NULL),
	blend_sample_mask(0xffffffff), blend_sample_mask_merge_mask(0xffffffff),
	depth_stencil_override(0), depth_stencil_state(NULL),
	stencil_ref(0), stencil_ref_mask(~0),
	rs_override(0), rs_state(NULL),
	topology(D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED),
	substantiated(false), dxc_added(false),
	max_executions_per_frame(0),
	frame_no(0),
	executions_this_frame(0),
	sampler_override(0),
	sampler_state(nullptr),
	compile_flags(D3DCompileFlags::OPTIMIZATION_LEVEL3)
{
	int i;

	for (i = 0; i < 4; i++) {
		blend_factor[i] = 1.0f;
		blend_factor_merge_mask[i] = ~0;
	}
	memset(sampler_slots, 0, sizeof(sampler_slots));
}

CustomShader::~CustomShader()
{
	if (vs)
		vs->Release();
	if (hs)
		hs->Release();
	if (ds)
		ds->Release();
	if (gs)
		gs->Release();
	if (ps)
		ps->Release();
	if (cs)
		cs->Release();

	if (blend_state)
		blend_state->Release();
	if (depth_stencil_state)
		depth_stencil_state->Release();
	if (rs_state)
		rs_state->Release();

	if (vs_bytecode)
		vs_bytecode->Release();
	if (hs_bytecode)
		hs_bytecode->Release();
	if (ds_bytecode)
		ds_bytecode->Release();
	if (gs_bytecode)
		gs_bytecode->Release();
	if (ps_bytecode)
		ps_bytecode->Release();
	if (cs_bytecode)
		cs_bytecode->Release();
	if (sampler_state)
		sampler_state->Release();
}

static void note_buffer_srv_slots(ID3DBlob *bytecode, UINT64 slots[2])
{
	ShaderBindings bindings{};
	if (get_shader_bindings_from_bytecode(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), &bindings))
		get_buffer_srv_slots(bindings, slots);
}

static ShimShaderRestore shim_shader_restore(CommandList *list, unsigned depth,
		std::unordered_map<CommandList*, ShimShaderRestore> &checked)
{
	using Restore = ShimShaderRestore;
	using Type = ResourceCopyTargetType;
	if (!list || list->runtime_populated || list->ResolveCommandList() != list || depth > MAX_COMMAND_LIST_RECURSION)
		return Restore::OUTPUTS_AND_VIEWPORTS;
	// A recursive call sees the conservative value until the walk finishes.
	auto [entry, inserted] = checked.try_emplace(list, Restore::OUTPUTS_AND_VIEWPORTS);
	if (!inserted)
		return entry->second;

	auto restore = Restore::NONE;
	auto include = [&](CommandList *child) {
		restore = (std::max)(restore, shim_shader_restore(child, depth + 1, checked));
	};
	for (const auto &command : list->commands) {
		auto *cmd = command.get();
		// A nested custom shader restores its own outputs and viewports.
		if (dynamic_cast<RunCustomShaderCommand*>(cmd))
			continue;
		if (auto branch = dynamic_cast<IfCommand*>(cmd)) {
			include((list->post ? branch->true_commands_post : branch->true_commands_pre).get());
			include((list->post ? branch->false_commands_post : branch->false_commands_pre).get());
		} else if (auto run = dynamic_cast<RunExplicitCommandList*>(cmd)) {
			if (!run->command_list_section)
				return Restore::OUTPUTS_AND_VIEWPORTS;
			if (!list->post || run->run_pre_and_post_together)
				include(&run->command_list_section->command_list);
			if (list->post || run->run_pre_and_post_together)
				include(&run->command_list_section->post_command_list);
		} else if (typeid(*cmd) == typeid(ResourceCopyOperation)) {
			auto *copy = static_cast<ResourceCopyOperation*>(cmd);
			if (copy->options & ResourceCopyOptions::SET_VIEWPORT)
				return Restore::OUTPUTS_AND_VIEWPORTS;
			const auto &dst = copy->dst;
			switch (dst.type) {
			case Type::RENDER_TARGET:
			case Type::DEPTH_STENCIL_TARGET:
				restore = Restore::OUTPUTS;
				break;
			case Type::UNORDERED_ACCESS_VIEW:
				restore = (std::max)(restore, dst.shader_type == L'c' ? Restore::COMPUTE_UAV : Restore::OUTPUTS);
				break;
			case Type::SHADER_RESOURCE:
			case Type::CONSTANT_BUFFER:
			case Type::VERTEX_BUFFER:
			case Type::INDEX_BUFFER:
			case Type::CUSTOM_RESOURCE:
				break;
			default:
				return Restore::OUTPUTS_AND_VIEWPORTS;
			}
		} else if (auto batch = dynamic_cast<ShaderResourceBatch*>(cmd)) {
			for (const auto &op : batch->operations)
				if (typeid(*op) != typeid(ResourceCopyOperation) || (op->options & ResourceCopyOptions::SET_VIEWPORT))
					return Restore::OUTPUTS_AND_VIEWPORTS;
		} else if (!dynamic_cast<DrawCommand*>(cmd)
		    && !dynamic_cast<AssignmentCommand*>(cmd) && !dynamic_cast<ConstantAssignmentBatch*>(cmd)
		    && !dynamic_cast<SamplerBindCommand*>(cmd)) {
			return Restore::OUTPUTS_AND_VIEWPORTS;
		}
		if (restore == Restore::OUTPUTS_AND_VIEWPORTS)
			return restore;
	}
	checked[list] = restore;
	return restore;
}

static void analyse_shim_custom_shaders()
{
	std::unordered_map<CommandList*, ShimShaderRestore> checked;
	for (auto &[name, shader] : customShaders) {
		const auto pre = shim_shader_restore(&shader.command_list, 0, checked);
		const auto post = shim_shader_restore(&shader.post_command_list, 0, checked);
		shader.shim_restore = (std::max)(pre, post);
	}
}

void CustomShader::substantiate(ID3D11Device *mOrigDevice1)
{
	if (substantiated) {
		add_dxc_shaders(mOrigDevice1);
		return;
	}
	ShaderStats::Timer timer(ShaderStats::first_use);
	Profiling::Spike::Scope spike(Profiling::Spike::MOD_SHADER_ON_USE, command_list.ini_section.c_str());
	substantiated = true;

	const bool shim = dx12_shim && mOrigDevice1 == static_cast<ID3D11Device*>(dx12_shim->shim_device);
	auto create = [&](size_t stage, auto method, ID3DBlob *&bytecode, auto **shader) {
		note_buffer_srv_slots(bytecode, buffer_srv_slots[stage]);
		auto start = shim ? 0 : ShaderStats::now();
		(mOrigDevice1->*method)(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, shader);
		ShaderStats::driver.elapsed(start);
		CleanupShaderMaps(*shader);
		bytecode->Release();
		bytecode = nullptr;
	};

	if (vs_bytecode)
		create(0, &ID3D11Device::CreateVertexShader, vs_bytecode, &vs);
	if (hs_bytecode)
		create(1, &ID3D11Device::CreateHullShader, hs_bytecode, &hs);
	if (ds_bytecode)
		create(2, &ID3D11Device::CreateDomainShader, ds_bytecode, &ds);
	if (gs_bytecode)
		create(3, &ID3D11Device::CreateGeometryShader, gs_bytecode, &gs);
	if (ps_bytecode)
		create(4, &ID3D11Device::CreatePixelShader, ps_bytecode, &ps);
	if (cs_bytecode) {
		create(5, &ID3D11Device::CreateComputeShader, cs_bytecode, &cs);
		if (cs && shim && direct_shim_commands()) {
			compute_only = cs_override && !vs_override && !hs_override && !ds_override && !gs_override && !ps_override
				&& !blend_override && !depth_stencil_override && !rs_override && !sampler_override
				&& topology == D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED
				&& std::ranges::none_of(sampler_slots, [](UINT16 slots) { return slots != 0; });
			if (!ShimNative())
				compute_cache = Dx12ComputeCache::Match(command_list, *ShimShaderOf(cs));
		}
	}

	if (blend_override == 1) // 2 will merge the blend state at draw time
		mOrigDevice1->CreateBlendState(&blend_desc, &blend_state);

	if (depth_stencil_override == 1) // 2 will merge depth/stencil state at draw time
		mOrigDevice1->CreateDepthStencilState(&depth_stencil_desc, &depth_stencil_state);

	if (rs_override == 1) // 2 will merge rasterizer state at draw time
		mOrigDevice1->CreateRasterizerState(&rs_desc, &rs_state);

	if (sampler_override == 1)
		mOrigDevice1->CreateSamplerState(&sampler_desc, &sampler_state);

	add_dxc_shaders(mOrigDevice1);
}

// Similar to memcpy, but also takes a mask. Any bits in the mask that are set
// to 0 will be unchanged in the destination, while bits that are set to 1 will
// be copied from the source buffer.
static void memcpy_masked_merge(void *dest, void *src, void *mask, size_t n)
{
	char *c_dest = (char*)dest;
	char *c_src = (char*)src;
	char *c_mask = (char*)mask;
	size_t i;

	for (i = 0; i < n; i++)
		c_dest[i] = c_dest[i] & ~c_mask[i] | c_src[i] & c_mask[i];
}

void CustomShader::merge_blend_states(ID3D11BlendState *src_state, FLOAT src_blend_factor[4], UINT src_sample_mask, ID3D11Device *mOrigDevice1)
{
	D3D11_BLEND_DESC src_desc;
	int i;

	if (blend_override != 2)
		return;

	if (blend_state)
		blend_state->Release();
	blend_state = NULL;

	if (src_state) {
		src_state->GetDesc(&src_desc);
	} else {
		// There is no state set, so DX will be using defaults. Set the
		// source description to the defaults so the merge will still
		// work as expected:
		src_desc.AlphaToCoverageEnable = FALSE;
		src_desc.IndependentBlendEnable = FALSE;
		for (i = 0; i < 8; i++) {
			src_desc.RenderTarget[i].BlendEnable = FALSE;
			src_desc.RenderTarget[i].SrcBlend = D3D11_BLEND_ONE;
			src_desc.RenderTarget[i].DestBlend = D3D11_BLEND_ZERO;
			src_desc.RenderTarget[i].BlendOp = D3D11_BLEND_OP_ADD;
			src_desc.RenderTarget[i].SrcBlendAlpha = D3D11_BLEND_ONE;
			src_desc.RenderTarget[i].DestBlendAlpha = D3D11_BLEND_ZERO;
			src_desc.RenderTarget[i].BlendOpAlpha = D3D11_BLEND_OP_ADD;
			src_desc.RenderTarget[i].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		}
	}

	memcpy_masked_merge(&blend_desc, &src_desc, &blend_mask, sizeof(D3D11_BLEND_DESC));

	for (i = 0; i < 4; i++) {
		if (blend_factor_merge_mask[i])
			blend_factor[i] = src_blend_factor[i];
	}
	blend_sample_mask = blend_sample_mask & ~blend_sample_mask_merge_mask | src_sample_mask & blend_sample_mask_merge_mask;

	mOrigDevice1->CreateBlendState(&blend_desc, &blend_state);
}

void CustomShader::merge_depth_stencil_states(ID3D11DepthStencilState *src_state, UINT src_stencil_ref, ID3D11Device *mOrigDevice1)
{
	D3D11_DEPTH_STENCIL_DESC src_desc;

	if (depth_stencil_override != 2)
		return;

	if (depth_stencil_state)
		depth_stencil_state->Release();
	depth_stencil_state = NULL;

	if (src_state) {
		src_state->GetDesc(&src_desc);
	} else {
		// There is no state set, so DX will be using defaults. Set the
		// source description to the defaults so the merge will still
		// work as expected:
		src_desc.DepthEnable = TRUE;
		src_desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		src_desc.DepthFunc = D3D11_COMPARISON_LESS;
		src_desc.StencilEnable = FALSE;
		src_desc.StencilReadMask = D3D11_DEFAULT_STENCIL_READ_MASK;
		src_desc.StencilWriteMask = D3D11_DEFAULT_STENCIL_WRITE_MASK;
		src_desc.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
		src_desc.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
		src_desc.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
		src_desc.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
		src_desc.BackFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
		src_desc.BackFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
		src_desc.BackFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
		src_desc.BackFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
	}

	memcpy_masked_merge(&depth_stencil_desc, &src_desc, &depth_stencil_mask, sizeof(D3D11_DEPTH_STENCIL_DESC));
	stencil_ref = stencil_ref & ~stencil_ref_mask | src_stencil_ref & stencil_ref_mask;

	mOrigDevice1->CreateDepthStencilState(&depth_stencil_desc, &depth_stencil_state);
}

void CustomShader::merge_rasterizer_states(ID3D11RasterizerState *src_state, ID3D11Device *mOrigDevice1)
{
	D3D11_RASTERIZER_DESC src_desc;

	if (rs_override != 2)
		return;

	if (rs_state)
		rs_state->Release();
	rs_state = NULL;

	if (src_state) {
		src_state->GetDesc(&src_desc);
	} else {
		// There is no state set, so DX will be using defaults. Set the
		// source description to the defaults so the merge will still
		// work as expected:
		src_desc.FillMode = D3D11_FILL_SOLID;
		src_desc.CullMode = D3D11_CULL_BACK;
		src_desc.FrontCounterClockwise = FALSE;
		src_desc.DepthBias = 0;
		src_desc.SlopeScaledDepthBias = 0.0f;
		src_desc.DepthBiasClamp = 0.0f;
		src_desc.DepthClipEnable = TRUE;
		src_desc.ScissorEnable = FALSE;
		src_desc.MultisampleEnable = FALSE;
		src_desc.AntialiasedLineEnable = FALSE;
	}

	memcpy_masked_merge(&rs_desc, &src_desc, &rs_mask, sizeof(D3D11_RASTERIZER_DESC));

	mOrigDevice1->CreateRasterizerState(&rs_desc, &rs_state);
}

// The index of CustomShader::sampler_slots for the shader type of vs-s0 ... cs-s0
static int sampler_stage(wchar_t shader_type)
{
	switch (shader_type) {
		case L'v': return 0;
		case L'h': return 1;
		case L'd': return 2;
		case L'g': return 3;
		case L'p': return 4;
		case L'c': return 5;
	}
	return -1;
}

static void get_samplers(ID3D11DeviceContext *context, int stage, UINT first, UINT count, ID3D11SamplerState **samplers)
{
	switch (stage) {
		case 0: context->VSGetSamplers(first, count, samplers); break;
		case 1: context->HSGetSamplers(first, count, samplers); break;
		case 2: context->DSGetSamplers(first, count, samplers); break;
		case 3: context->GSGetSamplers(first, count, samplers); break;
		case 4: context->PSGetSamplers(first, count, samplers); break;
		case 5: context->CSGetSamplers(first, count, samplers); break;
	}
}

static void set_samplers(ID3D11DeviceContext *context, int stage, UINT first, UINT count, ID3D11SamplerState *const *samplers)
{
	switch (stage) {
		case 0: context->VSSetSamplers(first, count, samplers); break;
		case 1: context->HSSetSamplers(first, count, samplers); break;
		case 2: context->DSSetSamplers(first, count, samplers); break;
		case 3: context->GSSetSamplers(first, count, samplers); break;
		case 4: context->PSSetSamplers(first, count, samplers); break;
		case 5: context->CSSetSamplers(first, count, samplers); break;
	}
}

static bool is_shim_device(ID3D11Device *device)
{
	return dx12_shim && device == static_cast<ID3D11Device*>(dx12_shim->shim_device);
}

// An if command sits in both the pre and the post list of its parent, and an
// else if nests one level deeper, so without the visited set each level would
// double the walk: a menu with 30 options hung the game while loading.
static void find_sampler_slots(CommandList *command_list, UINT16 slots[6], std::unordered_set<IfCommand*> *visited)
{
	SamplerBindCommand *bind;
	IfCommand *if_command;

	if (!command_list)
		return;

	for (auto &command : command_list->commands) {
		if ((bind = dynamic_cast<SamplerBindCommand*>(command.get()))) {
			slots[sampler_stage(bind->shader_type)] |= 1 << bind->slot;
		} else if ((if_command = dynamic_cast<IfCommand*>(command.get()))) {
			if (!visited->insert(if_command).second)
				continue;
			find_sampler_slots(if_command->true_commands_pre.get(), slots, visited);
			find_sampler_slots(if_command->true_commands_post.get(), slots, visited);
			find_sampler_slots(if_command->false_commands_pre.get(), slots, visited);
			find_sampler_slots(if_command->false_commands_post.get(), slots, visited);
		}
	}
}

void CustomShader::find_sampler_slots()
{
	std::unordered_set<IfCommand*> visited;

	memset(sampler_slots, 0, sizeof(sampler_slots));
	::find_sampler_slots(&command_list, sampler_slots, &visited);
	::find_sampler_slots(&post_command_list, sampler_slots, &visited);
}

// Which sampler slots running the custom shader has to save and restore, false
// if none
static bool sampler_slots_to_save(CustomShader *custom_shader, UINT16 slots[6])
{
	bool any = false;
	int stage;

	memcpy(slots, custom_shader->sampler_slots, sizeof(custom_shader->sampler_slots));

	// What sampler = ... has always done
	if (custom_shader->sampler_override)
		slots[4] = (1 << D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT) - 1;

	for (stage = 0; stage < 6; stage++)
		any |= !!slots[stage];
	return any;
}

// The slots between the lowest and highest of a stage go too, so that each
// stage takes one call
static void sampler_slot_range(UINT16 slots, UINT *first, UINT *count)
{
	unsigned long low, high;

	_BitScanForward(&low, slots);
	_BitScanReverse(&high, slots);
	*first = low;
	*count = high - low + 1;
}

static void save_sampler_slots(ID3D11DeviceContext *context, const UINT16 slots[6],
		ID3D11SamplerState *saved[6][D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT])
{
	UINT first, count;
	int stage;

	for (stage = 0; stage < 6; stage++) {
		if (!slots[stage])
			continue;
		sampler_slot_range(slots[stage], &first, &count);
		get_samplers(context, stage, first, count, saved[stage] + first);
	}
}

static void restore_sampler_slots(ID3D11DeviceContext *context, const UINT16 slots[6],
		ID3D11SamplerState *saved[6][D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT])
{
	UINT first, count, i;
	int stage;

	for (stage = 0; stage < 6; stage++) {
		if (!slots[stage])
			continue;
		sampler_slot_range(slots[stage], &first, &count);
		set_samplers(context, stage, first, count, saved[stage] + first);
		for (i = first; i < first + count; i++) {
			if (saved[stage][i])
				saved[stage][i]->Release();
		}
	}
}

struct saved_shader_inst
{
	ID3D11ClassInstance *instances[256];
	UINT num_instances;

	saved_shader_inst() :
		num_instances(0)
	{}

	~saved_shader_inst()
	{
		UINT i;

		for (i = 0; i < num_instances; i++) {
			if (instances[i])
				instances[i]->Release();
		}
	}
};

static bool is_deterministic_operator(const CommandListOperator *op);

static bool compute_expression(const CommandListEvaluatable *node)
{
	if (auto op = dynamic_cast<const CommandListOperator*>(node))
		return is_deterministic_operator(op) && (!op->lhs || compute_expression(op->lhs.get()))
			&& compute_expression(op->rhs.get());
	auto value = dynamic_cast<const CommandListOperand*>(node);
	return value && (value->type == ParamOverrideType::VALUE || value->type == ParamOverrideType::VARIABLE);
}

std::unique_ptr<Dx12ComputeCache> Dx12ComputeCache::Match(CommandList &list, const ShimShader &shader)
{
	using Type = ResourceCopyTargetType;
	auto plan = std::make_unique<Dx12ComputeCache>();
	if (list.runtime_populated || list.ResolveCommandList() != &list || !ShimAnalyzeElementwiseCompute(shader, plan->rows))
		return nullptr;

	const UINT output = std::countr_zero(shader.uav_used);
	auto uav = [output](const ResourceCopyTarget &target) {
		return target.type == Type::UNORDERED_ACCESS_VIEW && target.shader_type == L'c' && !target.slot_filter
			&& !target.slot_expression && target.slot == output && target.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE;
	};
	bool bound[SHIM_SRV_SLOTS] = {};
	bool finished = false;
	CustomResource *published = nullptr;
	auto input = [&](ResourceCopyOperation *op) {
		const auto &dst = op->dst;
		if (typeid(*op) != typeid(ResourceCopyOperation) || dst.type != Type::SHADER_RESOURCE
		    || dst.shader_type != L'c' || dst.slot_expression || dst.slot_filter || dst.slot >= SHIM_SRV_SLOTS
		    || !shader.srv_buffer[dst.slot] || dst.slot == G->IniParamsReg)
			return false;
		if (op->src.type == Type::EMPTY) {
			finished = true;
			bound[dst.slot] = false;
			return true;
		}
		if (finished || op->options != ResourceCopyOptions::COPY || !op->src.StaticCustomResource()
		    || op->src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
			return false;
		bound[dst.slot] = true;
		plan->copies.push_back({op});
		return true;
	};

	// Only replace the full reset and the dispatches. Keep references, copies
	// out of the final result, parameter assignments and binding changes.
	plan->replay.ini_section = list.ini_section;
	for (const auto &command : list.commands) {
		if (auto draw = dynamic_cast<DrawCommand*>(command.get())) {
			if (draw->type != DrawCommandType::DISPATCH || !plan->reset || finished)
				return nullptr;
			for (unsigned j = 0; j < 3; j++) {
				auto arg = dynamic_cast<CommandListOperand*>(draw->args[j].evaluatable.get());
				if (!arg || arg->type != ParamOverrideType::VALUE || (j && arg->val != 1))
					return nullptr;
			}
			if (!plan->dispatches) {
				for (UINT i = 0; i < SHIM_SRV_SLOTS; i++)
					if (shader.srv_buffer[i] && !bound[i])
						plan->inherited.push_back({ i });
			}
			plan->dispatches++;
			continue;
		}
		if (auto param = dynamic_cast<ParamOverride*>(command.get())) {
			if (!compute_expression(param->expression.evaluatable.get()))
				return nullptr;
			plan->parameters.push_back({ param, plan->dispatches });
		} else if (auto batch = dynamic_cast<ShaderResourceBindBatch*>(command.get())) {
			for (auto &op : batch->operations)
				if (!input(op.get()))
					return nullptr;
		} else if (typeid(*command) == typeid(ResourceCopyOperation)) {
			auto op = static_cast<ResourceCopyOperation*>(command.get());
			if (uav(op->dst)) {
				if (op->src.type == Type::EMPTY) {
					finished = true;
				} else {
					if (plan->reset || !op->src.StaticCustomResource() || op->options != ResourceCopyOptions::COPY
					    || op->src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
						return nullptr;
					plan->reset = op;
					continue;
				}
			} else if (uav(op->src) && op->dst.type == Type::CUSTOM_RESOURCE) {
				auto dst = op->dst.StaticCustomResource();
				if (!plan->reset || !dst || (published && published != dst) || dst->max_copies_per_frame)
					return nullptr;
				published = dst;
				const auto copy_ref = ResourceCopyOptions(ResourceCopyOptions::COPY | ResourceCopyOptions::REFERENCE);
				if (op->options == ResourceCopyOptions::COPY || op->options == copy_ref)
					finished = true;
				else if (op->options != ResourceCopyOptions::REFERENCE)
					return nullptr;
			} else if (!input(op)) {
				return nullptr;
			}
		} else {
			return nullptr;
		}
		plan->replay.commands.push_back(command);
	}
	if (!plan->dispatches || !published || plan->reset->src.StaticCustomResource() == published)
		return nullptr;
	for (const auto &copy : plan->copies)
		if (copy.operation->src.StaticCustomResource() == published)
			return nullptr;

	// A temporary SRV cleared by the list has no consumer on a cache hit.
	std::erase_if(plan->replay.commands, [&](const auto &command) {
		if (auto batch = dynamic_cast<ShaderResourceBindBatch*>(command.get()))
			return std::all_of(batch->operations.begin(), batch->operations.end(), [&](const auto &op) {
				return op->src.type != Type::EMPTY && !bound[op->dst.slot];
			});
		auto op = dynamic_cast<ResourceCopyOperation*>(command.get());
		return op && op->dst.type == Type::SHADER_RESOURCE && op->src.type != Type::EMPTY && !bound[op->dst.slot];
	});
	plan->previous.resize(plan->rows.size());
	return plan;
}

static ShimBuffer *compute_buffer(ResourceCopyOperation *copy, UINT stride, size_t writes = 0,
		const Dx12ComputeCache::Prefix *prefix = nullptr)
{
	auto input = copy->src.StaticCustomResource();
	if (input->override_type == CustomResourceType::VIDEO || input->is_null || !input->resource || !is_shim_device(input->device)
	    || input->offset || input->stride != stride || ShimResourceOf(input->resource)->dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
		return nullptr;
	auto src = static_cast<ShimBuffer*>(input->resource);
	if (input->buf_size && input->buf_size != src->r.byte_width)
		return nullptr;
	if (!writes && input->file_buffer) {
		auto view = ShimViewOf(input->file_buffer->view.Get());
		return view && view->resource == &src->r && !ShimNotReady(&src->r)
			&& src->mDesc.StructureByteStride == stride ? src : nullptr;
	}
	if (!copy->cached_resource || !copy->cached_view
	    || ShimResourceOf(copy->cached_resource)->dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
		return nullptr;
	auto dst = static_cast<ShimBuffer*>(copy->cached_resource);
	if (dst->mDesc.StructureByteStride != stride)
		return nullptr;
	if (prefix && prefix->dispatches) {
		auto saved = static_cast<ShimBuffer*>(prefix->buffer.Get());
		if (prefix->source != src->id || prefix->source_version != src->r.version || ShimNotReady(&src->r)
		    || Dx12ShimSubmissionDiscarded(saved->copied.fence))
			return nullptr;
		if (dst->HasCopyOf(saved, writes - prefix->dispatches))
			return dst;
	}
	return dst->HasCopyOf(src, writes) ? dst : nullptr;
}

void Dx12ComputeCache::RunAndSavePrefix(CommandList &list, CommandListState *state, UINT count, D3D11_BUFFER_DESC desc)
{
	if (!prefix)
		prefix = std::make_unique<Prefix>();
	auto buffer = static_cast<ShimBuffer*>(prefix->buffer.Get());
	if (!buffer || buffer->mDesc.ByteWidth != desc.ByteWidth) {
		if (FAILED(ShimCreateBuffer(&desc, nullptr, prefix->buffer.ReleaseAndGetAddressOf(), false))) {
			_RunCommandList(&list, state);
			return;
		}
		buffer = static_cast<ShimBuffer*>(prefix->buffer.Get());
	}

	// Replay every binding and assignment: a later dispatch can still use an
	// SRV or parameter set before the split.
	CommandList first, rest;
	first.ini_section = rest.ini_section = prefix->resume.ini_section = list.ini_section;
	prefix->resume.commands.clear();
	UINT seen = 0;
	for (const auto &command : list.commands) {
		if (seen < count) {
			first.commands.push_back(command);
			if (dynamic_cast<DrawCommand*>(command.get())) {
				++seen;
				continue;
			}
			if (command.get() == reset)
				continue;
		} else {
			rest.commands.push_back(command);
		}
		prefix->resume.commands.push_back(command);
	}
	const UINT64 before = state->shim->mRecordedDispatches;
	_RunCommandList(&first, state);
	auto output = compute_buffer(reset, desc.StructureByteStride, count);
	if (output && output->copied.fence == Dx12ShimPendingFence() && state->shim->mRecordedDispatches - before == count
	    && output->mDesc.ByteWidth == desc.ByteWidth && !state->update_params) {
		ShimContext::CopyBuffer(buffer, 0, output, 0, UINT64_MAX);
		if (buffer->HasCopyOf(output)) {
			prefix->source = output->copied.source;
			prefix->source_version = output->copied.source_version;
			prefix->dispatches = count;
			prefix->reused = false;
		}
	}
	_RunCommandList(&rest, state);
}

void Dx12ComputeCache::Run(CommandList &list, CommandListState *state, const ShimShader &shader)
{
	auto *context = state->shim;
	const auto &cs = context->mState->stages[DX12_STAGE_CS];
	const UINT stride = shader.uav_buffer[reset->dst.slot];
	auto output = compute_buffer(reset, stride, dispatches, prefix.get());
	bool hit = output && output->id == output_id && output->r.version == output_version;
	output_id = 0;
	if (ShimShaderOf(cs.shader) != &shader || (!rows.empty() && (G->IniParamsReg >= SHIM_SRV_SLOTS
	    || !state->mHackerDevice->mIniResourceView || cs.srvs[G->IniParamsReg] != state->mHackerDevice->mIniResourceView))) {
		_RunCommandList(&list, state);
		return;
	}

	for (auto &input : inherited) {
		auto view = ShimViewOf(cs.srvs[input.slot]);
		if (!view || view->resource->dimension != D3D11_RESOURCE_DIMENSION_BUFFER || view->resource->foreign
		    || view->resource->game_write_frame || ShimNotReady(view->resource) || !view->resource->resource
		    || view->desc12.srv.Buffer.FirstElement || view->desc12.srv.Buffer.StructureByteStride != shader.srv_buffer[input.slot]
		    || UINT64(view->desc12.srv.Buffer.NumElements) * shader.srv_buffer[input.slot] != view->resource->byte_width) {
			_RunCommandList(&list, state);
			return;
		}
		auto buffer = static_cast<ShimBuffer*>(view->resource11);
		if (buffer->copied.source && Dx12ShimSubmissionDiscarded(buffer->copied.fence)) {
			_RunCommandList(&list, state);
			return;
		}
		hit &= input.id == buffer->id && input.version == buffer->r.version;
		input.id = buffer->id;
		input.version = buffer->r.version;
	}
	UINT unchanged = dispatches;
	for (auto &param : parameters) {
		UINT value = std::bit_cast<UINT>(param.assignment->expression.evaluate(state));
		if (value != param.last)
			unchanged = min(unchanged, param.preceding_dispatches);
		param.last = value;
	}
	for (size_t i = 0; i < rows.size(); i++) {
		if (rows[i] >= G->iniParams.size()) {
			_RunCommandList(&list, state);
			return;
		}
		auto value = G->iniParams[rows[i]];
		// The first dispatch cannot see incoming components overwritten
		// by the list. Their expressions are compared separately above.
		for (auto &param : parameters)
			if (!param.preceding_dispatches && param.assignment->param_idx == rows[i])
				value.*param.assignment->param_component = 0;
		hit &= !memcmp(&value, &previous[i], sizeof(value));
		previous[i] = value;
	}
	auto inputs_valid = [&](bool record) {
		for (auto &copy : copies) {
			auto buffer = compute_buffer(copy.operation, shader.srv_buffer[copy.operation->dst.slot]);
			if (!buffer)
				return false;
			if (record) {
				copy.id = buffer->id;
				copy.version = buffer->r.version;
			} else if (copy.id != buffer->id || copy.version != buffer->r.version)
				return false;
		}
		return true;
	};
	hit = hit && inputs_valid(false);
	auto bind_output = [&] {
		auto *view = static_cast<ID3D11UnorderedAccessView*>(reset->cached_view);
		context->SetComputeUavs(reset->dst.slot, 1, &view);
	};
	if (hit && unchanged == dispatches) {
		bind_output();
		_RunCommandList(&replay, state);
		CommandListFlushState(state);
	} else {
		const UINT64 before = context->mRecordedDispatches;
		UINT skipped = 0;
		// The profiler retains command list addresses until the end of its collection interval.
		UINT candidate = hit && state->present && !profiling_command_lists() ? unchanged : 0;
		if (prefix && prefix->dispatches && candidate >= prefix->dispatches) {
			auto saved = static_cast<ShimBuffer*>(prefix->buffer.Get());
			ShimContext::CopyBuffer(output, 0, saved, 0, UINT64_MAX);
			if (output->HasCopyOf(saved)) {
				bind_output();
				skipped = prefix->dispatches;
				prefix->reused = true;
				_RunCommandList(&prefix->resume, state);
			}
		}
		if (!skipped) {
			if (prefix) {
				// After an unused snapshot, wait for two changes sharing a stable prefix.
				const UINT previous = std::exchange(prefix->previous_candidate, candidate);
				if (!prefix->reused)
					candidate = min(candidate, previous);
				prefix->dispatches = 0;
			}
			if (candidate)
				RunAndSavePrefix(list, state, candidate, output->mDesc);
			else
				_RunCommandList(&list, state);
		}
		if (context->mRecordedDispatches - before != dispatches - skipped || state->update_params)
			return;
		output = compute_buffer(reset, stride, dispatches, prefix.get());
		if (!output || output->copied.fence != Dx12ShimPendingFence() || !inputs_valid(true))
			return;
	}
	output_id = output->id;
	output_version = output->r.version;
}

static void run_shader_lists(CustomShader *shader, CommandListState *state)
{
	const bool saved_post = state->post;
	state->post = false;
	if (shader->compute_cache && state->shim && (state->present || Dx12InSkinDispatch())
	    && state->recursion <= MAX_COMMAND_LIST_RECURSION && state->input_layout_overrides.empty()
	    && !(state->call_info && state->call_info->hunting_skip))
		shader->compute_cache->Run(shader->command_list, state, *ShimShaderOf(shader->cs));
	else
		_RunCommandList(&shader->command_list, state);
	state->post = true;
	_RunCommandList(&shader->post_command_list, state);
	state->post = saved_post;
}

static bool save_shader_outputs(const CustomShader &shader, ShimContext *shim)
{
	if (!shim || shader.shim_restore >= ShimShaderRestore::OUTPUTS)
		return true;
	const auto &bound = *shim->mState;
	if (shader.shim_restore == ShimShaderRestore::COMPUTE_UAV) {
		// A compute UAV can displace an overlapping graphics output.
		return bound.dsv || bound.om_uav_mask
			|| std::ranges::any_of(bound.rtvs, [](auto *view) { return view != nullptr; });
	}
	// The legacy OM restore clears UAVs beyond its eight saved slots.
	return (bound.om_uav_mask >> D3D11_PS_CS_UAV_REGISTER_COUNT) != 0;
}

static void run_compute_shader(CustomShader &shader, CommandListState *state, const CommandProgram *direct = nullptr)
{
	auto &slots = state->mHackerContext->mCustomShaderSrvSlots[5];
	const auto *saved_slots = std::exchange(slots, shader.buffer_srv_slots[5]);
	if (direct) {
		const bool post = std::exchange(state->post, false);
		++state->recursion;
		direct->execute(state, ShimShaderOf(shader.cs));
		--state->recursion;
		state->post = post;
	} else {
		Microsoft::WRL::ComPtr<ID3D11DeviceChild> previous;
		state->shim->GetShader(DX12_STAGE_CS, &previous, nullptr);
		state->shim->SetShader(DX12_STAGE_CS, shader.cs);
		run_shader_lists(&shader, state);
		state->shim->SetShader(DX12_STAGE_CS, previous.Get());
	}
	slots = saved_slots;
	invalidate_resolved_resources(state);
}

void RunCustomShaderCommand::run(CommandListState *state)
{
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_CUSTOM_SHADER);
	ID3D11Device *mOrigDevice1 = state->mOrigDevice1;
	ID3D11DeviceContext *mOrigContext1 = state->mOrigContext1;
	ID3D11VertexShader *saved_vs = NULL;
	ID3D11HullShader *saved_hs = NULL;
	ID3D11DomainShader *saved_ds = NULL;
	ID3D11GeometryShader *saved_gs = NULL;
	ID3D11PixelShader *saved_ps = NULL;
	ID3D11ComputeShader *saved_cs = NULL;
	ID3D11BlendState *saved_blend = NULL;
	ID3D11DepthStencilState *saved_depth_stencil = NULL;
	ID3D11RasterizerState *saved_rs = NULL;
	UINT num_viewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	D3D11_VIEWPORT saved_viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
	FLOAT saved_blend_factor[4];
	UINT saved_sample_mask;
	UINT saved_stencil_ref;
	struct OMState om_state;
	D3D11_PRIMITIVE_TOPOLOGY saved_topology;
	UINT16 sampler_slots[6];
	ID3D11SamplerState *saved_samplers[6][D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT];
	bool save_samplers;

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	if (custom_shader->max_executions_per_frame) {
		const unsigned frame_no = limit_frame(state);
		if (custom_shader->frame_no != frame_no) {
			custom_shader->frame_no = frame_no;
			custom_shader->executions_this_frame = 1;
		} else if (custom_shader->executions_this_frame++ >= custom_shader->max_executions_per_frame) {
			COMMAND_LIST_LOG(state, "  max_executions_per_frame exceeded\n");
			Profiling::max_executions_per_frame_exceeded++;
			return;
		}
	}

	custom_shader->substantiate(mOrigDevice1);
	const bool save_viewports = !state->shim || custom_shader->shim_restore == ShimShaderRestore::OUTPUTS_AND_VIEWPORTS;
	const bool save_outputs = save_shader_outputs(*custom_shader, state->shim);
	if (!save_outputs && custom_shader->compute_only) {
		run_compute_shader(*custom_shader, state);
		return;
	}
	save_samplers = sampler_slots_to_save(custom_shader, sampler_slots);

	saved_shader_inst vs_inst, hs_inst, ds_inst, gs_inst, ps_inst, cs_inst;

	const UINT64 *saved_srv_slots[6];
	const bool overrides[6] = {
		custom_shader->vs_override, custom_shader->hs_override, custom_shader->ds_override,
		custom_shader->gs_override, custom_shader->ps_override, custom_shader->cs_override,
	};
	for (int i = 0; i < 6; i++) {
		saved_srv_slots[i] = state->mHackerContext->mCustomShaderSrvSlots[i];
		if (overrides[i])
			state->mHackerContext->mCustomShaderSrvSlots[i] = custom_shader->buffer_srv_slots[i];
	}

	// Assign custom shaders first before running the command lists, and
	// restore them last. This is so that if someone was injecting a
	// sequence of pixel shaders that all shared a common vertex shader
	// we can avoid having to repeatedly save & restore the vertex shader
	// by calling the next shader in sequence from the command list after
	// the draw call.

	if (custom_shader->vs_override) {
		mOrigContext1->VSGetShader(&saved_vs, vs_inst.instances, &vs_inst.num_instances);
		mOrigContext1->VSSetShader(custom_shader->vs, NULL, 0);
	}
	if (custom_shader->hs_override) {
		mOrigContext1->HSGetShader(&saved_hs, hs_inst.instances, &hs_inst.num_instances);
		mOrigContext1->HSSetShader(custom_shader->hs, NULL, 0);
	}
	if (custom_shader->ds_override) {
		mOrigContext1->DSGetShader(&saved_ds, ds_inst.instances, &ds_inst.num_instances);
		mOrigContext1->DSSetShader(custom_shader->ds, NULL, 0);
	}
	if (custom_shader->gs_override) {
		mOrigContext1->GSGetShader(&saved_gs, gs_inst.instances, &gs_inst.num_instances);
		mOrigContext1->GSSetShader(custom_shader->gs, NULL, 0);
	}
	if (custom_shader->ps_override) {
		mOrigContext1->PSGetShader(&saved_ps, ps_inst.instances, &ps_inst.num_instances);
		mOrigContext1->PSSetShader(custom_shader->ps, NULL, 0);
	}
	if (custom_shader->cs_override) {
		mOrigContext1->CSGetShader(&saved_cs, cs_inst.instances, &cs_inst.num_instances);
		mOrigContext1->CSSetShader(custom_shader->cs, NULL, 0);
	}
	if (custom_shader->blend_override) {
		mOrigContext1->OMGetBlendState(&saved_blend, saved_blend_factor, &saved_sample_mask);
		custom_shader->merge_blend_states(saved_blend, saved_blend_factor, saved_sample_mask, mOrigDevice1);
		if (custom_shader->blend_override == 2 && custom_shader->blend_state && is_shim_device(mOrigDevice1)) {
			auto *merged = static_cast<ShimBlendState*>(custom_shader->blend_state);
			auto *outer = static_cast<ShimBlendState*>(saved_blend);
			if (outer)
				memcpy_masked_merge(&merged->mInherit, &outer->mInherit, &custom_shader->blend_mask, sizeof(merged->mInherit));
			else
				merged->mInherit = custom_shader->blend_mask;
			for (UINT i = 0; i < 4; ++i)
				if (custom_shader->blend_factor_merge_mask[i] && (!outer || (outer->mInheritFactors & (1u << i))))
					merged->mInheritFactors |= 1u << i;
			merged->mInheritSamples = custom_shader->blend_sample_mask_merge_mask && (!outer || outer->mInheritSamples);
		}
		mOrigContext1->OMSetBlendState(custom_shader->blend_state, custom_shader->blend_factor, custom_shader->blend_sample_mask);
	}
	if (custom_shader->depth_stencil_override) {
		mOrigContext1->OMGetDepthStencilState(&saved_depth_stencil, &saved_stencil_ref);
		custom_shader->merge_depth_stencil_states(saved_depth_stencil, saved_stencil_ref, mOrigDevice1);
		if (custom_shader->depth_stencil_override == 2 && custom_shader->depth_stencil_state && is_shim_device(mOrigDevice1)) {
			auto *merged = static_cast<ShimDepthStencilState*>(custom_shader->depth_stencil_state);
			auto *outer = static_cast<ShimDepthStencilState*>(saved_depth_stencil);
			if (!outer)
				merged->mInherit = custom_shader->depth_stencil_mask;
			else if (outer->mInherit)
				memcpy_masked_merge(&merged->mInherit.emplace(), &*outer->mInherit,
					&custom_shader->depth_stencil_mask, sizeof(custom_shader->depth_stencil_mask));
			merged->mInheritRef = custom_shader->stencil_ref_mask && (!outer || outer->mInheritRef);
		}
		mOrigContext1->OMSetDepthStencilState(custom_shader->depth_stencil_state, custom_shader->stencil_ref);
	}
	if (custom_shader->rs_override) {
		mOrigContext1->RSGetState(&saved_rs);
		custom_shader->merge_rasterizer_states(saved_rs, mOrigDevice1);
		mOrigContext1->RSSetState(custom_shader->rs_state);
	}
	if (custom_shader->topology != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED) {
		mOrigContext1->IAGetPrimitiveTopology(&saved_topology);
		mOrigContext1->IASetPrimitiveTopology(custom_shader->topology);
	}
	if (save_samplers)
		save_sampler_slots(mOrigContext1, sampler_slots, saved_samplers);
	// A ps-s0 = ... of the command list comes after this and so wins
	if (custom_shader->sampler_override)
		mOrigContext1->PSSetSamplers(0, 1, &custom_shader->sampler_state);
	if (save_viewports)
		mOrigContext1->RSGetViewports(&num_viewports, saved_viewports);
	// The D3D12 fallback uses the shim context without enabling direct shim commands.
	auto *vk_state = save_outputs && VkInDrawScope() && dx12_shim && mOrigContext1 == dx12_shim->shim_context
		? dx12_shim->shim_context->mState : nullptr;
	std::optional<UINT> inherited_rtv_limit;
	if (save_outputs) {
		if (vk_state && !vk_state->targets_set) {
			// OMGetRenderTargets exposes Vulkan framebuffer metadata. Rebinding it
			// would turn the next offscreen draw into a draw on the game's targets.
			inherited_rtv_limit = vk_state->game_rtv_limit;
			om_state = {};
			om_state.NumUAVs = ARRAYSIZE(om_state.uavs);
			mOrigContext1->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, om_state.NumUAVs, om_state.uavs);
		} else {
			save_om_state(mOrigContext1, &om_state);
		}
	}

	// Run the command lists. This should generally include a draw or
	// dispatch call, or call out to another command list which does.
	// The reason for having a post command list is so that people can
	// write 'ps-t100 = ResourceFoo; post ps-t100 = null' and have it work.
	run_shader_lists(custom_shader, state);

	for (int i = 0; i < 6; i++)
		state->mHackerContext->mCustomShaderSrvSlots[i] = saved_srv_slots[i];

	// Finally restore the original shaders
	if (custom_shader->vs_override)
		mOrigContext1->VSSetShader(saved_vs, vs_inst.instances, vs_inst.num_instances);
	if (custom_shader->hs_override)
		mOrigContext1->HSSetShader(saved_hs, hs_inst.instances, hs_inst.num_instances);
	if (custom_shader->ds_override)
		mOrigContext1->DSSetShader(saved_ds, ds_inst.instances, ds_inst.num_instances);
	if (custom_shader->gs_override)
		mOrigContext1->GSSetShader(saved_gs, gs_inst.instances, gs_inst.num_instances);
	if (custom_shader->ps_override)
		mOrigContext1->PSSetShader(saved_ps, ps_inst.instances, ps_inst.num_instances);
	if (custom_shader->cs_override)
		mOrigContext1->CSSetShader(saved_cs, cs_inst.instances, cs_inst.num_instances);
	if (custom_shader->blend_override)
		mOrigContext1->OMSetBlendState(saved_blend, saved_blend_factor, saved_sample_mask);
	if (custom_shader->depth_stencil_override)
		mOrigContext1->OMSetDepthStencilState(saved_depth_stencil, saved_stencil_ref);
	if (custom_shader->rs_override)
		mOrigContext1->RSSetState(saved_rs);
	if (custom_shader->topology != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED)
		mOrigContext1->IASetPrimitiveTopology(saved_topology);
	if (save_samplers)
		restore_sampler_slots(mOrigContext1, sampler_slots, saved_samplers);

	if (save_viewports)
		mOrigContext1->RSSetViewports(num_viewports, saved_viewports);
	if (save_outputs) {
		// Rebinding the outputs unbinds any t slot that views them, so a pending write has to land first:
		flush_slot_cache(state);
		restore_om_state(mOrigContext1, &om_state);
		if (inherited_rtv_limit) {
			vk_state->targets_set = false;
			vk_state->game_rtv_limit = *inherited_rtv_limit;
		}
		state->mHackerContext->ForgetDrawOutputViews();
		if (state->slot_cache)
			state->slot_cache->OnOutputsChanged();
	}
	invalidate_resolved_resources(state);

	if (saved_vs)
		saved_vs->Release();
	if (saved_hs)
		saved_hs->Release();
	if (saved_ds)
		saved_ds->Release();
	if (saved_gs)
		saved_gs->Release();
	if (saved_ps)
		saved_ps->Release();
	if (saved_cs)
		saved_cs->Release();
	if (saved_blend)
		saved_blend->Release();
	if (saved_depth_stencil)
		saved_depth_stencil->Release();
	if (saved_rs)
		saved_rs->Release();
}

bool RunCustomShaderCommand::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	return (custom_shader->command_list.noop() && custom_shader->post_command_list.noop());
}

void SamplerBindCommand::run(CommandListState *state)
{
	ID3D11SamplerState *sampler = NULL;

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	if (is_shim_device(state->mOrigDevice1) && !Dx12ScopeCanBindSampler(shader_type, slot)) {
		Dx12SamplerBindingIgnored(ini_line.c_str());
		return;
	}

	if (resource) {
		sampler = resource->sampler->Get(state->mOrigDevice1, resource->name);
		if (!sampler)
			return;
	}

	set_samplers(state->mOrigContext1, sampler_stage(shader_type), slot, 1, &sampler);
}

#pragma endregion CustomShader


#pragma region CommandListRuntimePart2

void RunExplicitCommandList::run(CommandListState *state)
{
	bool saved_post;

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	if (run_pre_and_post_together) {
		saved_post = state->post;
		state->post = false;
		_RunCommandList(&command_list_section->command_list, state);
		state->post = true;
		_RunCommandList(&command_list_section->post_command_list, state);
		state->post = saved_post;
	} else if (state->post)
		_RunCommandList(&command_list_section->post_command_list, state);
	else
		_RunCommandList(&command_list_section->command_list, state);
}

bool RunExplicitCommandList::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	if (run_pre_and_post_together)
		return (command_list_section->command_list.noop() 
			&& command_list_section->post_command_list.noop());

	if (post)
		return command_list_section->post_command_list.noop();
	return command_list_section->command_list.noop();
}

void CommandList::AppendLink(const std::shared_ptr<RunLinkedCommandList> &entry)
{
	// ShaderRegex also links new pipelines after the INI optimiser has run.
	if (entry->source != RunLinkedCommandList::Source::FingerprintOverride && !commands.empty()) {
		auto position = commands.end();
		while (position != commands.begin()) {
			auto *link = dynamic_cast<RunLinkedCommandList *>(std::prev(position)->get());
			if (!link || link->source != RunLinkedCommandList::Source::FingerprintOverride)
				break;
			--position;
		}
		commands.insert(position, entry);
	} else
		commands.push_back(entry);
	if (commands.size() == 1 && !entry->scoped() && !entry->link->runtime_populated &&
			!entry->link->material_scope() && entry->link->post == post)
		program = entry->link->program;
	else if (program || entry->link->program)
		Compile();
}

void RunLinkedCommandList::run(CommandListState *state)
{
	if (!companions.empty()) {
		UINT64 hashes[5];
		state->mHackerContext->GetShaderHashes(hashes);
		for (auto &companion : companions) {
			auto hash = hashes[companion.stage];
			if (!hash || !ShaderRecords::Matches(hash, companion.selector))
				return;
		}
	}
	auto *previous = state->binding_scope;
	if (!mappings.empty())
		state->binding_scope = this;
	_RunCommandList(link, state, false);
	state->binding_scope = previous;
}

bool RunLinkedCommandList::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	return link->noop();
}

static void ProcessParamRTSize(CommandListState *state)
{
	D3D11_RENDER_TARGET_VIEW_DESC view_desc;
	D3D11_TEXTURE2D_DESC res_desc;
	ID3D11RenderTargetView *view = NULL;
	ID3D11Resource *res = NULL;
	ID3D11Texture2D *tex = NULL;

	if (state->rt_width != -1)
		return;

	state->mOrigContext1->OMGetRenderTargets(1, &view, NULL);
	if (!view)
		return;

	view->GetDesc(&view_desc);

	if (view_desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D &&
	    view_desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2DMS)
		goto out_release_view;

	view->GetResource(&res);
	if (!res)
		goto out_release_view;

	tex = (ID3D11Texture2D *)res;
	tex->GetDesc(&res_desc);

	state->rt_width = (float)res_desc.Width;
	state->rt_height = (float)res_desc.Height;

	tex->Release();
out_release_view:
	view->Release();
}

static void UpdateScissorInfo(CommandListState *state)
{
	UINT num = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;

	if (state->scissor_valid)
		return;

	state->mOrigContext1->RSGetScissorRects(&num, state->scissor_rects);

	state->scissor_valid = true;
}

static bool find_native_output_filter_overrides(ResourceCopyTarget &target, CommandListState *state,
		TextureOverrideMatches *matches);

static float matches_filter_index(std::span<TextureOverride *const> matches);

float CommandListOperand::process_texture_filter(CommandListState *state)
{
	// A skinning dispatch has no GPU binding for the draw's UV stream.
	// Keep its observed identity out of resource copies and command execution.
	const auto mode = texture_filter_target.evaluation_mode;
	if (texture_filter_target.type == ResourceCopyTargetType::VERTEX_BUFFER && state->texture_override &&
		dx12_shim && state->mOrigContext1 == dx12_shim->shim_context && Dx12InSkinDispatch() &&
		(mode == ResourceCopyTargetEvaluationMode::RESOURCE || mode == ResourceCopyTargetEvaluationMode::RESOURCE_SIZE ||
		 mode == ResourceCopyTargetEvaluationMode::RESOURCE_STRIDE) && texture_filter_target.ResolveSlot(state) == 1) {
		if (const auto *uv = Dx12SkinTexcoord(state->texture_override)) {
			if (mode == ResourceCopyTargetEvaluationMode::RESOURCE_SIZE)
				return float(uv->bytes);
			if (mode == ResourceCopyTargetEvaluationMode::RESOURCE_STRIDE)
				return float(uv->stride);
			TextureOverrideMatches matches;
			find_texture_override_for_hash(uv->hash, &matches, state->call_info);
			return matches_filter_index(matches);
		}
	}
	switch (texture_filter_target.evaluation_mode)
	{
		case ResourceCopyTargetEvaluationMode::RESOURCE:
		{
			// An empty check does not distinguish an unbound slot (-0) from a bound miss (+0).
			if (state->call_info && !state->pixel_slots && !state->binding_scope && !G->track_region_hashes && !G->analyse_frame
					&& is_static_pipeline_slot(texture_filter_target) && !(state->shim && Dx12InSkinDispatch())) {
				const auto *result = state->mHackerContext->FindCheckTextureOverrideResult(TextureCheckSlot(texture_filter_target), state->call_info);
				if (result && result->count)
					return matches_filter_index({result->matches, result->count});
			}
			TextureOverrideMatches matches;
			bool resource_found;

			const auto type = texture_filter_target.type;
			if (type == ResourceCopyTargetType::SHADER_RESOURCE && texture_filter_target.shader_type == L'p'
			    && dx12_shim && state->mOrigContext1 == dx12_shim->shim_context && !VkInDrawScope()) {
				ID3D11Resource *resource = dx12_shim->shim_context->BorrowDx12PixelResource(texture_filter_target.ResolveSlot(state));
				resource_found = !!resource;
				if (resource)
					texture_filter_target.MatchTextureOverrides(state, ResourceCopyInfo(resource, nullptr), &matches);
			} else if ((type == ResourceCopyTargetType::RENDER_TARGET || type == ResourceCopyTargetType::DEPTH_STENCIL_TARGET)
					&& !(dx12_shim && state->mOrigContext1 == dx12_shim->shim_context) && !VkInDrawScope())
				resource_found = find_native_output_filter_overrides(texture_filter_target, state, &matches);
			else
				return texture_filter_target.TextureFilterIndex(state);

			// If there is no resource bound we want to return a special value that
			// is distinct from simply not finding a texture override section. For
			// backwards compatibility we use negative zero -0.0, because any
			// existing fixes that test for zero/non-zero to check if a matching
			// [TextureOverride] is present would expect an unbound texture to
			// never have a hash and therefore be equal to 0, and -0.0 *is* equal
			// to +0, so these will continue to work. To explicitly test for an
			// unassigned resource, use this HLSL to reinterpret the values as
			// integers and check the sign bit:
			//
			// if (asint(IniParams[0].x) == asint(-0.0)) { ... }
			//
			if (!resource_found)
				return -0.0f;

			return matches_filter_index(matches);
		}

		case ResourceCopyTargetEvaluationMode::VARIABLE:
			return texture_filter_target.GetPoolVariable(state, false)->fval;

		case ResourceCopyTargetEvaluationMode::RESOURCE_IDENTITY:
			return texture_filter_target.GetResourceId(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_STRIDE:
			return texture_filter_target.GetResourceStride(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_FORMAT:
			return texture_filter_target.GetResourceFormat(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_WIDTH:
			return texture_filter_target.GetResourceWidth(state);
		case ResourceCopyTargetEvaluationMode::RESOURCE_HEIGHT:
			return texture_filter_target.GetResourceHeight(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_ARRAY:
			return texture_filter_target.GetResourceArray(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_MIPS:
			return texture_filter_target.GetResourceMips(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_FINGERPRINT_DISTANCE:
		case ResourceCopyTargetEvaluationMode::RESOURCE_HAMMING_DISTANCE:
			return texture_filter_target.GetResourceTextureDistance(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_BIND_FLAGS:
			return (float)texture_filter_target.GetResourceBindFlags(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_SIZE:
			return texture_filter_target.GetResourceSize(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_OFFSET:
			return texture_filter_target.GetResourceOffset(state);
			
		case ResourceCopyTargetEvaluationMode::RESOURCE_REGION_HASH:
			return texture_filter_target.GetResourceRegionHash(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_SPATIAL_HASH:
			return texture_filter_target.GetResourceSpatialHash(state);

		case ResourceCopyTargetEvaluationMode::RESOURCE_UINT:
			return texture_filter_target.GetResourceConstant(state, false);

		case ResourceCopyTargetEvaluationMode::RESOURCE_FLOAT:
			return texture_filter_target.GetResourceConstant(state, true);
			
		case ResourceCopyTargetEvaluationMode::RESOURCE_SOURCE_STRIDE:
		{
			CustomResource* custom_resource = texture_filter_target.GetCustomResource(state);
			if (custom_resource != nullptr) {
				auto video_lock = custom_resource->LockVideo();
				return (float)custom_resource->source_stride;
			}
			// Return -1 for ResourceCopyTarget with non-custom resource
			return -1.0f;
		}

		case ResourceCopyTargetEvaluationMode::POOL_INDEX:
		{
			CustomResource* custom_resource = texture_filter_target.GetCustomResource(state);
			if (custom_resource != nullptr)
				// Return X for ResourceCopyTarget with custom resource from pool
				//   * X in range [0, texture_filter_target.custom_resource_pool->resources.size() - 1]
				// Return -1 for ResourceCopyTarget with pool template resource
				// Return -2 for ResourceCopyTarget with regular custom resource
				return (float)custom_resource->pool_index;
			else
				// Return -3 for ResourceCopyTarget with non-custom resource
				return -3.0f;
		}

		case ResourceCopyTargetEvaluationMode::POOL_LAST_FRAME:
			return texture_filter_target.GetPoolElementLastFrame(state);

		case ResourceCopyTargetEvaluationMode::POOL_IDENTITY:
			return texture_filter_target.GetPoolId();

		case ResourceCopyTargetEvaluationMode::POOL_SIZE:
			if (texture_filter_target.custom_resource_pool != nullptr)
				return (float)texture_filter_target.custom_resource_pool->GetPoolSize();
			else
				return -1.0f;

		default:
			return 0.0f;
	}
}

float CommandListOperand::process_shader_filter(CommandListState *state)
{
	if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::MATERIAL_PASS)
		return MaterialPass(shader_target.layout, state);
	if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::MATERIAL_SLOT) {
		const auto &slots = state->mHackerContext->material_slots;
		const auto role = static_cast<uint8_t>(shader_target.member_args[0].constant_value);
		const auto found = std::ranges::find(slots, role, &HackerContext::MaterialSlot::role);
		return found == slots.end() ? -1.f : static_cast<float>(found->slot);
	}
	if (state->material_shader && shader_target.shader_type == L'p' &&
	    shader_target.evaluation_mode != ShaderTargetEvaluationMode::SHADER &&
	    shader_target.evaluation_mode != ShaderTargetEvaluationMode::DCL_SRV_ORIGINAL_FORMAT)
		return evaluate_shader_bindings(state, *state->material_shader);
	if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::DCL_SRV_ORIGINAL_FORMAT) {
		if (shader_target.shader_type != L'p' || !Dx12InDrawScope())
			return -1.0f;
		const float index = shader_target.member_args[0].GetValue(state);
		if (!(index >= 0 && index < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT))
			return -1.0f;
		const UINT slot = UINT(index);
		DXGI_FORMAT format = VkInDrawScope() ? VkScopeOriginalPixelFormat(slot) : Dx12ScopePixelFormat(slot);
		return format != DXGI_FORMAT_UNKNOWN ? (float)format : -1.0f;
	}

	HackerContext *mHackerContext = state->mHackerContext;
	ID3D11DeviceChild *shader = NULL;

	switch (shader_target.shader_type)
	{
		case L'v':
			shader = mHackerContext->mCurrentVertexShaderHandle.Get();
			break;
		case L'h':
			shader = mHackerContext->mCurrentHullShaderHandle.Get();
			break;
		case L'd':
			shader = mHackerContext->mCurrentDomainShaderHandle.Get();
			break;
		case L'g':
			shader = mHackerContext->mCurrentGeometryShaderHandle.Get();
			break;
		case L'p':
			shader = mHackerContext->mCurrentPixelShaderHandle.Get();
			break;
		case L'c':
			shader = mHackerContext->mCurrentComputeShaderHandle.Get();
			break;
		default:
			LogOverlay(LOG_DIRE, "BUG: Unknown shader filter type: \"%C\"\n", shader_target.shader_type);
			break;
	}

	const bool sample_slot = shader_target.evaluation_mode == ShaderTargetEvaluationMode::SAMPLE_BIAS ||
	                         shader_target.evaluation_mode == ShaderTargetEvaluationMode::SAMPLE_BIAS_RUN ||
	                         shader_target.evaluation_mode == ShaderTargetEvaluationMode::SAMPLE_AFTER_DISCARD ||
	                         shader_target.evaluation_mode == ShaderTargetEvaluationMode::SAMPLE_IDENTITY ||
	                         shader_target.evaluation_mode == ShaderTargetEvaluationMode::OUTPUT_SAMPLE ||
	                         shader_target.evaluation_mode == ShaderTargetEvaluationMode::BRANCH_PAIR;
	if (!shader) {
		UINT64 hash = mHackerContext->Dx12CurrentShader(shader_target.shader_type);
		if (!hash)
			return sample_slot ? -1.f : -0.f;  // Negative zero means no shader bound.
		if (shader_target.evaluation_mode != ShaderTargetEvaluationMode::SHADER) {
			const ShaderBindings *declared = mHackerContext->Dx12CurrentShaderBindings(shader_target.shader_type);
			if (declared)
				return evaluate_shader_bindings(state, *declared);
			switch (shader_target.evaluation_mode) {
			case ShaderTargetEvaluationMode::SAMPLE_BIAS:
			case ShaderTargetEvaluationMode::SAMPLE_BIAS_RUN:
			case ShaderTargetEvaluationMode::SAMPLE_AFTER_DISCARD:
			case ShaderTargetEvaluationMode::SAMPLE_IDENTITY:
			case ShaderTargetEvaluationMode::OUTPUT_SAMPLE:
			case ShaderTargetEvaluationMode::BRANCH_PAIR:
			case ShaderTargetEvaluationMode::DCL_CB_FIRST_SLOT:
			case ShaderTargetEvaluationMode::DCL_CB_LAST_SLOT:
			case ShaderTargetEvaluationMode::DCL_SRV_FIRST_SLOT:
			case ShaderTargetEvaluationMode::DCL_SRV_LAST_SLOT:
				// 0 would name a real slot
				return -1.0f;
			default:
				return 0.0f;
			}
		}

		const auto *override = mHackerContext->LookupShaderOverride(hash);
		if (override && override->effective_filter() != FLT_MAX)
			return override->effective_filter();
		if (shader_target.shader_type == L'p') {
			const auto filter = MaterialCallbackFilter();
			if (filter != FLT_MAX)
				return filter;
		}
		return override ? 1.0f : 0.0f;
	}

	if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::SHADER)
	{
		ShaderOverride *shader_override;
		if (!mHackerContext->BoundShaderInfo(shader, &shader_override, nullptr))
			return 0.0;
		if (!shader_override)
			return 0.0;  // Positive zero means shader bound with no ShaderOverride.

		if (shader_override->effective_filter() != FLT_MAX)
			return shader_override->effective_filter();

		return 1.0;  // Matched ShaderOverride / ShaderRegex, but no filter_index.
	}

	// Existing INIs use a non-negative sample index to select a shim-specific path.
	if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::DCL_SRV_SAMPLED)
		return -1.0f;

	const ShaderBindings *bindings;
	if (!mHackerContext->BoundShaderInfo(shader, nullptr, &bindings) || !bindings)
		return sample_slot ? -1.f : 0.f;

	return evaluate_shader_bindings(state, *bindings);
}

float CommandListOperand::evaluate_shader_bindings(CommandListState *state, const ShaderBindings &bindings)
{
	if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::SAMPLE_COUNT)
		return static_cast<float>(bindings.samples.size());
	if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::DISCARD_COUNT)
		return static_cast<float>(bindings.discard_count);
	const float argument = shader_target.member_args[0].GetValue(state);
	if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::OUTPUT_SAMPLE) {
		if (!(argument >= 0 && argument < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT && argument == std::floor(argument)))
			return -1.f;
		const unsigned mask = 1u << static_cast<unsigned>(argument);
		for (size_t i = 0; i < bindings.samples.size(); ++i)
			if (bindings.samples[i].direct_outputs & mask)
				return static_cast<float>(i);
		return -1.f;
	}
	if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::BRANCH_PAIR) {
		const float before = shader_target.member_args[1].GetValue(state);
		if (!(argument >= 0 && argument < 8 && argument == std::floor(argument) &&
		      before >= 0 && before < 8 && before == std::floor(before)) || argument == before)
			return -1.f;
		const unsigned first = 1u << static_cast<unsigned>(argument);
		const unsigned mask = first | (1u << static_cast<unsigned>(before));
		for (size_t i = 1; i < bindings.samples.size(); ++i)
			if ((bindings.samples[i - 1].conditional_outputs & mask) == first &&
			    (bindings.samples[i].conditional_outputs & mask) == first)
				return static_cast<float>(i - 1);
		return -1.f;
	}
	if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::SAMPLE_IDENTITY) {
		if (!(argument >= 0 && argument < bindings.samples.size() && argument == std::floor(argument)))
			return -1.f;
		return static_cast<float>(bindings.samples[static_cast<size_t>(argument)].identity_swizzle);
	}
	if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::SAMPLE_AFTER_DISCARD) {
		if (!(argument >= 0 && argument <= bindings.discard_count && argument == std::floor(argument)))
			return -1.f;
		const auto first = std::ranges::lower_bound(bindings.samples, static_cast<UINT>(argument), {}, &ShaderSample::discards);
		const float index = shader_target.member_args[1].GetValue(state);
		if (!(index >= 0 && index < bindings.samples.end() - first && index == std::floor(index)))
			return -1.f;
		return static_cast<float>(first[static_cast<size_t>(index)].slot);
	}
	if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::SAMPLE_BIAS ||
	    shader_target.evaluation_mode == ShaderTargetEvaluationMode::SAMPLE_BIAS_RUN) {
		const bool consecutive = shader_target.evaluation_mode == ShaderTargetEvaluationMode::SAMPLE_BIAS_RUN;
		UINT position = 0, previous = UINT_MAX;
		for (const auto &sample : bindings.samples) {
			if (!sample.biased)
				continue;
			if (consecutive && previous != sample.slot)
				position = 1;
			if (argument == position)
				return static_cast<float>(sample.slot);
			++position;
			previous = sample.slot;
		}
		return -1.f;
	}

	const UINT slot_id = static_cast<UINT>(argument);
	// Negative one means there is no such: the shader samples fewer textures.
	if (shader_target.evaluation_mode == ShaderTargetEvaluationMode::DCL_SRV_SAMPLED)
		return slot_id < bindings.sampled.size() ? (float)bindings.sampled[slot_id] : -1.0f;
	if (slot_id >= bindings.resources.size() ||
		((shader_target.evaluation_mode == ShaderTargetEvaluationMode::DCL_CB_TYPE ||
		  shader_target.evaluation_mode == ShaderTargetEvaluationMode::DCL_CB_SIZE) && slot_id >= bindings.constant_buffers.size()))
		return -1.0;

	switch (shader_target.evaluation_mode)
	{
	case ShaderTargetEvaluationMode::DCL_SRV_SET:
		return (float)bindings.resources[slot_id].set;
	case ShaderTargetEvaluationMode::DCL_CB_TYPE:
	{
		const ShaderConstantBuffer& cb = bindings.constant_buffers[slot_id];

		return (float)cb.type;
	}
	case ShaderTargetEvaluationMode::DCL_CB_SIZE:
	{
		const ShaderConstantBuffer& cb = bindings.constant_buffers[slot_id];

		if (!cb.size)
			return -1.0;  // Negative one means CB is not declared for this slot.

		return (float)cb.size;
	}
	case ShaderTargetEvaluationMode::DCL_SRV_TYPE:
	{
		const ShaderResource& t = bindings.resources[slot_id];

		return (float)t.type;
	}
	case ShaderTargetEvaluationMode::DCL_SRV_STRIDE:
	{
		const ShaderResource& t = bindings.resources[slot_id];

		if (t.type == ShaderResourceType::NONE)
			return -1.0;  // Negative one means SRV is not declared for this slot.

		return (float)t.stride;
	}
	case ShaderTargetEvaluationMode::DCL_SRV_DIMENSION:
	{
		const ShaderResource& t = bindings.resources[slot_id];

		if (t.type == ShaderResourceType::NONE)
			return -1.0;  // Negative one means SRV is not declared for this slot.

		return (float)t.dimension;
	}
	case ShaderTargetEvaluationMode::DCL_CB_SLOT_COUNT:
	{
		return (float)bindings.constant_buffer_slots.count;
	}
	case ShaderTargetEvaluationMode::DCL_CB_FIRST_SLOT:
	{
		const auto& range = bindings.constant_buffer_slots;
		return range.count ? (float)range.first : -1.0f;
	}
	case ShaderTargetEvaluationMode::DCL_CB_LAST_SLOT:
	{
		const auto& range = bindings.constant_buffer_slots;
		return range.count ? (float)range.last : -1.0f;
	}
	case ShaderTargetEvaluationMode::DCL_TARGET_COUNT:
		return (float)bindings.target_count;
	case ShaderTargetEvaluationMode::DCL_SRV_SLOT_COUNT:
	{
		return (float)bindings.resource_slots.count;
	}
	case ShaderTargetEvaluationMode::DCL_SRV_FIRST_SLOT:
	{
		const auto& range = bindings.resource_slots;
		return range.count ? (float)range.first : -1.0f;
	}
	case ShaderTargetEvaluationMode::DCL_SRV_LAST_SLOT:
	{
		const auto& range = bindings.resource_slots;
		return range.count ? (float)range.last : -1.0f;
	}
	}
	
	return 0.0;
}

float CommandListOperand::process_resource_filter(CommandListState* state)
{
	const ResourceFilter* resource_filter = filter_target.GetFilter();

	if (!resource_filter)
		return 0.0f;

	switch (filter_target.evaluation_mode)
	{
	case ResourceFilterTargetEvaluationMode::FILTER_IDENTITY:
		return filter_target.GetFilterId(state);

	case ResourceFilterTargetEvaluationMode::FORMAT:
		return (float)resource_filter->match_format;

	case ResourceFilterTargetEvaluationMode::CONFIDENCE:
		return (float)resource_filter->match_confidence;
	}

	return 0.0f;
}

void CommandList::clear()
{
	program.reset();
	material_conditions.clear();
	material_peer = nullptr;
	commands.clear();
	static_vars.clear();
}

bool CommandList::SetSourceCommandList(CommandList* src)
{
	if (src == source_command_list)
		return true;

	if (!src)
	{
		source_command_list = nullptr;
		return true;
	}

	CommandList* root = src->ResolveCommandList();

	// Prevent self-reference.
	if (root == this) {
		LogOverlayW(LOG_NOTICE, L"Ignoring cyclic command list reference `%ls` <=> `%ls`\n",
			ini_section.c_str(), src->ini_section.c_str());
		return false;
	}

	source_command_list = root;
	return true;
}

CommandList* CommandList::ResolveCommandList()
{
	return source_command_list ? source_command_list->ResolveCommandList() : this;
}

bool CommandList::noop()
{
	CommandList* resolved = ResolveCommandList();

	if (resolved->runtime_populated)
		return false;

	return resolved->commands.empty();
}

CommandListState::CommandListState() :
	mHackerDevice(NULL),
	mHackerContext(NULL),
	mOrigDevice1(NULL),
	mOrigContext1(NULL),
	slot_cache(nullptr),
	rt_width(-1),
	rt_height(-1),
	call_info(NULL),
	this_target(NULL),
	resource(NULL),
	view(NULL),
	post(false),
	update_params(false),
	cursor_mask_tex(NULL),
	cursor_mask_view(NULL),
	cursor_color_tex(NULL),
	cursor_color_view(NULL),
	resolved_resources(NULL),
	resolved_count(0),
	resolved_capacity(0),
	recursion(0),
	extra_indent(0),
	aborted(false),
	scissor_valid(false)
{
	memset(&cursor_info_ex, 0, sizeof(ICONINFO));
	memset(&window_rect, 0, sizeof(RECT));
}

CommandListState::~CommandListState()
{
	if (cursor_info_ex.hbmMask)
		DeleteObject(cursor_info_ex.hbmMask);
	if (cursor_info_ex.hbmColor)
		DeleteObject(cursor_info_ex.hbmColor);
	if (cursor_mask_view)
		cursor_mask_view->Release();
	if (cursor_mask_tex)
		cursor_mask_tex->Release();
	if (cursor_color_view)
		cursor_color_view->Release();
	if (cursor_color_tex)
		cursor_color_tex->Release();
}

#pragma endregion CommandListRuntimePart2


#pragma region WindowCursorHelpers

static void UpdateWindowInfo(CommandListState *state)
{
	if (state->window_rect.right)
		return;

	if (HWND window = CommandListWindow(state))
		CursorUpscalingBypass_GetClientRect(window, &state->window_rect);
	else
		LogDebug("UpdateWindowInfo: No hWnd\n");
}

static void UpdateCursorInfo(CommandListState *state)
{
	if (state->cursor_sampled)
		return;

	// GetCursorInfo can clear cbSize. Keep one sample for all coordinates in this command list.
	state->cursor_sampled = true;
	CursorUpscalingBypass_GetCursorInfo(&state->cursor_info);
	state->cursor_window_coords = state->cursor_info.ptScreenPos;

	if (HWND window = CommandListWindow(state))
		CursorUpscalingBypass_ScreenToClient(window, &state->cursor_window_coords);
	else
		LogDebug("UpdateCursorInfo: No hWnd\n");
}

static void UpdateCursorInfoEx(CommandListState *state)
{
	if (state->cursor_info_ex.hbmMask)
		return;

	UpdateCursorInfo(state);

	GetIconInfo(state->cursor_info.hCursor, &state->cursor_info_ex);
}

// Uses an undocumented Windows API to get info about animated cursors and
// calculate the current frame based on the global tick count
// https://stackoverflow.com/questions/6969801/how-do-i-determine-if-the-current-mouse-cursor-is-animated
static unsigned GetCursorFrame(HCURSOR cursor)
{
	typedef HCURSOR(WINAPI* GET_CURSOR_FRAME_INFO)(HCURSOR, LPCWSTR, DWORD, DWORD*, DWORD*);
	static GET_CURSOR_FRAME_INFO fnGetCursorFrameInfo = NULL;
	HMODULE libUser32 = NULL;
	DWORD period = 6, frames = 1;

	if (!fnGetCursorFrameInfo) {
		libUser32 = LoadLibraryA("user32.dll");
		if (!libUser32)
			return 0;

		fnGetCursorFrameInfo = (GET_CURSOR_FRAME_INFO)GetProcAddress(libUser32, "GetCursorFrameInfo");
		if (!fnGetCursorFrameInfo)
			return 0;
	}

	fnGetCursorFrameInfo(cursor, L"", 0, &period, &frames);

	// Avoid divide by zero if not an animated cursor:
	if (!period || !frames)
		return 0;

	// period is a multiple of 1/60 seconds. We should really use the ms
	// since this cursor was most recently displayed, but the global tick
	// count works well enough and means we have less state to track:
	return (GetTickCount() * 6) / (period * 100) % frames;
}

static void _CreateTextureFromBitmap(HDC dc, BITMAP *bitmap_obj,
		HBITMAP hbitmap, CommandListState *state,
		ID3D11Texture2D **tex, ID3D11ShaderResourceView **view)
{
	D3D11_SHADER_RESOURCE_VIEW_DESC rv_desc;
	BITMAPINFOHEADER bmp_info;
	D3D11_SUBRESOURCE_DATA data;
	D3D11_TEXTURE2D_DESC desc;
	HRESULT hr;

	bmp_info.biSize = sizeof(BITMAPINFOHEADER);
	bmp_info.biWidth = bitmap_obj->bmWidth;
	bmp_info.biHeight = bitmap_obj->bmHeight;
	// Requesting 32bpp here to simplify the conversion process - the
	// R1_UNORM format can't be used for the 1bpp mask because that format
	// has a special purpose, and requesting 8 or 16bpp would require an
	// array of RGBQUADs after the BITMAPINFO structure for the pallette
	// that I don't want to deal with, and there is no DXGI_FORMAT for
	// 24bpp... 32bpp should work for both the mask and palette:
	bmp_info.biBitCount = 32;
	bmp_info.biPlanes = 1;
	bmp_info.biCompression = BI_RGB;
	// Pretty sure these are ignored / output only in GetDIBits:
	bmp_info.biSizeImage = 0;
	bmp_info.biXPelsPerMeter = 0;
	bmp_info.biYPelsPerMeter = 0;
	bmp_info.biClrUsed = 0;
	bmp_info.biClrImportant = 0;

	// This padding came from an example on MSDN, but I can't find
	// the documentation that indicates exactly what it is supposed
	// to be. Since we're using 32bpp, this shouldn't matter anyway:
	data.SysMemPitch = ((bitmap_obj->bmWidth * bmp_info.biBitCount + 31) / 32) * 4;

	data.pSysMem = new char[data.SysMemPitch * bitmap_obj->bmHeight];

	if (!GetDIBits(dc, hbitmap, 0, bmp_info.biHeight,
			(LPVOID)data.pSysMem, (BITMAPINFO*)&bmp_info, DIB_RGB_COLORS)) {
		LogInfo("Software Mouse: GetDIBits() failed\n");
		goto err_free;
	}

	desc.Width = bitmap_obj->bmWidth;
	desc.Height = bitmap_obj->bmHeight;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	// FIXME: Use DXGI_FORMAT_B8G8R8X8_UNORM_SRGB if no alpha channel (there is no API to check)
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
	desc.SampleDesc.Count = 1;
	desc.SampleDesc.Quality = 0;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	desc.CPUAccessFlags = 0;
	desc.MiscFlags = 0;

	LockResourceCreationMode();
	hr = state->mOrigDevice1->CreateTexture2D(&desc, &data, tex);
	UnlockResourceCreationMode();
	if (FAILED(hr)) {
		LogInfo("Software Mouse: CreateTexture2D Failed: 0x%x\n", hr);
		goto err_free;
	}

	rv_desc.Format = desc.Format;
	rv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	rv_desc.Texture2D.MostDetailedMip = 0;
	rv_desc.Texture2D.MipLevels = 1;

	hr = state->mOrigDevice1->CreateShaderResourceView(*tex, &rv_desc, view);
	if (FAILED(hr)) {
		LogInfo("Software Mouse: CreateShaderResourceView Failed: 0x%x\n", hr);
		goto err_release_tex;
	}

	delete [] data.pSysMem;

	return;
err_release_tex:
	(*tex)->Release();
	*tex = NULL;
err_free:
	delete [] data.pSysMem;
}

static void CreateTextureFromBitmap(HDC dc, HBITMAP hbitmap, CommandListState *state,
		ID3D11Texture2D **tex, ID3D11ShaderResourceView **view)
{
	BITMAP bitmap_obj;

	if (!GetObject(hbitmap, sizeof(BITMAP), &bitmap_obj)) {
		LogInfo("Software Mouse: GetObject() failed\n");
		return;
	}

	_CreateTextureFromBitmap(dc, &bitmap_obj, hbitmap, state, tex, view);
}

static void CreateTextureFromAnimatedCursor(
		HDC dc,
		HCURSOR cursor,
		UINT flags,
		HBITMAP static_bitmap,
		CommandListState *state,
		ID3D11Texture2D **tex,
		ID3D11ShaderResourceView **view
		)
{
	BITMAP bitmap_obj;
	HDC dc_mem;
	HBITMAP ani_bitmap;
	unsigned frame;

	if (!GetObject(static_bitmap, sizeof(BITMAP), &bitmap_obj)) {
		LogInfo("Software Mouse: GetObject() failed\n");
		return;
	}

	dc_mem = CreateCompatibleDC(dc);
	if (!dc_mem) {
		LogInfo("Software Mouse: CreateCompatibleDC() failed\n");
		return;
	}

	ani_bitmap = CreateCompatibleBitmap(dc, bitmap_obj.bmWidth, bitmap_obj.bmHeight);
	if (!ani_bitmap) {
		LogInfo("Software Mouse: CreateCompatibleBitmap() failed\n");
		goto out_delete_mem_dc;
	}

	frame = GetCursorFrame(cursor);

	// To get a frame from an animated cursor we have to use DrawIconEx to
	// draw it to another bitmap, then we can create a texture from that
	// bitmap:
	SelectObject(dc_mem, ani_bitmap);
	if (!DrawIconEx(dc_mem, 0, 0, cursor, bitmap_obj.bmWidth, bitmap_obj.bmHeight, frame, NULL, flags)) {
		LogInfo("Software Mouse: DrawIconEx failed\n");
		// Fall back to getting the first frame from the static_bitmap we already have:
		_CreateTextureFromBitmap(dc, &bitmap_obj, static_bitmap, state, tex, view);
		goto out_delete_ani_bitmap;
	}

	_CreateTextureFromBitmap(dc, &bitmap_obj, ani_bitmap, state, tex, view);

out_delete_ani_bitmap:
	DeleteObject(ani_bitmap);
out_delete_mem_dc:
	DeleteDC(dc_mem);
}

static void UpdateCursorResources(CommandListState *state)
{
	HDC dc;
	Profiling::State profiling_state;

	if (state->cursor_mask_tex || state->cursor_color_tex)
		return;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	UpdateCursorInfoEx(state);

	// XXX: Should maybe be the device context for the window?
	dc = GetDC(NULL);
	if (!dc) {
		LogInfo("Software Mouse: GetDC() failed\n");
		return;
	}

	if (state->cursor_info_ex.hbmColor) {
		// Colour cursor, which may or may not be animated, but the
		// animated routine will work either way:
		CreateTextureFromAnimatedCursor(
				dc,
				state->cursor_info.hCursor,
				DI_IMAGE,
				state->cursor_info_ex.hbmColor,
				state,
				&state->cursor_color_tex,
				&state->cursor_color_view);

		if (state->cursor_info_ex.hbmMask) {
			// Since it's a colour cursor the mask bitmap will be
			// the regular height, which will work with the
			// animated routine:
			CreateTextureFromAnimatedCursor(
					dc,
					state->cursor_info.hCursor,
					DI_MASK,
					state->cursor_info_ex.hbmMask,
					state,
					&state->cursor_mask_tex,
					&state->cursor_mask_view);
		}
	} else if (state->cursor_info_ex.hbmMask) {
		// Black and white cursor, which means the hbmMask bitmap is
		// double height and won't work with the animated cursor
		// routines, so just turn the bitmap into a texture directly:
		CreateTextureFromBitmap(
				dc,
				state->cursor_info_ex.hbmMask,
				state,
				&state->cursor_mask_tex,
				&state->cursor_mask_view);
	}

	ReleaseDC(NULL, dc);

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::cursor_overhead);
}

static float HeuristicGetWindowWidth(CommandListState* state)
{
	float fret;
	// Try to get width from window_rect
	UpdateWindowInfo(state);
	fret = (float)state->window_rect.right;
	if (fret >= 640 || (fret > 0 && ShimNative())) {
		return fret;
	}
	// Fallback to RES_WIDTH
	fret = (float)G->mResolutionInfo.width;
	if (fret >= 640) {
		return fret;
	}
	// Fallback to RT_WIDTH
	ProcessParamRTSize(state);
	fret = state->rt_width;
	if (fret >= 640) {
		return fret;

	}
	// All methods failed, return fallback width
	return (float)G->gFallbackScreenWidth;
}

static float HeuristicGetWindowHeight(CommandListState* state)
{
	float fret;
	// Try to get height from window_rect
	UpdateWindowInfo(state);
	fret = (float)state->window_rect.bottom;
	if (fret >= 480 || (fret > 0 && ShimNative())) {
		return fret;
	}
	// Fallback to RES_HEIGHT
	fret = (float)G->mResolutionInfo.height;
	if (fret >= 480) {
		return fret;
	}
	// Fallback to RT_HEIGHT
	ProcessParamRTSize(state);
	fret = state->rt_height;
	if (fret >= 480) {
		return fret;
	}
	// All methods failed, return fallback height
	return (float)G->gFallbackScreenHeight;
}

#pragma endregion WindowCursorHelpers


#pragma region CommandListRuntimePart3

float CommandListOperand::evaluate(CommandListState *state, HackerDevice *device)
{
	if (state)
		device = state->mHackerDevice;
	else if (!device) {
		LogOverlay(LOG_DIRE, "BUG: CommandListOperand::evaluate called with neither state nor device\n");
		return 0;
	}

	// XXX: If updating this list, be sure to also update
	// XXX: operand_allowed_in_context()
	switch (type) {
		case ParamOverrideType::VALUE:
			return val;
		case ParamOverrideType::INI_PARAM:
			return G->iniParams[param_idx].*param_component;
		case ParamOverrideType::VARIABLE:
			return *var_ftarget;
		case ParamOverrideType::RES_WIDTH:
			return (float)G->mResolutionInfo.width;
		case ParamOverrideType::RES_HEIGHT:
			return (float)G->mResolutionInfo.height;
		case ParamOverrideType::TIME:
			return state && state->frame ? state->frame->time : G->gTime.load(std::memory_order_relaxed);
		case ParamOverrideType::FRAME_TIME:
			return state && state->frame ? state->frame->frame_time : G->gFrameTime;
		case ParamOverrideType::FPS:
			return G->gFPSCounter.GetFPS();
		case ParamOverrideType::FRAME_NUMBER:
			return (float)(state && state->frame ? state->frame->number : G->frame_no.load(std::memory_order_relaxed));
		case ParamOverrideType::HUNTING:
			return (float)G->hunting;
		case ParamOverrideType::FRAME_ANALYSIS:
			return G->analyse_frame;
		case ParamOverrideType::EFFECTIVE_DPI:
			return get_effective_dpi();
		case ParamOverrideType::SLI:
			return 0;
		case ParamOverrideType::STEREO_ACTIVE:
			return 0;
		case ParamOverrideType::STEREO_AVAILABLE:
			return 0;
		case ParamOverrideType::DX12:
			return dx12_shim ? 1.0f : 0.0f;
		case ParamOverrideType::DLL_GAME_TARGETS:
			return 1.0f;
		case ParamOverrideType::DLL_GAME_TEXTURE_COPY:
			return VkModsHaveDevice() ? 0.0f : 1.0f;
		case ParamOverrideType::DLL_SAMPLER_SLOTS:
			// SamplerBindCommand ignores *-s# lines on D3D12 and Vulkan
			return dx12_shim ? 0.0f : 1.0f;
		// XXX: If updating this list, be sure to also update
		// XXX: operand_allowed_in_context()
	}

	if (!state) {
		// FIXME: Some of these only use the state object for cache,
		// and could still be evaluated if we forgo the cache
		LogOverlay(LOG_WARNING, "BUG: Operand type %i cannot be evaluated outside of a command list\n", type);
		return 0;
	}

	switch (type) {
		case ParamOverrideType::RT_WIDTH:
			ProcessParamRTSize(state);
			return state->rt_width;
		case ParamOverrideType::RT_HEIGHT:
			ProcessParamRTSize(state);
			return state->rt_height;
		case ParamOverrideType::WINDOW_WIDTH:
			return HeuristicGetWindowWidth(state);
		case ParamOverrideType::WINDOW_HEIGHT:
			return HeuristicGetWindowHeight(state);
		case ParamOverrideType::TEXTURE:
			return process_texture_filter(state);
		case ParamOverrideType::SHADER:
			return process_shader_filter(state);
		case ParamOverrideType::RESOURCE_FILTER:
			return process_resource_filter(state);
		case ParamOverrideType::VERTEX_COUNT:
			if (state->call_info)
				return (float)state->call_info->VertexCount;
			return 0;
		case ParamOverrideType::INDEX_COUNT:
			if (state->call_info)
				return (float)state->call_info->IndexCount;
			return 0;
		case ParamOverrideType::INSTANCE_COUNT:
			if (state->call_info)
				return (float)state->call_info->InstanceCount;
			return 0;
		case ParamOverrideType::FIRST_VERTEX:
			if (state->call_info)
				return (float)state->call_info->FirstVertex;
			return 0;
		case ParamOverrideType::FIRST_INDEX:
			if (state->call_info)
				return (float)state->call_info->FirstIndex;
			return 0;
		case ParamOverrideType::FIRST_INSTANCE:
			if (state->call_info)
				return (float)state->call_info->FirstInstance;
			return 0;
		case ParamOverrideType::THREAD_GROUP_COUNT_X:
			if (state->call_info)
				return (float)state->call_info->ThreadGroupCountX;
			return 0;
		case ParamOverrideType::THREAD_GROUP_COUNT_Y:
			if (state->call_info)
				return (float)state->call_info->ThreadGroupCountY;
			return 0;
		case ParamOverrideType::THREAD_GROUP_COUNT_Z:
			if (state->call_info)
				return (float)state->call_info->ThreadGroupCountZ;
			return 0;
		case ParamOverrideType::INDIRECT_OFFSET:
			if (state->call_info)
				return (float)state->call_info->args_offset;
			return 0;
		case ParamOverrideType::DRAW_TYPE:
			if (state->call_info)
				return (float)state->call_info->type;
			return 0;
		case ParamOverrideType::CURSOR_VISIBLE:
			UpdateCursorInfo(state);
			return !!(state->cursor_info.flags & CURSOR_SHOWING);
		case ParamOverrideType::CURSOR_SCREEN_X:
			UpdateCursorInfo(state);
			return (float)state->cursor_info.ptScreenPos.x;
		case ParamOverrideType::CURSOR_SCREEN_Y:
			UpdateCursorInfo(state);
			return (float)state->cursor_info.ptScreenPos.y;
		case ParamOverrideType::CURSOR_WINDOW_X:
			UpdateCursorInfo(state);
			return (float)state->cursor_window_coords.x;
		case ParamOverrideType::CURSOR_WINDOW_Y:
			UpdateCursorInfo(state);
			return (float)state->cursor_window_coords.y;
		case ParamOverrideType::CURSOR_X: {
			UpdateCursorInfo(state);
			const float width = HeuristicGetWindowWidth(state);
			return width > 0 ? state->cursor_window_coords.x / width : 0;
		}
		case ParamOverrideType::CURSOR_Y: {
			UpdateCursorInfo(state);
			const float height = HeuristicGetWindowHeight(state);
			return height > 0 ? state->cursor_window_coords.y / height : 0;
		}
		case ParamOverrideType::CURSOR_HOTSPOT_X:
			UpdateCursorInfoEx(state);
			return (float)state->cursor_info_ex.xHotspot;
		case ParamOverrideType::CURSOR_HOTSPOT_Y:
			UpdateCursorInfoEx(state);
			return (float)state->cursor_info_ex.yHotspot;
		case ParamOverrideType::SCISSOR_LEFT:
			UpdateScissorInfo(state);
			return (float)state->scissor_rects[scissor].left;
		case ParamOverrideType::SCISSOR_TOP:
			UpdateScissorInfo(state);
			return (float)state->scissor_rects[scissor].top;
		case ParamOverrideType::SCISSOR_RIGHT:
			UpdateScissorInfo(state);
			return (float)state->scissor_rects[scissor].right;
		case ParamOverrideType::SCISSOR_BOTTOM:
			UpdateScissorInfo(state);
			return (float)state->scissor_rects[scissor].bottom;
		case ParamOverrideType::DRAW_NUMBER:
			return (float)state->mHackerContext->GetDrawNumber();
		case ParamOverrideType::DISPATCH_NUMBER:
			return (float)state->mHackerContext->GetDispatchNumber();
	}

	LogOverlay(LOG_DIRE, "BUG: Unhandled operand type %i\n", type);
	return 0;
}

bool CommandListOperand::static_evaluate(float *ret, StaticEvaluation mode)
{
	const bool evaluate_variables = mode == StaticEvaluation::CONFIG_VALUE;
	switch (type) {
		case ParamOverrideType::VALUE:
			*ret = val;
			return true;
		case ParamOverrideType::VARIABLE:
			if (evaluate_variables) {
				*ret = *var_ftarget;
				return true;
			}
			return false;
		case ParamOverrideType::TIME:
			if (evaluate_variables) {
				*ret = G->gTime.load(std::memory_order_relaxed);
				return true;
			}
			return false;
		case ParamOverrideType::FRAME_TIME:
			if (evaluate_variables) {
				*ret = G->gFrameTime;
				return true;
			}
			return false;
		case ParamOverrideType::FRAME_NUMBER:
			if (evaluate_variables) {
				*ret = (float)G->frame_no;
				return true;
			}
			return false;
		case ParamOverrideType::HUNTING:
		case ParamOverrideType::FRAME_ANALYSIS:
			if (G->hunting == HUNTING_MODE_DISABLED) {
				*ret = 0;
				return true;
			}
			break;
		case ParamOverrideType::SLI:
			*ret = 0.0;
			return true;
		case ParamOverrideType::STEREO_ACTIVE:
			*ret = 0.0;
			return true;
		case ParamOverrideType::STEREO_AVAILABLE:
			*ret = 0.0;
			return true;
	}

	return false;
}

bool CommandListOperand::optimise(HackerDevice *device, std::shared_ptr<CommandListEvaluatable> *replacement)
{
	if (type == ParamOverrideType::VALUE)
		return false;

	if (!static_evaluate(&val))
		return false;

	LogInfo("Statically evaluated %S as %f\n",
		lookup_enum_name(ParamOverrideTypeNames, type), val);

	type = ParamOverrideType::VALUE;
	return true;
}

#pragma endregion CommandListRuntimePart3


#pragma region Tokenization


#pragma region CommandLexer

class CommandListSyntaxError: public exception
{
public:
	wstring msg;
	size_t pos;

	CommandListSyntaxError(wstring msg, size_t pos) :
		msg(msg), pos(pos)
	{}
};

enum class OptionalChars : uint8_t
{
	NONE   = 0b0000,
	HYPHEN = 0b0001,
	PERIOD = 0b0010,
	ALL    = 0b1111,
};
SENSIBLE_ENUM(OptionalChars);

static inline bool is_identifier_char(wchar_t c, OptionalChars identifier_flags)
{
	if ((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'_')
		return true;

	if ((identifier_flags & OptionalChars::HYPHEN) && c == L'-')
		return true;

	if ((identifier_flags & OptionalChars::PERIOD) && c == L'.')
		return true;

	return false;
}

static inline bool is_operator_char(wchar_t c)
{
	switch (c)
	{
	case L'=':
	case L'&':
	case L'|':
	case L'+':
	case L'-':
	case L'/':
	case L'*':
	case L'>':
	case L'<':
	case L'%':
	case L'!':
	case L'^':
	case L'~':
	case L'(':
	case L')':
	case L'[':
	case L']':
		return true;

	default:
		return false;
	}
}

static size_t FindIdentifierTokenEnd(std::wstring_view str, const size_t start = 0, OptionalChars identifier_flags = OptionalChars::NONE)
{
	for (size_t i = start; i < str.size(); ++i)
	{
		wchar_t c = str[i];

		// Test for valid identifier char.
		if (!is_identifier_char(c, identifier_flags))
			return i;
	}

	return str.size();
}

enum class NamespaceState : uint8_t
{
	Waiting,            // No namespace prefix encountered yet.
	ParsingParent,      // Inside the first namespace segment (between the first and second '\').
	ParsingChild,       // Inside nested namespace path segments after the parent segment.
	ParsingIdentifier,  // Final segment; validation is delegated to the caller.
};

class NamespaceScanner
{
public:
	bool Consume(wchar_t c, std::wstring_view str, size_t pos)
    {
		switch (state_)
		{
		case NamespaceState::Waiting:
			if (c == L'\\')
			{
				state_ = NamespaceState::ParsingParent;
				return true;
			}
			return false;

		case NamespaceState::ParsingParent:
			if (c == L'\\')
			{
				state_ = NamespaceState::ParsingChild;
				return true;
			}

			// The parent namespace segment may contain arbitrary characters.
			return true;

		case NamespaceState::ParsingChild:
			// Allow path-like namespaces (e.g. \path\to\mod.ini\var_name).
			if (c != L'\\')
			{
				// Nested namespace path segments allow identifier characters plus periods.
				// Hyphens are excluded because they may be interpreted as the minus operator.
				return is_identifier_char(c, OptionalChars(OptionalChars::PERIOD));
			}

			// A separator may either start another namespace segment or precede the final identifier segment.
			// Perform only a broad boundary check here; the caller performs the final syntax validation.
			if (IsFinalSegmentCandidate(str, pos + 1))
			{
				state_ = NamespaceState::ParsingIdentifier;
				return true;
			}

			// Another nested path segment follows.
			return true;

		case NamespaceState::ParsingIdentifier:
			// The remaining characters belong to the final identifier and are validated by the caller's identifier scanner.
			return false;
		}

		return false;
	}

private:
	static bool IsFinalSegmentCandidate(std::wstring_view str, size_t start)
	{
		if (start >= str.size())
			return false;

		for (size_t i = start; i < str.size(); ++i)
		{
			wchar_t c = str[i];

			if (c == L'\\')
				return false;

			// Broad token-boundary check only. Actual syntax validation is performed later by the dedicated parser.
			if ((is_operator_char(c) && c != L'-') || iswspace(c))
				return false;
		}

		return true;
	}

private:
	NamespaceState state_ = NamespaceState::Waiting;
};

static size_t FindVariableTokenEnd(std::wstring_view str, size_t start = 0)
{
	// Scans a variable token and returns the end position after performing minimal syntax validation:
	// 1. Ensures identifier characters match `[a-z_0-9]+`.
	// 2. Ensures an optional namespace is properly closed while allowing arbitrary characters in the parent namespace segment.
	NamespaceScanner namespace_scanner;

	for (size_t i = start; i < str.size(); ++i)
	{
		wchar_t c = str[i];

		// Consume an optional leading namespace (e.g. "\namespace\" or "\path\like\namespace\").
		if (namespace_scanner.Consume(c, str, i))
			continue;

		// The remaining characters must be valid identifier characters.
		if (!is_identifier_char(c, OptionalChars::NONE))
			return i;
	}

	return str.size();
}

static size_t FindResourceCopyTargetTokenEnd(std::wstring_view str, size_t start = 0)
{
	// Scans a resource copy target token and returns the end position after performing minimal syntax validation:
	// 1. Ensures identifier characters match `[a-z_-.0-9]+`.
	// 2. Ensures an optional namespace is properly closed, while allowing arbitrary characters in the namespace name.
	// 3. Ensures optional bracket expressions are properly nested while allowing arbitrary characters inside them.
	// 4. Recognizes the optional member access operator (`->`) as part of the token.
	// 
	// Note: Token prefixes ('@', '#', '$') are handled by the caller, so scanning begins after the prefix (`start = 1`).
	// 
	// Example inputs:
	//   ResourceFoo
	//   ResourceFoo->Size
	//   ResourceFoo->HashRegion($offset, $size)
	//   PoolFoo[$id]
	//   PoolFoo[$id]->ElementFormat(BLENDINDICES, 0)
	std::vector<wchar_t> brackets;

	NamespaceScanner namespace_scanner;

	size_t end = str.size();

	for (size_t i = start; i < end; ++i)
	{
		wchar_t c = str[i];

		if (!brackets.empty())
		{
			// Inside (...) or [...], accept all characters while tracking
			// nested bracket pairs so the expression is skipped as a whole.
			if (c == L'(')
				brackets.push_back(L')');
			else if (c == L'[')
				brackets.push_back(L']');
			else if (c == brackets.back())
				brackets.pop_back();

			continue;
		}

		// Outside of bracketed expressions.

		// Consume an optional leading namespace (e.g. "\namespace\" or "\path\like\namespace\").
		if (namespace_scanner.Consume(c, str, i))
			continue;

		// Start of a bracketed expression.
		if (c == L'(')
		{
			brackets.push_back(L')');
			continue;
		}
		if (c == L'[')
		{
			brackets.push_back(L']');
			continue;
		}

		if (c == L'-')
		{
			// Allow the member access operator ("->") as part of the token.
			if (i + 1 < end && str[i + 1] == L'>')
			{
				++i; // Consume '>'.
				continue;
			}
			// Allow hyphen as part of identifier.
			continue;
		}

		// The remaining characters must be non-operator characters.
		// Spacing character outside namespace terminates a token.
		if (is_operator_char(c) || iswspace(c))
		{
			end = i;
			break;
		}
	}

	if (!brackets.empty())
		throw CommandListSyntaxError(L"Unterminated bracket expression", end);

	return end;
}

// True if a from_chars result of zero or a denormal can be trusted.
// from_chars reports underflow differently from wcstof,
// so only a literal whose mantissa is all zeros is accepted as zero.
static bool FromCharsResultMatchesWcstof(float value, const char* first, const char* last)
{
	if (std::fabs(value) >= FLT_MIN)
		return true;

	if (value != 0.0f)
		return false;

	for (const char* p = first; p != last && *p != 'e' && *p != 'E'; ++p)
	{
		if (*p >= '1' && *p <= '9')
			return false;
	}

	return true;
}

// Fast path for plain decimal literals ("1", "-.5", "1e-3") using from_chars.
// Returns false whenever wcstof could parse the text differently (hex, inf/nan,
// leading whitespace, rejected signs, over/underflow, denormals, "#INF" forms),
// so the caller falls back to wcstof and the results stay identical.
static bool TryParsePlainDecimal(std::wstring_view input, float& out, size_t& length)
{
	constexpr size_t max_literal_length = 64;
	char narrow[max_literal_length];
	size_t count = 0;

	for (wchar_t c : input)
	{
		bool literal_char = (c >= L'0' && c <= L'9') || c == L'.' || c == L'e' || c == L'E' || c == L'+' || c == L'-';
		if (!literal_char)
		{
			// "0x" starts a hex float that wcstof would read as a whole.
			if (c == L'x' || c == L'X')
				return false;
			break;
		}

		if (count == max_literal_length)
			return false;

		narrow[count++] = static_cast<char>(c);
	}

	const char* first = narrow;
	const char* last = narrow + count;

	// wcstof accepts a leading '+' that from_chars rejects.
	if (count >= 2 && narrow[0] == '+' && ((narrow[1] >= '0' && narrow[1] <= '9') || narrow[1] == '.'))
		++first;

	float value;
	std::from_chars_result result = std::from_chars(first, last, value);
	size_t parsed = static_cast<size_t>(result.ptr - narrow);
	if (result.ec != std::errc() || !FromCharsResultMatchesWcstof(value, first, result.ptr) || (parsed < input.size() && input[parsed] == L'#'))
		return false;

	out = value;
	length = parsed;
	return true;
}

// `input` must view a null-terminated buffer (a wstring or a suffix of one):
// the wcstof fallback reads up to the terminator, not up to input.size().
inline bool ParseFloatToken(std::wstring_view input, float& out, size_t& length)
{
	// Binary literal.
	if (input.size() >= 3 && input[0] == L'0' && input[1] == L'b')
	{
		std::uint64_t value;
		if (!ParseBinaryLiterals(input, 2, value, length))
			return false;

		out = static_cast<float>(value);
		length += 2; // Include the "0b" prefix.
		return true;
	}

	if (TryParsePlainDecimal(input, out, length))
		return true;

	wchar_t* end = nullptr;

	out = WcstofWithInfinity(input.data(), &end);

	if (end == input.data())
		return false;

	length = static_cast<std::size_t>(end - input.data());

	return true;
}

inline bool ParseHashToken(const wstring& input, uint64_t& out, size_t& length)
{
	out = 0;
	length = 0;

	const wchar_t* begin = input.c_str();
	const wchar_t* p = begin;

	// Optional 0x prefix.
	if (p[0] == L'0' && (p[1] == L'x' || p[1] == L'X'))
		p += 2;

	uint64_t value = 0;
	size_t digits = 0;

	for (; *p; ++p)
	{
		unsigned int digit;

		if (*p >= L'0' && *p <= L'9')
			digit = *p - L'0';
		else if (*p >= L'a' && *p <= L'f')
			digit = *p - L'a' + 10;
		else if (*p >= L'A' && *p <= L'F')
			digit = *p - L'A' + 10;
		else
			break;

		// Maximum 64-bit hash: 16 hexadecimal digits.
		if (digits >= 16)
			return false;

		value = (value << 4) | digit;
		++digits;
	}

	if (digits == 0)
		return false;

	out = value;
	length = static_cast<size_t>(p - begin);

	return true;
}

#pragma endregion CommandLexer


#pragma region CommandArgumentReader

bool CommandArgumentReader::PeekToken(wstring* token, PeekMode mode)
{
	if (!m_has_peek_token || m_peek_mode != mode)
	{
		// Cache the last peeked token so PeekToken() can be called repeatedly
		// without rescanning the input until ConsumeToken() advances the parser.
		m_peek_start_pos = m_pos;
		m_peek_mode = mode;

		if (!GetTokenInternal(m_pos, &m_peek_token, &m_peek_end_pos, mode))
		{
			m_peek_start_pos = 0;
			m_peek_end_pos = 0;
			return false;
		}

		m_has_peek_token = true;
	}

	*token = m_peek_token;
	return true;
}

bool CommandArgumentReader::ConsumeToken()
{
	if (!m_has_peek_token)
	{
		if (!GetTokenInternal(m_pos, &m_peek_token, &m_peek_end_pos))
			return false;
	}

	m_pos = m_peek_end_pos;

	m_has_peek_token = false;
	m_peek_token.clear();
	m_peek_start_pos = 0;
	m_peek_end_pos = 0;

	return true;
}

bool CommandArgumentReader::GetToken(wstring* token, PeekMode mode)
{
	if (!PeekToken(token, mode))
		return false;

	ConsumeToken();

	LogDebugW(L"  Token: '%ls'\n", token->c_str());

	return true;
}

template <typename T>
bool CommandArgumentReader::GetEnum(const EnumName_t<const wchar_t*, T>* names, T invalid, T* out)
{
	wstring token;

	if (!PeekToken(&token))
		return false;

	bool found;

	*out = lookup_enum_val(const_cast<EnumName_t<const wchar_t*, T>*>(names), token.c_str(), invalid, &found);

	if (!found)
	{
		SetError(L"Unknown option `" + token + L"`", m_peek_start_pos);
		return false;
	}

	ConsumeToken();

	LogDebugW(L"  Enum: '%ls'\n", token.c_str());

	return true;
}

bool CommandArgumentReader::GetVariable(CommandListVariable*& out, bool is_source, PeekMode mode)
{
	wstring token;

	if (!PeekToken(&token, mode))
		return false;

	if (token[0] != L'$')
	{
		SetError(L"Expected variable, got: " + token, m_peek_start_pos);
		return false;
	}

	if (is_source && FindVariableTokenEnd(token, 1) != token.size())
	{
		SetError(L"Invalid variable: " + token, m_peek_start_pos);
		return false;
	}

	if ((!(m_scope && find_local_variable(token, m_scope, &out))) &&
		!parse_command_list_var_name(token, m_ini_namespace, &out))
	{
		SetError(!m_scope
			? L"Unknown global variable: " + token
			: L"Unknown variable: " + token,
			m_peek_start_pos);
		return false;
	}

	if (out->flags & VariableFlags::LOCKED) {
		SetError(L"Unable to assign value to <locked> variable: " + token, m_peek_start_pos);
		return false;
	}

	ConsumeToken();

	LogDebugW(L"  Variable: '%ls'\n", token.c_str());

	return true;
}

bool CommandArgumentReader::GetTarget(ResourceCopyTarget* out, bool is_source, PeekMode mode, bool validate, bool allow_range)
{
	wstring token;

	if (!PeekToken(&token, mode))
		return false;

	bool has_prefix = token[0] == L'$' || token[0] == L'@' || token[0] == L'#';

	if (is_source && validate && FindResourceCopyTargetTokenEnd(token, has_prefix ? 1 : 0) != token.size())
	{
		SetError(L"Invalid target: " + token, m_peek_start_pos);
		return false;
	}

	if (!out->ParseTarget(token.c_str(), is_source, m_ini_namespace, m_scope, true, allow_range))
	{
		SetError(L"Unknown target: " + token, m_peek_start_pos);
		return false;
	}

	ConsumeToken();

	LogDebugW(L"  ResourceCopyTarget: '%ls'\n", token.c_str());

	return true;
}

bool CommandArgumentReader::GetFilter(ResourceFilterTarget* out, bool is_source, PeekMode mode, bool validate)
{
	wstring token;

	if (!PeekToken(&token, mode))
		return false;

	if (validate && FindResourceCopyTargetTokenEnd(token, 0) != token.size())
	{
		SetError(L"Invalid filter: " + token, m_peek_start_pos);
		return false;
	}

	if (!out->ParseTarget(token.c_str(), is_source, m_ini_namespace, m_scope))
	{
		SetError(L"Unknown filter: " + token, m_peek_start_pos);
		return false;
	}

	ConsumeToken();

	LogDebugW(L"  ResourceFilterTarget: '%ls'\n", token.c_str());

	return true;
}

bool CommandArgumentReader::GetFloat(float* out)
{
	wstring token;

	if (!PeekToken(&token))
		return false;

	size_t len;

	if (!ParseFloatToken(token, *out, len) || len != token.size())
	{
		SetError(L"Invalid float: " + token, m_peek_start_pos);
		return false;
	}

	ConsumeToken();

	LogDebugW(L"  Float: '%ls'\n", token.c_str());

	return true;
}

bool CommandArgumentReader::GetHash(uint64_t* out)
{
	wstring token;

	if (!PeekToken(&token))
		return false;

	size_t len;

	if (!ParseHashToken(token, *out, len) || len != token.size())
	{
		SetError(L"Invalid hash: " + token, m_peek_start_pos);
		return false;
	}

	ConsumeToken();

	LogDebugW(L"  Hash: '%ls'\n", token.c_str());

	return true;
}

bool CommandArgumentReader::GetExpression(unique_ptr<CommandListExpression>* out)
{
	wstring token;

	if (!PeekToken(&token, PeekMode::Argument))
		return false;

	auto expression = make_unique<CommandListExpression>();

	if (!expression->parse(&token, m_ini_namespace, m_scope))
		return false;

	ConsumeToken();

	*out = std::move(expression);

	LogDebugW(L"  Expression: '%ls'\n", token.c_str());

	return true;
}

bool CommandArgumentReader::ConsumeSeparator(SeparatorMode separator_mode)
{
	// Consumes the separator expected between arguments.
	// The parser does not infer separator style; callers specify whether
	// arguments are whitespace- or comma-separated.
	switch (separator_mode)
	{
	case SeparatorMode::Comma:
	{
		size_t pos = m_pos;

		SkipWhitespace();

		if (m_pos >= m_input.size() || m_input[m_pos] != L',')
		{
			SetError(L"Expected ',' between arguments", pos);
			return false;
		}

		m_pos++;

		SkipWhitespace();

		return true;
	}

	case SeparatorMode::Space:
	{
		size_t start = m_pos;

		SkipWhitespace();

		if (m_pos == start)
		{
			SetError(L"Expected whitespace between arguments", start);
			return false;
		}

		return true;
	}
	}

	SetError(L"Internal parser error", m_pos);
	return false;
}

bool CommandArgumentReader::Finished()
{
	size_t pos = m_pos;

	while (pos < m_input.size())
	{
		wchar_t c = m_input[pos];

		if (c != L' ' && c != L'\t' && c != L'\r' && c != L'\n')
		{
			SetError(L"Unexpected trailing input", pos);
			return false;
		}

		pos++;
	}

	return true;
}

bool CommandArgumentReader::Fail() const
{
	const wchar_t* error = m_error.empty() ? L"Unknown syntax error" : m_error.c_str();

	wstring prefix = L"Syntax Error in `" + wstring(m_command) + L"` command: `";

	LogOverlayW(LOG_WARNING_MONOSPACE,
		L"%ls%ls`\n"
		L"%*s^ %ls\n"
		L"  [%ls] @ [%ls]\n",
		prefix.c_str(), m_input.c_str(),
		(int)(min(prefix.size() + m_error_pos, prefix.size() + m_input.size())), L"", error,
		m_section, m_ini_namespace->c_str());

	return false;
}

void CommandArgumentReader::SetError(const wstring& error, size_t pos)
{
	// Preserve the first syntax error encountered, since subsequent
	// parsing failures are typically a consequence of the original one.
	if (!m_error.empty())
		return;

	m_error = error;
	m_error_pos = pos;
}

void CommandArgumentReader::SkipWhitespace()
{
	while (m_pos < m_input.size())
	{
		wchar_t c = m_input[m_pos];

		if (c != L' ' && c != L'\t' && c != L'\r' && c != L'\n')
			break;

		m_pos++;
	}
}

bool CommandArgumentReader::GetTokenInternal(size_t pos, wstring* token, size_t* token_trimmed_end_pos, PeekMode mode)
{
	// Scan until the next argument delimiter while respecting:
	//
	//   - quoted strings
	//   - escaped characters (namespaces)
	//   - nested [] blocks
	//   - nested () blocks
	//
	// Delimiters only terminate a token when not inside any nested structure.

	// token_trimmed_end_pos receives the position immediately after the
	// token, excluding trailing whitespace but before any separator.

	while (pos < m_input.size() && iswspace(m_input[pos]))
		pos++;

	size_t start = pos;

	int square_depth = 0;
	int paren_depth = 0;
	bool escaped = false;
	bool quoted = false;

	while (pos < m_input.size())
	{
		wchar_t c = m_input[pos];

		if (escaped)
		{
			escaped = false;
			pos++;
			continue;
		}

		if (c == L'\\')
		{
			escaped = true;
			pos++;
			continue;
		}

		if (c == L'"')
		{
			quoted = !quoted;
			pos++;
			continue;
		}

		if (!quoted)
		{
			switch (c)
			{
			case L'[':
				square_depth++;
				break;

			case L']':
				if (square_depth > 0)
					square_depth--;
				break;

			case L'(':
				paren_depth++;
				break;

			case L')':
				if (paren_depth > 0)
					paren_depth--;
				break;

			default:
				if (square_depth == 0 && paren_depth == 0)
				{
					// Exit the scan while sharing the validation and trimming logic below.
					if (mode == PeekMode::Token && (c == L',' || iswspace(c)))
						goto end;

					if (mode == PeekMode::Argument && c == L',')
						goto end;
				}
			}
		}

		pos++;
	}

end:

	if (quoted)
	{
		SetError(L"Unterminated string literal", pos);
		return false;
	}

	if (square_depth || paren_depth)
	{
		SetError(L"Unbalanced brackets", pos);
		return false;
	}

	size_t end = pos;

	while (end > start && iswspace(m_input[end - 1]))
		end--;

	if (end == start)
	{
		SetError(L"Expected argument", start);
		return false;
	}

	*token = m_input.substr(start, end - start);

	if (token_trimmed_end_pos)
		*token_trimmed_end_pos = end;

	return true;
}

#pragma endregion CommandArgumentReader


static constexpr std::wstring_view function_tokens[] = {
	L"countbits",

	L"sin",
	L"cos",
	L"tan",
	L"asin",
	L"acos",
	L"atan",

	L"abs",
	L"sign",
	L"ceil",
	L"floor",
	L"trunc",
	L"round",
	L"frac",

	L"sqrt",
	L"rsqrt",

	L"exp",
	L"exp2",
	L"log",
	L"log2",

	L"saturate",

	L"random"
};

static constexpr std::wstring_view operator_tokens[] = {
	// Three character tokens first:
	L"===", L"!==",
	// Two character tokens next:
	L"<<", L">>", L"==", L"!=", L"//", L"<=", L">=", L"&&", L"||", L"**",
	// Single character tokens last:
	L"(", L")", L"!", L"~", L"&", L"|", L"^", L"*", L"/", L"%", L"+", L"-", L"<", L">",
};

enum CommandListOperatorMask
{
	OP_UNARY = 1 << 0,
	OP_EXPONENT = 1 << 1,
	OP_MULTIPLICATION = 1 << 2,
	OP_ADD_SUBTRACT = 1 << 3,
	OP_SHIFT = 1 << 4,
	OP_RELATIONAL = 1 << 5,
	OP_EQUALITY = 1 << 6,
	OP_BITWISE_AND = 1 << 7,
	OP_BITWISE_XOR = 1 << 8,
	OP_BITWISE_OR = 1 << 9,
	OP_AND = 1 << 10,
	OP_OR = 1 << 11
};

static uint32_t GetOperatorMask(const wchar_t* token, size_t length)
{
	if (length == 1) {
		switch (token[0]) {
		case L'!':
		case L'~':
			return OP_UNARY;

		case L'+':
		case L'-':
			return OP_UNARY | OP_ADD_SUBTRACT;

		case L'*':
		case L'/':
		case L'%':
			return OP_MULTIPLICATION;

		case L'<':
		case L'>':
			return OP_RELATIONAL;

		case L'&':
			return OP_BITWISE_AND;

		case L'^':
			return OP_BITWISE_XOR;

		case L'|':
			return OP_BITWISE_OR;
		}
	}
	else if (length == 2) {
		if (!wcsncmp(token, L"**", 2))
			return OP_EXPONENT;

		if (!wcsncmp(token, L"//", 2))
			return OP_MULTIPLICATION;

		if (!wcsncmp(token, L"<<", 2) || !wcsncmp(token, L">>", 2))
			return OP_SHIFT;

		if (!wcsncmp(token, L"<=", 2) || !wcsncmp(token, L">=", 2))
			return OP_RELATIONAL;

		if (!wcsncmp(token, L"==", 2) || !wcsncmp(token, L"!=", 2))
			return OP_EQUALITY;

		if (!wcsncmp(token, L"&&", 2))
			return OP_AND;

		if (!wcsncmp(token, L"||", 2))
			return OP_OR;
	}
	else if (length == 3) {
		if (!wcsncmp(token, L"===", 3) || !wcsncmp(token, L"!==", 3))
			return OP_EQUALITY;
	}

	return 0;
}

// Returns the operator token at the start of `remain`, or an empty view when there is none.
// The result aliases operator_tokens, so its data() remains null terminated.
static std::wstring_view lex_operator(std::wstring_view remain)
{
	for (std::wstring_view op : operator_tokens)
	{
		if (remain.starts_with(op))
			return op;
	}

	return {};
}

// Same for function names,
// which are only operators when applied to a parenthesised argument.
static std::wstring_view lex_function(std::wstring_view remain)
{
	for (std::wstring_view fn : function_tokens)
	{
		if (remain.size() > fn.size() && remain.starts_with(fn) && remain[fn.size()] == L'(')
			return fn;
	}

	return {};
}

// Lexes and constructs the operand at the start of `remain`, which must not begin with whitespace.
// Returns the number of characters consumed, and throws CommandListSyntaxError when nothing matches.
//
// Where a token ends cannot be decided before knowing what it is:
// `vb0->stride` ends the identifier at the arrow,
// while a target may itself contain hyphens, brackets and namespace separators.
// The boundary search therefore stays paired with the parse_* chain,
// instead of running as a separate lexing pass.
//
// `token` is the caller's working token, shared across calls:
// it carries the candidate into each parse_* attempt,
// and the "Unrecognised identifier" message shows the last candidate it held.
static size_t lex_operand(std::wstring_view remain, CommandListOperand* operand, wstring& token, const wstring* ini_namespace, CommandListScope* scope, bool resolve)
{
	// Numeric Literal
	if (std::isdigit(remain[0]) || remain[0] == L'.')
	{
		// - Supported inputs: DECIMAL 0.0001, HEX 0x0001, BIN 0b0001.
		// - Must tokenise subtraction operation first.
		// - Static optimisation will merge unary negation.
		// - Special literals (inf, nan, etc) are being parsed last.
		size_t float_len = remain.size();

		if (operand->parse_float(remain, ini_namespace, scope, float_len))
		{
			token.assign(remain.substr(0, float_len));
			LogDebug("      Float: \"%S\"\n", token.c_str());
			return float_len;
		}

		throw CommandListSyntaxError(L"Float not recognized: " + wstring(remain), operand->token_pos);
	}

	// Compatibility checks run before variables and resources are registered.
	if (!resolve) {
		const size_t length = remain[0] == L'$' && !remain.starts_with(L"$pool")
			? FindVariableTokenEnd(remain, 1)
			: FindResourceCopyTargetTokenEnd(remain, wcschr(L"@#$", remain[0]) ? 1 : 0);
		if (!length)
			throw CommandListSyntaxError(L"Unrecognised identifier", operand->token_pos);
		token.assign(remain.substr(0, length));
		return length;
	}

	// Variable
	if (remain[0] == L'$')
	{
		bool is_pool_variable_candidate = remain.size() >= 6 && remain.starts_with(L"$pool");

		if (is_pool_variable_candidate)
		{
			// More loose pool variable identifier match with hyphens, brackets and UTF-8.
			// Allows strings like `$Pool\path like\namespace\chars_UTF-8[$index]`.
			size_t pool_len = FindResourceCopyTargetTokenEnd(remain, 1);

			if (pool_len)
			{
				token.assign(remain.substr(0, pool_len));

				// Parse pool variable.
				if (operand->parse_target(&token, ini_namespace, scope))
				{
					LogDebugW(L"      ResourceCopyTarget: \"%ls\"\n", token.c_str());
					return pool_len;
				}
			}
		}

		size_t var_len = FindVariableTokenEnd(remain, 1);

		if (var_len)
		{
			token.assign(remain.substr(0, var_len));

			if (operand->parse_variable(&token, ini_namespace, scope))
			{
				LogDebug("      Variable: \"%S\"\n", token.c_str());
				return var_len;
			}
		}

		throw CommandListSyntaxError(L"Variable not recognized: " + wstring(remain), operand->token_pos);
	}

	bool has_prefix = remain[0] == L'@' || remain[0] == L'#';

	// Other Tokens
	if (!has_prefix)
	{
		size_t len = FindIdentifierTokenEnd(remain, 0, OptionalChars::NONE);

		// Do not match identifiers followed by `->` (e.g. `vb0->stride`).
		if (len && len + 1 < remain.size() && remain[len] == '-' && remain[len + 1] == '>')
			len = 0;

		if (len)
		{
			token.assign(remain.substr(0, len));

			// Parse target without hyphen (e.g. `ib`, `vb0`).
			if (operand->parse_slot(&token, ini_namespace, scope))
			{
				LogDebug("      ResourceCopyTarget: \"%S\"\n", token.c_str());
				return len;
			}

			// Parse ini params (e.g. `x`, `y0`, `z128`).
			if (operand->parse_ini_param(&token, ini_namespace, scope))
			{
				LogDebug("      IniParam: \"%S\"\n", token.c_str());
				return len;
			}

			// Parse INI "ParamOverride" value getters (e.g. `TIME`, `INDEX_COUNT`).
			if (operand->parse_ini_keywords(&token, ini_namespace, scope))
			{
				LogDebug("      IniKeyword: \"%S\"\n", token.c_str());
				return len;
			}

			// Parse special float (e.g. `inf`, `NaN`). Hyphen before `inf` is handled by operator.
			if (operand->parse_float(remain, ini_namespace, scope, len))
			{
				token.assign(remain.substr(0, len));
				LogDebug("      Float: \"%S\"\n", token.c_str());
				return len;
			}

			// Parse scissor (e.g. `scissor0_top`).
			if (operand->parse_scissor(&token, ini_namespace, scope))
			{
				LogDebug("      Scissor: \"%S\"\n", token.c_str());
				return len;
			}
		}
	}

	// More loose match with hyphens, brackets and UTF-8.
	// Allows strings like `Pool\path like\namespace\chars_UTF-8[$index]->Call($PoolFoo[$index], 1)`.
	size_t len_target = FindResourceCopyTargetTokenEnd(remain, has_prefix ? 1 : 0);
	if (len_target)
	{
		token.assign(remain.substr(0, len_target));

		// Parse custom resource, pool or other target (e.g. `ResourceFoo`, `PoolFoo`, `cs-cb0`, `ib`).
		if (operand->parse_target(&token, ini_namespace, scope))
		{
			LogDebugW(L"      ResourceCopyTarget: \"%ls\"\n", token.c_str());
			return len_target;
		}

		// Parse Filter section value getters (e.g. `FilterA`).
		if (operand->parse_resource_filter(&token, ini_namespace, scope))
		{
			LogDebug("      Filter: \"%S\"\n", token.c_str());
			return len_target;
		}

		// Must be attempted after target, otherwise it'll win over slots (e.g. `vs` over `vs-cb0`).
		if (!has_prefix)
		{
			// Parse shader (e.g. `vs`, `cs`).
			if (operand->parse_shader(&token, ini_namespace, scope))
			{
				LogDebug("      Shader: \"%S\"\n", token.c_str());
				return len_target;
			}
		}
	}

	// Operand parsing failed.
	throw CommandListSyntaxError(L"Unrecognised identifier: " + token, operand->token_pos);
}

static void tokenise(const wstring* expression, CommandListSyntaxTree* tree, const wstring* ini_namespace, CommandListScope* scope, uint32_t* operator_mask, bool resolve)
{
	const wstring& expr = *expression;

	wstring token;
	size_t pos = 0;
	bool last_was_operand = false;

	LogDebug("    Tokenising \"%S\"\n", expr.c_str());

	while (true)
	{
		// Skip whitespace:
		pos = expr.find_first_not_of(L" \t", pos);
		if (pos == wstring::npos)
			return;

		size_t friendly_pos = pos;

		// A suffix view of `expr` is still null-terminated,
		// which the wcstof fallback in ParseFloatToken relies on.
		std::wstring_view remain = std::wstring_view(expr).substr(pos);

		// Operators:
		if (std::wstring_view op = lex_operator(remain); !op.empty())
		{
			*operator_mask |= GetOperatorMask(op.data(), op.size());

			LogDebug("      Operator: \"%S\"\n", op.data());

			tree->tokens.emplace_back(make_shared<CommandListOperatorToken>(friendly_pos, wstring(op)));

			pos += op.size();
			last_was_operand = false;
			continue;
		}

		// Functions:
		if (std::wstring_view fn = lex_function(remain); !fn.empty())
		{
			*operator_mask |= OP_UNARY;

			LogDebug("      Function: \"%S\"\n", fn.data());

			tree->tokens.emplace_back(make_shared<CommandListOperatorToken>(friendly_pos, wstring(fn)));

			pos += fn.size();
			last_was_operand = false;
			continue;
		}

		auto operand = make_shared<CommandListOperand>(friendly_pos, token);

		pos += lex_operand(remain, operand.get(), token, ini_namespace, scope, resolve);
		if (!resolve)
			operand->token = token;

		tree->tokens.emplace_back(std::move(operand));

		if (last_was_operand)
		{
			throw CommandListSyntaxError(L"Unexpected identifier", friendly_pos);
		}

		last_was_operand = true;
	}
}

static void group_parenthesis(CommandListSyntaxTree* tree)
{
	CommandListSyntaxTree::Tokens::iterator i;
	CommandListOperatorToken* rbracket, * lbracket;

	for (i = tree->tokens.begin(); i != tree->tokens.end(); ++i) {
		rbracket = dynamic_cast<CommandListOperatorToken*>(i->get());

		if (!rbracket || rbracket->token != L")")
			continue;

		auto l = i;
		bool grouped = false;

		while (l != tree->tokens.begin()) {
			--l;

			lbracket = dynamic_cast<CommandListOperatorToken*>(l->get());

			if (lbracket && lbracket->token == L"(") {
				auto inner = std::make_shared<CommandListSyntaxTree>(lbracket->token_pos);

				// Everything strictly between '(' and ')'.
				inner->tokens.assign(std::next(l), i);

				// Erase '(' through ')'.
				i = tree->tokens.erase(l, std::next(i));

				// Replace them with the grouped tree.
				i = tree->tokens.insert(i, std::move(inner));

				grouped = true;
				break;
			}
		}

		if (!grouped)
			throw CommandListSyntaxError(L"Unmatched )", rbracket->token_pos);
	}

	for (i = tree->tokens.begin(); i != tree->tokens.end(); ++i) {
		lbracket = dynamic_cast<CommandListOperatorToken*>(i->get());

		if (lbracket && lbracket->token == L"(")
			throw CommandListSyntaxError(L"Unmatched (", lbracket->token_pos);
	}
}


#pragma region OperatorTokenization

// Expression operator definitions:
#define DEFINE_OPERATOR(name, operator_pattern, fn) \
class name##T : public CommandListOperator { \
public: \
	name##T( \
			std::shared_ptr<CommandListToken> lhs, \
			CommandListOperatorToken &t, \
			std::shared_ptr<CommandListToken> rhs \
		) : CommandListOperator(lhs, t, rhs) \
	{} \
	static const wchar_t* pattern() { return L##operator_pattern; } \
	float evaluate(float lhs, float rhs) override { return (float)(fn); } \
}; \
static CommandListOperatorFactory<name##T> name;

// Highest level of precedence, allows for negative numbers
DEFINE_OPERATOR(unary_not_operator,     "!",  (!rhs));
DEFINE_OPERATOR(bitwise_not_operator,   "~",  (~(int32_t)rhs));
DEFINE_OPERATOR(unary_plus_operator,    "+",  (+rhs));
DEFINE_OPERATOR(unary_negate_operator,  "-",  (-rhs));

// Functions
DEFINE_OPERATOR(countbits_operator,     "countbits", popcount((uint32_t)rhs));

DEFINE_OPERATOR(sin_operator,           "sin",       sin(rhs));
DEFINE_OPERATOR(cos_operator,           "cos",       cos(rhs));
DEFINE_OPERATOR(tan_operator,           "tan",       tan(rhs));
DEFINE_OPERATOR(asin_operator,          "asin",      asin(rhs));
DEFINE_OPERATOR(acos_operator,          "acos",      acos(rhs));
DEFINE_OPERATOR(atan_operator,          "atan",      atan(rhs));

DEFINE_OPERATOR(abs_operator,           "abs",       abs(rhs));
DEFINE_OPERATOR(sign_operator,          "sign",      (rhs > 0) - (rhs < 0));
DEFINE_OPERATOR(ceil_operator,          "ceil",      ceil(rhs));
DEFINE_OPERATOR(floor_operator,         "floor",     floor(rhs));
DEFINE_OPERATOR(trunc_operator,         "trunc",     trunc(rhs));
DEFINE_OPERATOR(round_operator,         "round",     round(rhs));
DEFINE_OPERATOR(frac_operator,          "frac",      rhs - floor(rhs));

DEFINE_OPERATOR(sqrt_operator,          "sqrt",      sqrt(rhs));
DEFINE_OPERATOR(rsqrt_operator,         "rsqrt",     1.0 / sqrt(rhs));

DEFINE_OPERATOR(exp_operator,           "exp",       exp(rhs));
DEFINE_OPERATOR(exp2_operator,          "exp2",      exp2(rhs));
DEFINE_OPERATOR(log_operator,           "log",       log(rhs));
DEFINE_OPERATOR(log2_operator,          "log2",      log2(rhs));

DEFINE_OPERATOR(saturate_operator,      "saturate",  max(0.0, min(rhs, 1.0)));

DEFINE_OPERATOR(random_operator,        "random",    random(rhs));

static bool is_deterministic_operator(const CommandListOperator *op)
{
	return op->rhs && !dynamic_cast<const random_operatorT*>(op);
}

// Whether the value depends on nothing but IniParams and global variables, see
// CommandListCheckedSlots. A local variable is as the command list that has it
// left it. A graphics condition can discard a local read when another
// operand determines the result, but a guard cannot watch its value.
static bool expression_is_stateless(CommandListEvaluatable *evaluatable, ExpressionInputs inputs)
{
	if (CommandListOperator *op = dynamic_cast<CommandListOperator*>(evaluatable)) {
		if (!is_deterministic_operator(op))
			return false;
		return (!op->lhs || expression_is_stateless(op->lhs.get(), inputs)) && expression_is_stateless(op->rhs.get(), inputs);
	}
	if (CommandListOperand *operand = dynamic_cast<CommandListOperand*>(evaluatable)) {
		switch (operand->type) {
			case ParamOverrideType::VALUE:
			case ParamOverrideType::INI_PARAM:
			case ParamOverrideType::DX12:
			case ParamOverrideType::DLL_GAME_TARGETS:
			case ParamOverrideType::DLL_GAME_TEXTURE_COPY:
			case ParamOverrideType::DLL_SAMPLER_SLOTS:
				return true;
			case ParamOverrideType::VARIABLE:
				// var_ftarget is the fval of a CommandListVariable
				return inputs == ExpressionInputs::GraphicsCondition ||
					!!(CONTAINING_RECORD(operand->var_ftarget, CommandListVariable, fval)->flags & VariableFlags::GLOBAL);
			case ParamOverrideType::TEXTURE: {
				const auto &target = operand->texture_filter_target;
				return inputs == ExpressionInputs::GraphicsCondition && target.type == ResourceCopyTargetType::STREAM_OUTPUT
					&& target.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_IDENTITY
					&& !target.slot_filter && is_static_pipeline_slot(target);
			}
			case ParamOverrideType::VERTEX_COUNT:
			case ParamOverrideType::INDEX_COUNT:
			case ParamOverrideType::INSTANCE_COUNT:
			case ParamOverrideType::FIRST_VERTEX:
			case ParamOverrideType::FIRST_INDEX:
			case ParamOverrideType::FIRST_INSTANCE:
			case ParamOverrideType::THREAD_GROUP_COUNT_X:
			case ParamOverrideType::THREAD_GROUP_COUNT_Y:
			case ParamOverrideType::THREAD_GROUP_COUNT_Z:
			case ParamOverrideType::INDIRECT_OFFSET:
			case ParamOverrideType::DRAW_TYPE:
				return inputs != ExpressionInputs::Globals;
			default:
				return false;
		}
	}
	return false;
}

// High level of precedence, right-associative. Lower than unary operators, so
// that 4**-2 works for square root
DEFINE_OPERATOR(exponent_operator,      "**", (pow(lhs, rhs)));

DEFINE_OPERATOR(multiplication_operator,"*",  (lhs * rhs));
DEFINE_OPERATOR(division_operator,      "/",  (lhs / rhs));
DEFINE_OPERATOR(floor_division_operator,"//", (floor(lhs / rhs)));

// fmodf is exact, and so is the integer remainder of two integers below 2^24,
// which both floats hold exactly: the same result, with the sign of a zero
// taken from lhs as fmodf does, at a fraction of the cost of the CRT's fmodf.
// Ini expressions such as "DRAW_TYPE % 2" run for every draw.
static inline float ini_fmod(float lhs, float rhs)
{
	if (fabsf(lhs) < 16777216.0f && fabsf(rhs) < 16777216.0f) {
		int32_t l = (int32_t)lhs, r = (int32_t)rhs;

		if (r && (float)l == lhs && (float)r == rhs) {
			int32_t m = l % r;
			return m ? (float)m : lhs * 0.0f;
		}
	}
	return fmodf(lhs, rhs);
}

DEFINE_OPERATOR(modulus_operator,       "%",  (ini_fmod(lhs, rhs)));

DEFINE_OPERATOR(addition_operator,      "+",  (lhs + rhs));
DEFINE_OPERATOR(subtraction_operator,   "-",  (lhs - rhs));

DEFINE_OPERATOR(left_shift_operator,    "<<", ((int32_t)lhs << (int32_t)rhs));
DEFINE_OPERATOR(right_shift_operator,   ">>", ((int32_t)lhs >> (int32_t)rhs));

DEFINE_OPERATOR(less_operator,          "<",  (lhs < rhs));
DEFINE_OPERATOR(less_equal_operator,    "<=", (lhs <= rhs));
DEFINE_OPERATOR(greater_operator,       ">",  (lhs > rhs));
DEFINE_OPERATOR(greater_equal_operator, ">=", (lhs >= rhs));

// The triple equals operator tests for binary equivalence - in particular,
// this allows us to test for negative zero, used in texture filtering to
// signify that nothing is bound to a given slot. Negative zero cannot be
// tested for using the regular equals operator, since -0.0 == +0.0. This
// operator could also test for specific cases of NAN (though, without the
// vs2015 toolchain "nan" won't parse as such).
DEFINE_OPERATOR(equality_operator,      "==", (lhs == rhs));
DEFINE_OPERATOR(inequality_operator,    "!=", (lhs != rhs));
DEFINE_OPERATOR(identical_operator,     "===",(*(uint32_t*)&lhs == *(uint32_t*)&rhs));
DEFINE_OPERATOR(not_identical_operator, "!==",(*(uint32_t*)&lhs != *(uint32_t*)&rhs));

DEFINE_OPERATOR(bitwise_and_operator,   "&",  ((int32_t)lhs& (int32_t)rhs));
DEFINE_OPERATOR(bitwise_xor_operator,   "^",  ((int32_t)lhs ^ (int32_t)rhs));
DEFINE_OPERATOR(bitwise_or_operator,    "|",  ((int32_t)lhs | (int32_t)rhs));

DEFINE_OPERATOR(and_operator,           "&&", (lhs && rhs));

DEFINE_OPERATOR(or_operator,            "||", (lhs || rhs));

// TODO: Ternary if operator

// What the expression evaluates to in a list of a game's draw before anything
// is bound, where that does not depend on the draw or on variables, see
// if_only_checks_texture_overrides
static bool known_on_game_draw(CommandListEvaluatable *evaluatable, float *value, bool dx12_graphics)
{
	float lhs_value = std::numeric_limits<float>::quiet_NaN(), rhs_value = 0;
	bool lhs_known, rhs_known;

	if (!evaluatable)
		return false;

	if (CommandListOperand *operand = evaluatable->as_operand) {
		switch (operand->type) {
			case ParamOverrideType::VALUE:
			case ParamOverrideType::DX12:
			case ParamOverrideType::DLL_GAME_TARGETS:
			case ParamOverrideType::DLL_GAME_TEXTURE_COPY:
			case ParamOverrideType::DLL_SAMPLER_SLOTS:
				*value = operand->evaluate(NULL, dx12_shim->hacker_device);
				return true;
			case ParamOverrideType::TEXTURE:
				// SOGetTargets exposes a virtual output only during skinning dispatches.
				if (dx12_graphics && operand->texture_filter_target.type == ResourceCopyTargetType::STREAM_OUTPUT) {
					*value = 0.0f;
					return true;
				}
				if (operand->texture_filter_target.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE
				    || operand->texture_filter_target.type != ResourceCopyTargetType::EMPTY)
					return false;
				// As process_texture_filter has it for no resource
				*value = -0.0f;
				return true;
			default:
				return false;
		}
	}

	CommandListOperator *op = dynamic_cast<CommandListOperator*>(evaluatable);
	if (!op || !is_deterministic_operator(op))
		return false;

	rhs_known = known_on_game_draw(op->rhs.get(), &rhs_value, dx12_graphics);
	lhs_known = op->lhs && known_on_game_draw(op->lhs.get(), &lhs_value, dx12_graphics);

	if (dynamic_cast<and_operatorT*>(op) && ((lhs_known && !lhs_value) || (rhs_known && !rhs_value))) {
		*value = 0;
		return true;
	}
	if (dynamic_cast<or_operatorT*>(op) && ((lhs_known && lhs_value) || (rhs_known && rhs_value))) {
		*value = 1;
		return true;
	}

	if (!rhs_known || (op->lhs && !lhs_known))
		return false;
	*value = op->evaluate(lhs_value, rhs_value);
	return true;
}

static bool is_slot_test(CommandListEvaluatable *expression)
{
	if (auto *operand = expression->as_operand) {
		if (operand->type != ParamOverrideType::TEXTURE)
			return operand->type == ParamOverrideType::VALUE;
		const auto &target = operand->texture_filter_target;
		if (target.type == ResourceCopyTargetType::EMPTY)
			return target.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE;
		if (!is_static_pipeline_slot(target))
			return false;
		switch (target.evaluation_mode) {
		case ResourceCopyTargetEvaluationMode::RESOURCE:
		case ResourceCopyTargetEvaluationMode::RESOURCE_FORMAT:
		case ResourceCopyTargetEvaluationMode::RESOURCE_WIDTH:
		case ResourceCopyTargetEvaluationMode::RESOURCE_HEIGHT:
		case ResourceCopyTargetEvaluationMode::RESOURCE_ARRAY:
		case ResourceCopyTargetEvaluationMode::RESOURCE_MIPS:
		case ResourceCopyTargetEvaluationMode::RESOURCE_BIND_FLAGS:
			return true;
		default:
			return false;
		}
	}
	auto *op = dynamic_cast<CommandListOperator*>(expression);
	return op && is_deterministic_operator(op) && (!op->lhs || is_slot_test(op->lhs.get())) && is_slot_test(op->rhs.get());
}

// A false operand proves an AND false, and a true operand proves an OR
// true. When that selects the checks-only branch, a guard can watch just
// that operand. If the guard stops holding the full condition must run.
static const std::shared_ptr<CommandListEvaluatable>& guard_on_game_draw(const std::shared_ptr<CommandListEvaluatable> &evaluatable, bool nonzero)
{
	auto *op = dynamic_cast<CommandListOperator*>(evaluatable.get());
	const bool is_or = dynamic_cast<or_operatorT*>(op) != nullptr;
	if (!is_or && !dynamic_cast<and_operatorT*>(op))
		return evaluatable;
	float known;
	if (known_on_game_draw(op->lhs.get(), &known))
		return guard_on_game_draw(op->rhs, nonzero);
	if (known_on_game_draw(op->rhs.get(), &known))
		return guard_on_game_draw(op->lhs, nonzero);
	if (is_or == nonzero) {
		if (is_slot_test(op->rhs.get()))
			return guard_on_game_draw(op->lhs, nonzero);
		if (is_slot_test(op->lhs.get()))
			return guard_on_game_draw(op->rhs, nonzero);
	}
	return evaluatable;
}

static CommandListOperatorFactoryBase *unary_operators[] = {
	&unary_not_operator,
	&bitwise_not_operator,
	&unary_negate_operator,
	&unary_plus_operator,

	&countbits_operator,

	&sin_operator,
	&cos_operator,
	&tan_operator,
	&asin_operator,
	&acos_operator,
	&atan_operator,

	&abs_operator,
	&sign_operator,
	&ceil_operator,
	&floor_operator,
	&trunc_operator,
	&round_operator,
	&frac_operator,

	&sqrt_operator,
	&rsqrt_operator,

	&exp_operator,
	&exp2_operator,
	&log_operator,
	&log2_operator,

	&saturate_operator,

	&random_operator,
};
static CommandListOperatorFactoryBase *exponent_operators[] = {
	&exponent_operator,
};
static CommandListOperatorFactoryBase *multi_division_operators[] = {
	&multiplication_operator,
	&division_operator,
	&floor_division_operator,
	&modulus_operator,
};
static CommandListOperatorFactoryBase *add_subtract_operators[] = {
	&addition_operator,
	&subtraction_operator,
};
static CommandListOperatorFactoryBase* shift_operators[] = {
	&left_shift_operator,
	&right_shift_operator,
};
static CommandListOperatorFactoryBase *relational_operators[] = {
	&less_operator,
	&less_equal_operator,
	&greater_operator,
	&greater_equal_operator,
};
static CommandListOperatorFactoryBase *equality_operators[] = {
	&equality_operator,
	&inequality_operator,
	&identical_operator,
	&not_identical_operator,
};
static CommandListOperatorFactoryBase* bitwise_and_operators[] = {
	&bitwise_and_operator,
};
static CommandListOperatorFactoryBase* bitwise_xor_operators[] = {
	&bitwise_xor_operator,
};
static CommandListOperatorFactoryBase* bitwise_or_operators[] = {
	&bitwise_or_operator,
};
static CommandListOperatorFactoryBase *and_operators[] = {
	&and_operator,
};
static CommandListOperatorFactoryBase *or_operators[] = {
	&or_operator,
};

static CommandListSyntaxTree::Tokens::iterator transform_operators_token(
		CommandListSyntaxTree *tree,
		CommandListSyntaxTree::Tokens::iterator i,
		CommandListOperatorFactoryBase *factories[], int num_factories,
		bool unary)
{
	std::shared_ptr<CommandListOperatorToken> token;
	std::shared_ptr<CommandListOperator> op;
	std::shared_ptr<CommandListOperandBase> lhs;
	std::shared_ptr<CommandListOperandBase> rhs;
	int f;

	token = dynamic_pointer_cast<CommandListOperatorToken>(*i);
	if (!token)
		return i;

	for (f = 0; f < num_factories; f++) {
		if (token->token.compare(factories[f]->pattern()))
			continue;

		lhs = nullptr;
		rhs = nullptr;
		if (i > tree->tokens.begin())
			lhs = dynamic_pointer_cast<CommandListOperandBase>(*(i-1));
		if (i < tree->tokens.end() - 1)
			rhs = dynamic_pointer_cast<CommandListOperandBase>(*(i+1));

		if (unary) {
			// It is particularly important that we check that the
			// LHS is *not* an operand so the unary +/- operators
			// don't trump the binary addition/subtraction operators:
			if (rhs && !lhs) {
				op = factories[f]->create(nullptr, *token, *(i+1));
				i = tree->tokens.erase(i, i+2);
				i = tree->tokens.insert(i, std::move(op));
				break;
			}
		} else {
			if (lhs && rhs) {
				op = factories[f]->create(*(i-1), *token, *(i+1));
				i = tree->tokens.erase(i-1, i+2);
				i = tree->tokens.insert(i, std::move(op));
				break;
			}
		}
	}

	return i;
}

// Transforms operator tokens in the syntax tree into actual operators
static void transform_operators_visit(CommandListSyntaxTree *tree,
		CommandListOperatorFactoryBase *factories[], int num_factories,
		bool right_associative, bool unary)
{
	CommandListSyntaxTree::Tokens::iterator i;
	CommandListSyntaxTree::Tokens::reverse_iterator rit;

	if (!tree)
		return;

	if (tree->tokens.empty())
		throw CommandListSyntaxError(L"Expression inside parentheses must not be empty", 0);

	if (right_associative) {
		if (unary) {
			// Start at the second from the right
			for (rit = tree->tokens.rbegin() + 1; rit != tree->tokens.rend(); rit++) {
				// C++ gotcha: reverse_iterator::base() points to the *next* element
				i = transform_operators_token(tree, rit.base() - 1, factories, num_factories, unary);
				rit = std::reverse_iterator<CommandListSyntaxTree::Tokens::iterator>(i + 1);
			}
		} else {
			for (rit = tree->tokens.rbegin() + 1; rit < tree->tokens.rend() - 1; rit++) {
				// C++ gotcha: reverse_iterator::base() points to the *next* element
				i = transform_operators_token(tree, rit.base() - 1, factories, num_factories, unary);
				rit = std::reverse_iterator<CommandListSyntaxTree::Tokens::iterator>(i + 1);
			}
		}
	} else {
		if (unary) {
			throw CommandListSyntaxError(L"FIXME: Implement left-associative unary operators", 0);
		} else {
			// Since this is binary operators, skip the first and last
			// nodes as they must be operands, and this way I don't have to
			// worry about bounds checks.
			for (i = tree->tokens.begin() + 1; i < tree->tokens.end() - 1; i++)
				i = transform_operators_token(tree, i, factories, num_factories, unary);
		}
	}
}

static void transform_operators_recursive(CommandListWalkable *tree,
		CommandListOperatorFactoryBase *factories[], int num_factories,
		bool right_associative, bool unary)
{
	if (!tree)
		return;

	// Syntax trees contain their child nodes directly in tokens.
	if (CommandListSyntaxTree *syntax_tree = dynamic_cast<CommandListSyntaxTree *>(tree))
	{
		for (auto &token : syntax_tree->tokens)
		{
			if (CommandListWalkable *child = dynamic_cast<CommandListWalkable *>(token.get()))
				transform_operators_recursive(child, factories, num_factories, right_associative, unary);
		}

		transform_operators_visit(syntax_tree, factories, num_factories, right_associative, unary);

		return;
	}

	// Operators are also walkable, but their children are stored
	// separately as lhs_tree/rhs_tree rather than in tokens.
	if (CommandListOperator *op = dynamic_cast<CommandListOperator *>(tree))
	{
		if (op->lhs_tree)
		{
			if (CommandListWalkable *lhs = dynamic_cast<CommandListWalkable *>(op->lhs_tree.get()))
				transform_operators_recursive(lhs, factories, num_factories, right_associative, unary);
		}

		if (op->rhs_tree)
		{
			if (CommandListWalkable *rhs = dynamic_cast<CommandListWalkable *>(op->rhs_tree.get()))
				transform_operators_recursive(rhs, factories, num_factories, right_associative, unary);
		}
	}
}

#pragma endregion OperatorTokenization


#pragma endregion Tokenization


#pragma region LogSyntaxTree

// Using raw pointers here so that ::optimise() can call it with "this"
static void _log_syntax_tree(CommandListSyntaxTree *tree);
static void _log_token(CommandListToken *token)
{
	CommandListSyntaxTree *inner;
	CommandListOperator *op;
	CommandListOperatorToken *op_tok;
	CommandListOperand *operand;

	if (!token)
		return;

	// Can't use CommandListWalkable here, because it only walks over inner
	// syntax trees and this debug dumper needs to walk over everything

	inner = dynamic_cast<CommandListSyntaxTree*>(token);
	op = dynamic_cast<CommandListOperator*>(token);
	op_tok = dynamic_cast<CommandListOperatorToken*>(token);
	operand = dynamic_cast<CommandListOperand*>(token);
	if (inner) {
		_log_syntax_tree(inner);
	} else if (op) {
		LogInfoNoNL("Operator \"%S\"[ ", token->token.c_str());
		if (op->lhs_tree)
			_log_token(op->lhs_tree.get());
		else if (op->lhs)
			_log_token(dynamic_cast<CommandListToken*>(op->lhs.get()));
		if ((op->lhs_tree || op->lhs) && (op->rhs_tree || op->rhs))
			LogInfoNoNL(", ");
		if (op->rhs_tree)
			_log_token(op->rhs_tree.get());
		else if (op->rhs)
			_log_token(dynamic_cast<CommandListToken*>(op->rhs.get()));
		LogInfoNoNL(" ]");
	} else if (op_tok) {
		LogInfoNoNL("OperatorToken \"%S\"", token->token.c_str());
	} else if (operand) {
		LogInfoNoNL("Operand \"%S\"", token->token.c_str());
	} else {
		LogInfoNoNL("Token \"%S\"", token->token.c_str());
	}
}
static void _log_syntax_tree(CommandListSyntaxTree *tree)
{
	CommandListSyntaxTree::Tokens::iterator i;

	LogInfoNoNL("SyntaxTree[ ");
	for (i = tree->tokens.begin(); i != tree->tokens.end(); i++) {
		_log_token((*i).get());
		if (i != tree->tokens.end()-1)
			LogInfoNoNL(", ");
	}
	LogInfoNoNL(" ]");
}

static void log_syntax_tree(CommandListSyntaxTree *tree, const char *msg)
{
	if (!gLogDebug)
		return;

	LogInfo(msg);
	_log_syntax_tree(tree);
	LogInfo("\n");
}

template<class T>
static void log_syntax_tree(T token, const char *msg)
{
	if (!gLogDebug)
		return;

	LogInfo(msg);
	_log_token(dynamic_cast<CommandListToken*>(token.get()));
	LogInfo("\n");
}

#pragma endregion LogSyntaxTree


#pragma region CommandListExpressions

static std::shared_ptr<CommandListEvaluatable> parse_expression(const wstring *expression, const wstring *ini_namespace, CommandListScope *scope, bool resolve)
{
	CommandListSyntaxTree tree(0);

	uint32_t operator_mask = 0;

	try {
		tokenise(expression, &tree, ini_namespace, scope, &operator_mask, resolve);

		group_parenthesis(&tree);

		if (operator_mask & OP_UNARY)
			transform_operators_recursive(&tree, unary_operators, ARRAYSIZE(unary_operators), true, true);

		if (operator_mask & OP_EXPONENT)
			transform_operators_recursive(&tree, exponent_operators, ARRAYSIZE(exponent_operators), true, false);

		if (operator_mask & OP_MULTIPLICATION)
			transform_operators_recursive(&tree, multi_division_operators, ARRAYSIZE(multi_division_operators), false, false);

		if (operator_mask & OP_ADD_SUBTRACT)
			transform_operators_recursive(&tree, add_subtract_operators, ARRAYSIZE(add_subtract_operators), false, false);

		if (operator_mask & OP_SHIFT)
			transform_operators_recursive(&tree, shift_operators, ARRAYSIZE(shift_operators), false, false);

		if (operator_mask & OP_RELATIONAL)
			transform_operators_recursive(&tree, relational_operators, ARRAYSIZE(relational_operators), false, false);

		if (operator_mask & OP_EQUALITY)
			transform_operators_recursive(&tree, equality_operators, ARRAYSIZE(equality_operators), false, false);

		if (operator_mask & OP_BITWISE_AND)
			transform_operators_recursive(&tree, bitwise_and_operators, ARRAYSIZE(bitwise_and_operators), false, false);

		if (operator_mask & OP_BITWISE_XOR)
			transform_operators_recursive(&tree, bitwise_xor_operators, ARRAYSIZE(bitwise_xor_operators), false, false);

		if (operator_mask & OP_BITWISE_OR)
			transform_operators_recursive(&tree, bitwise_or_operators, ARRAYSIZE(bitwise_or_operators), false, false);

		if (operator_mask & OP_AND)
			transform_operators_recursive(&tree, and_operators, ARRAYSIZE(and_operators), false, false);

		if (operator_mask & OP_OR)
			transform_operators_recursive(&tree, or_operators, ARRAYSIZE(or_operators), false, false);

		return tree.finalise();
	} catch (const CommandListSyntaxError &e) {
		if (!resolve)
			return nullptr;
		LogOverlay(LOG_WARNING_MONOSPACE,
				"Syntax Error: %S\n"
				"              %*s: %S\n",
				expression->c_str(), (int)e.pos+1, "^", e.msg.c_str());
		return nullptr;
	}
}

std::shared_ptr<CommandListEvaluatable> CommandListExpression::parse_unbound(const wstring &expression)
{
	return parse_expression(&expression, nullptr, nullptr, false);
}

bool CommandListExpression::parse(const wstring *expression, const wstring *ini_namespace, CommandListScope *scope)
{
	auto parsed = parse_expression(expression, ini_namespace, scope, true);
	if (!parsed)
		return false;
	evaluatable = std::move(parsed);
	log_syntax_tree(evaluatable, "Final syntax tree:\n");
	compile();
	return true;
}

// What evaluatable->evaluate() returns. Most of what an expression is made
// of is a number or a variable, which CommandListOperand::evaluate() returns
// as it is (given a state or a device, which it complains about the lack
// of first):
static inline float evaluate_operand_or_call(CommandListEvaluatable *evaluatable, CommandListState *state, HackerDevice *device)
{
	CommandListOperand *operand = evaluatable->as_operand;

	if (operand && (state || device)) {
		if (operand->type == ParamOverrideType::VALUE)
			return operand->val;
		if (operand->type == ParamOverrideType::VARIABLE)
			return *operand->var_ftarget;
	}
	return evaluatable->evaluate(state, device);
}

// The operators evaluate() applies by name rather than through the virtual
// call, each with the very function of its class:
enum FastOp : uint8_t {
	FAST_OP_NONE,
	FAST_OP_NOT,
	FAST_OP_NEGATE,
	FAST_OP_MULTIPLY,
	FAST_OP_DIVIDE,
	FAST_OP_MODULUS,
	FAST_OP_ADD,
	FAST_OP_SUBTRACT,
	FAST_OP_LESS,
	FAST_OP_LESS_EQUAL,
	FAST_OP_GREATER,
	FAST_OP_GREATER_EQUAL,
	FAST_OP_EQUAL,
	FAST_OP_NOT_EQUAL,
	FAST_OP_AND,
	FAST_OP_OR,
};

#define FAST_OPS(X) \
	X(FAST_OP_NOT, unary_not_operatorT) \
	X(FAST_OP_NEGATE, unary_negate_operatorT) \
	X(FAST_OP_MULTIPLY, multiplication_operatorT) \
	X(FAST_OP_DIVIDE, division_operatorT) \
	X(FAST_OP_MODULUS, modulus_operatorT) \
	X(FAST_OP_ADD, addition_operatorT) \
	X(FAST_OP_SUBTRACT, subtraction_operatorT) \
	X(FAST_OP_LESS, less_operatorT) \
	X(FAST_OP_LESS_EQUAL, less_equal_operatorT) \
	X(FAST_OP_GREATER, greater_operatorT) \
	X(FAST_OP_GREATER_EQUAL, greater_equal_operatorT) \
	X(FAST_OP_EQUAL, equality_operatorT) \
	X(FAST_OP_NOT_EQUAL, inequality_operatorT) \
	X(FAST_OP_AND, and_operatorT) \
	X(FAST_OP_OR, or_operatorT)

static uint8_t fast_op_of(CommandListOperator *op)
{
#define FAST_OP_OF(fast_op, type) if (typeid(*op) == typeid(type)) return fast_op;
	FAST_OPS(FAST_OP_OF)
#undef FAST_OP_OF
	return FAST_OP_NONE;
}

bool MaterialCondition::read(CommandListEvaluatable *node)
{
	auto *op = dynamic_cast<CommandListOperator*>(node);
	if (!op || !op->lhs || !op->rhs)
		return false;
	const auto operation = fast_op_of(op);
	if (operation == FAST_OP_AND)
		return read(op->lhs.get()) && read(op->rhs.get());
	if (operation != FAST_OP_EQUAL)
		return false;
	auto *left = op->lhs->as_operand;
	auto *right = op->rhs->as_operand;
	if (!left || !right)
		return false;
	if (left->type == ParamOverrideType::VALUE)
		std::swap(left, right);
	if (right->type != ParamOverrideType::VALUE || !(right->val > 0 && right->val <= D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT) || right->val != std::floor(right->val))
		return false;
	const auto &shader = left->shader_target;
	if (left->type == ParamOverrideType::SHADER && shader.shader_type == L'p' &&
	    shader.evaluation_mode == ShaderTargetEvaluationMode::DCL_CB_SIZE && cb == UINT_MAX) {
		const auto &arg = shader.member_args[0];
		if (arg.expression || arg.variable || !(arg.constant_value >= 0 && arg.constant_value < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT)
		    || arg.constant_value != std::floor(arg.constant_value))
			return false;
		cb = (unsigned)arg.constant_value;
		vectors = (unsigned)right->val;
		return true;
	}
	const auto &target = left->texture_filter_target;
	if (left->type != ParamOverrideType::TEXTURE || target.type != ResourceCopyTargetType::SHADER_RESOURCE ||
	    target.shader_type != L'p' || target.slot_expression || target.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE_FORMAT)
		return false;
	textures.push_back({target.slot, (DXGI_FORMAT)(unsigned)right->val});
	return true;
}

// A caller may save its textures before a separate command list classifies
// them, then bind and restore them after the call. Resolve once for that scope.
static void collect_material_conditions(CommandList &list)
{
	for (const auto &command : list.commands) {
		auto *branch = dynamic_cast<IfCommand*>(command.get());
		while (branch) {
			MaterialCondition condition;
			if (condition.read(branch->expression.evaluatable.get()) && condition.vectors && !condition.textures.empty()) {
				std::ranges::sort(condition.textures, {}, &MaterialCondition::Texture::slot);
				list.material_conditions.push_back(std::move(condition));
			}
			if (!branch->has_nested_else_if || !branch->false_commands_pre || branch->false_commands_pre->commands.size() != 1)
				break;
			branch = dynamic_cast<IfCommand*>(branch->false_commands_pre->commands.front().get());
		}
	}
}

static std::optional<PixelSlotMap> find_material_slots(CommandListState *state, const CommandList &list)
{
	auto *context = state->mHackerContext;
	const ShaderBindings *bindings = context->Dx12CurrentShaderBindings(L'p');
	if (!bindings || bindings->sampled.empty())
		return {};
	const auto &resources = bindings->resources;
	const auto &pixel = dx12_shim->shim_context->mState->stages[DX12_STAGE_PS];
	const bool vulkan = VkInDrawScope();
	const UINT modified = pixel.srv_mask[0] | pixel.srv_unbound[0];
	bool reusable = context->InDrawCommandLists(state->call_info);
	if (reusable) {
		for (const auto &cached : context->material_matches) {
			if (!(cached.inherited & modified) &&
			    (cached.list == &list || cached.list->material_conditions == list.material_conditions) &&
			    (vulkan || Dx12MaterialDescriptorsCurrent(cached.inherited)))
				return cached.slots;
		}
	}
	UINT inherited = 0;
	ResourceCopyTarget target;
	target.type = ResourceCopyTargetType::SHADER_RESOURCE;
	target.shader_type = L'p';
	auto format = [&](unsigned slot) -> DXGI_FORMAT {
		if (slot >= resources.size())
			return DXGI_FORMAT_UNKNOWN;
		if (slot < 32)
			inherited |= 1u << slot;
		else
			reusable = false;
		if (!pixel.srvs[slot]) {
			if (pixel.srv_unbound[slot / 32] & (1u << (slot % 32)))
				return DXGI_FORMAT_UNKNOWN;
			return vulkan ? VkScopeOriginalPixelFormat(slot) : Dx12ScopePixelFormat(slot);
		}
		target.slot = slot;
		const float value = target.GetResourceFormat(state);
		return value > 0 ? static_cast<DXGI_FORMAT>(value) : DXGI_FORMAT_UNKNOWN;
	};
	auto matches = [&](const MaterialCondition &condition, unsigned first) {
		for (const auto &texture : condition.textures) {
			if (format(first + texture.slot - condition.textures.front().slot) != texture.format)
				return false;
		}
		return true;
	};
	std::optional<PixelSlotMap> result;
	auto finish = [&](std::optional<PixelSlotMap> slots) {
		if (reusable && inherited && !(inherited & modified) && (vulkan || Dx12MaterialDescriptorsCurrent(inherited)))
			context->material_matches.push_back({&list, inherited, slots});
		return slots;
	};
	for (const auto &condition : list.material_conditions) {
		const auto &buffer = bindings->constant_buffers[condition.cb];
		if (buffer.size != condition.vectors)
			continue;
		const unsigned logical = condition.textures.front().slot;
		if (matches(condition, logical))
			return finish({});
		const unsigned required = condition.textures.back().slot - logical + 1;
		if (vulkan) {
			UINT candidates = 0;
			for (auto [first, length] : bindings->texture_ranges)
				if (first < 32 && first != logical && length >= required && resources[first].set == buffer.set)
					candidates |= 1u << first;
			VkScopePrefetchShaderResources(DX12_STAGE_PS, candidates & ~modified, !G->track_texture_subresources);
		}
		for (auto [first, length] : bindings->texture_ranges) {
			if (first == logical || length < required || resources[first].set != buffer.set || !matches(condition, first))
				continue;
			const unsigned count = buffer.set < 0 ? required : (std::min)(unsigned(length), unsigned(resources.size()) - logical);
			const PixelSlotMap slots{logical, first, count};
			if (result && *result != slots)
				return finish({});
			result = slots;
		}
	}
	return finish(result);
}

static std::optional<PixelSlotMap> match_material(CommandListState *state, const CommandList &list)
{
	auto result = find_material_slots(state, list);
	if (result) {
		for (const auto &cmd : list.commands) {
			if (!cmd->binds_known_slots || cmd->bound_shader_type != L'p' ||
			    cmd->bound_type != ResourceCopyTargetType::SHADER_RESOURCE)
				continue;
			for (unsigned i = 0; i < cmd->bound_slot_count; ++i) {
				const unsigned slot = cmd->bound_first_slot + i;
				if (slot - result->physical < result->count && result->resolve(slot) == slot)
					return PixelSlotMap{}; // Keep the nested classifier on the original slots too.
			}
		}
	}
	return result;
}

static __forceinline float apply_operator(const ExpressionStep &step, float lhs, float rhs)
{
	switch (step.fast_op) {
#define FAST_OP_CASE(fast_op, type) case fast_op: return static_cast<type*>(step.op)->type::evaluate(lhs, rhs);
		FAST_OPS(FAST_OP_CASE)
#undef FAST_OP_CASE
	}
	return step.op->evaluate(lhs, rhs);
}

static inline const float *expression_operand(const ExpressionStep &step)
{
	if (step.kind == ExpressionStep::Kind::VALUE)
		return &step.value;
	return step.kind == ExpressionStep::Kind::VARIABLE ? step.variable : nullptr;
}

// Deep enough for any expression written by hand; a deeper one is evaluated
// as a tree
const size_t MAX_EXPRESSION_STACK = 32;

// Appends the steps of the node, returns how deep the stack gets. The order is
// that of CommandListOperator::evaluate(), which evaluates the right hand
// side before the left as compiled.
static size_t compile_node(CommandListEvaluatable *node, std::vector<ExpressionStep> *steps)
{
	ExpressionStep step = {};
	size_t depth, lhs_depth;

	CommandListOperator *op = dynamic_cast<CommandListOperator*>(node);
	if (op && op->rhs) {
		depth = compile_node(op->rhs.get(), steps);
		if (op->lhs) {
			lhs_depth = compile_node(op->lhs.get(), steps);
			depth = max(depth, lhs_depth + 1);
		}
		step.kind = op->lhs ? ExpressionStep::Kind::BINARY : ExpressionStep::Kind::UNARY;
		step.fast_op = fast_op_of(op);
		step.op = op;
		steps->push_back(step);
		return depth;
	}

	// As evaluate_operand_or_call() does with a state or a device
	CommandListOperand *operand = node->as_operand;
	if (operand && operand->type == ParamOverrideType::VALUE) {
		step.kind = ExpressionStep::Kind::VALUE;
		step.value = operand->val;
	} else if (operand && operand->type == ParamOverrideType::VARIABLE) {
		step.kind = ExpressionStep::Kind::VARIABLE;
		step.variable = operand->var_ftarget;
	} else {
		step.kind = ExpressionStep::Kind::CALL;
		step.evaluatable = node;
	}
	steps->push_back(step);
	return 1;
}

void CommandListExpression::compile()
{
	steps.clear();
	if (!evaluatable)
		return;
	// A lone operand gains nothing from it
	if (evaluatable->as_operand)
		return;
	if (compile_node(evaluatable.get(), &steps) > MAX_EXPRESSION_STACK)
		steps.clear();
	steps.shrink_to_fit();
}

float CommandListExpression::evaluate(CommandListState *state, HackerDevice *device)
{
	// Without either, the operands complain the way they always have
	if (steps.empty() || !(state || device))
		return evaluate_operand_or_call(evaluatable.get(), state, device);

	auto operand = [&](const ExpressionStep &step) {
		if (const float *value = expression_operand(step))
			return *value;
		return step.evaluatable->evaluate(state, device);
	};
	if (steps.size() == 3 && steps[2].kind == ExpressionStep::Kind::BINARY) {
		const float right = operand(steps[0]);
		return apply_operator(steps[2], operand(steps[1]), right);
	}
	if (steps.size() == 2 && steps[1].kind == ExpressionStep::Kind::UNARY)
		return apply_operator(steps[1], std::numeric_limits<float>::quiet_NaN(), operand(steps[0]));

	float stack[MAX_EXPRESSION_STACK], lhs, rhs;
	size_t top = 0;
	for (const ExpressionStep &step : steps) {
		switch (step.kind) {
		case ExpressionStep::Kind::VALUE:
			stack[top++] = step.value;
			break;
		case ExpressionStep::Kind::VARIABLE:
			stack[top++] = *step.variable;
			break;
		case ExpressionStep::Kind::CALL:
			stack[top++] = step.evaluatable->evaluate(state, device);
			break;
		case ExpressionStep::Kind::UNARY:
			rhs = stack[--top];
			stack[top++] = apply_operator(step, std::numeric_limits<float>::quiet_NaN(), rhs);
			break;
		case ExpressionStep::Kind::BINARY:
			lhs = stack[--top];
			rhs = stack[--top];
			stack[top++] = apply_operator(step, lhs, rhs);
			break;
		}
	}
	return stack[0];
}

bool CommandListExpression::static_evaluate(float *ret, StaticEvaluation mode)
{
	return evaluatable->static_evaluate(ret, mode);
}

bool CommandListExpression::optimise(HackerDevice *device)
{
	std::shared_ptr<CommandListEvaluatable> replacement;
	bool ret;

	if (!evaluatable) {
		LogOverlay(LOG_DIRE, "BUG: Non-evaluatable expression, please report this and provide your d3dx.ini\n");
		evaluatable = std::make_shared<CommandListOperand>(0, L"<BUG>");
		compile();
		return false;
	}

	ret = evaluatable->optimise(device, &replacement);

	if (replacement)
		evaluatable = replacement;

	compile();
	return ret;
}

// Finalises the syntax trees in the operator into evaluatable operands,
// thereby making this operator also evaluatable.
std::shared_ptr<CommandListEvaluatable> CommandListOperator::finalise()
{
	auto lhs_finalisable = dynamic_pointer_cast<CommandListFinalisable>(lhs_tree);
	auto rhs_finalisable = dynamic_pointer_cast<CommandListFinalisable>(rhs_tree);
	auto lhs_evaluatable = dynamic_pointer_cast<CommandListEvaluatable>(lhs_tree);
	auto rhs_evaluatable = dynamic_pointer_cast<CommandListEvaluatable>(rhs_tree);

	if (lhs || rhs) {
		LogInfo("BUG: Attempted to finalise already final operator\n");
		throw CommandListSyntaxError(L"BUG", token_pos);
	}

	if (lhs_tree) { // Binary operators only
		if (!lhs && lhs_finalisable)
			lhs = lhs_finalisable->finalise();
		if (!lhs && lhs_evaluatable)
			lhs = lhs_evaluatable;
		if (!lhs)
			throw CommandListSyntaxError(L"BUG: LHS operand invalid", token_pos);
		lhs_tree = nullptr;
	}

	if (!rhs && rhs_finalisable)
		rhs = rhs_finalisable->finalise();
	if (!rhs && rhs_evaluatable)
		rhs = rhs_evaluatable;
	if (!rhs)
		throw CommandListSyntaxError(L"BUG: RHS operand invalid", token_pos);
	rhs_tree = nullptr;

	// Can't return "this", because that is an unmanaged version of the
	// pointer which is already managed elsewhere - if we were to create a
	// new managed pointer from that, we would have undefined behaviour.
	// Instead we just return nullptr to signify that this node does not
	// need to be replaced.
	return nullptr;
}

// Recursively finalises every node in the syntax tree. If the expression is
// valid the tree should be left with a single evaluatable node, which will be
// returned to the caller so that it can replace this tree with just the node.
// Throws a syntax error if the finalised nodes are not right.
std::shared_ptr<CommandListEvaluatable> CommandListSyntaxTree::finalise()
{
	std::shared_ptr<CommandListFinalisable> finalisable;
	std::shared_ptr<CommandListEvaluatable> evaluatable;
	std::shared_ptr<CommandListToken> token;
	Tokens::iterator i;

	for (i = tokens.begin(); i != tokens.end(); i++) {
		finalisable = dynamic_pointer_cast<CommandListFinalisable>(*i);
		if (finalisable) {
			evaluatable = finalisable->finalise();
			if (evaluatable) {
				// A recursive syntax tree has been finalised
				// and we replace it with its sole evaluatable
				// contents:
				token = dynamic_pointer_cast<CommandListToken>(evaluatable);
				if (!token) {
					LogInfo("BUG: finalised token did not cast back\n");
					throw CommandListSyntaxError(L"BUG", token_pos);
				}
				i = tokens.erase(i);
				i = tokens.insert(i, std::move(token));
			}
		}
	}

	// A finalised syntax tree should be reduced to a single evaluatable
	// operator/operand, which we pass back up the stack to replace this
	// tree
	if (tokens.empty())
		throw CommandListSyntaxError(L"Empty expression", 0);

	if (tokens.size() > 1)
		throw CommandListSyntaxError(L"Unexpected", tokens[1]->token_pos);

	evaluatable = dynamic_pointer_cast<CommandListEvaluatable>(tokens[0]);
	if (!evaluatable)
		throw CommandListSyntaxError(L"Non-evaluatable", tokens[0]->token_pos);

	return evaluatable;
}

CommandListSyntaxTree::Walk CommandListSyntaxTree::walk()
{
	Walk ret;
	std::shared_ptr<CommandListWalkable> inner;
	Tokens::iterator i;

	for (i = tokens.begin(); i != tokens.end(); i++) {
		inner = dynamic_pointer_cast<CommandListWalkable>(*i);
		if (inner)
			ret.push_back(std::move(inner));
	}

	return ret;
}

float CommandListOperator::evaluate(CommandListState *state, HackerDevice *device)
{
	if (lhs) // Binary operator
		return evaluate(evaluate_operand_or_call(lhs.get(), state, device), evaluate_operand_or_call(rhs.get(), state, device));
	return evaluate(std::numeric_limits<float>::quiet_NaN(), evaluate_operand_or_call(rhs.get(), state, device));
}

bool CommandListOperator::static_evaluate(float *ret, StaticEvaluation mode)
{
	float lhs_static = std::numeric_limits<float>::quiet_NaN(), rhs_static;
	bool is_static;

	// Folding random() would reuse one sample across command executions.
	if (mode == StaticEvaluation::CONSTANT && !is_deterministic_operator(this))
		return false;

	is_static = rhs->static_evaluate(&rhs_static, mode);
	if (lhs) // Binary operator
		is_static = lhs->static_evaluate(&lhs_static, mode) && is_static;

	if (is_static) {
		if (ret)
			*ret = evaluate(lhs_static, rhs_static);
		return true;
	}

	return false;
}

bool CommandListOperator::optimise(HackerDevice *device, std::shared_ptr<CommandListEvaluatable> *replacement)
{
	std::shared_ptr<CommandListEvaluatable> lhs_replacement;
	std::shared_ptr<CommandListEvaluatable> rhs_replacement;
	shared_ptr<CommandListOperand> operand;
	bool making_progress = false;
	float static_val;
	wstring static_val_str;

	if (lhs)
		making_progress = lhs->optimise(device, &lhs_replacement) || making_progress;
	if (rhs)
		making_progress = rhs->optimise(device, &rhs_replacement) || making_progress;

	if (lhs_replacement)
		lhs = lhs_replacement;
	if (rhs_replacement)
		rhs = rhs_replacement;

	if (!static_evaluate(&static_val))
		return making_progress;

	// FIXME: Pretty print rather than dumping syntax tree
	LogInfoNoNL("Statically evaluated \"");
	_log_token(dynamic_cast<CommandListToken*>(this));
	LogInfo("\" as %f\n", static_val);
	static_val_str = std::to_wstring(static_val);

	operand = make_shared<CommandListOperand>(token_pos, static_val_str.c_str());
	operand->type = ParamOverrideType::VALUE;
	operand->val = static_val;
	*replacement = dynamic_pointer_cast<CommandListEvaluatable>(operand);
	return true;
}

#pragma endregion CommandListExpressions


#pragma region VariablesAndIniParams

CommandListSyntaxTree::Walk CommandListOperator::walk()
{
	Walk ret;
	std::shared_ptr<CommandListWalkable> lhs;
	std::shared_ptr<CommandListWalkable> rhs;

	lhs = dynamic_pointer_cast<CommandListWalkable>(lhs_tree);
	rhs = dynamic_pointer_cast<CommandListWalkable>(rhs_tree);

	if (lhs)
		ret.push_back(std::move(lhs));
	if (rhs)
		ret.push_back(std::move(rhs));

	return ret;
}

static float &writable_ini_param(int index, float DirectX::XMFLOAT4::*component)
{
	if (param_keep_log && presentation_owned_depth)
		param_keep_log->emplace_back(index, component);
	return G->iniParams[index].*component;
}

void ParamOverride::run(CommandListState *state)
{
	float *dest = &writable_ini_param(param_idx, param_component);
	float orig = *dest;

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	*dest = expression.evaluate(state);

	if (G->analyse_frame || gLogVerbosity >= LogVerbosity::DEBUG)
		COMMAND_LIST_LOG(state, "  ini param override = %s\n", log_float(*dest).c_str());

	state->update_params |= (*dest != orig);
}

void VariableAssignment::run(CommandListState *state)
{
	float orig = var->fval;

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	LogVariableWrite(&var->fval);
	var->fval = expression.evaluate(state);
	if (G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Assign(var->fval);

	if (G->analyse_frame || gLogVerbosity >= LogVerbosity::DEBUG)
		COMMAND_LIST_LOG(state, "  = %s\n", log_float(var->fval).c_str());

	if ((var->flags & VariableFlags::PERSIST) && var->fval != orig)
		G->user_config_dirty = true;
}

bool AssignmentCommand::optimise(HackerDevice *device)
{
	return expression.optimise(device);
}

static bool operand_allowed_in_context(ParamOverrideType type, CommandListScope *scope)
{
	if (scope)
		return true;

	// List of operand types allowed outside of a command list, e.g. in a
	// [Key] / [Preset] section
	switch (type) {
		case ParamOverrideType::VALUE:
		case ParamOverrideType::INI_PARAM:
		case ParamOverrideType::VARIABLE:
		case ParamOverrideType::RES_WIDTH:
		case ParamOverrideType::RES_HEIGHT:
		case ParamOverrideType::TIME:
		case ParamOverrideType::FRAME_NUMBER:
		case ParamOverrideType::HUNTING:
		case ParamOverrideType::EFFECTIVE_DPI:
		case ParamOverrideType::SLI:
		case ParamOverrideType::STEREO_ACTIVE:
		case ParamOverrideType::STEREO_AVAILABLE:
		case ParamOverrideType::DX12:
		case ParamOverrideType::DLL_GAME_TARGETS:
		case ParamOverrideType::DLL_GAME_TEXTURE_COPY:
		case ParamOverrideType::DLL_SAMPLER_SLOTS:
			return true;
	}
	return false;
}

bool valid_variable_name(const wstring &name)
{
	if (name.length() < 2)
		return false;

	// Variable names begin with a $
	if (name[0] != L'$')
		return false;

	// First character must be a letter or underscore ($1, $2, etc reserved for future arguments):
	if ((name[1] < L'a' || name[1] > L'z') && name[1] != L'_')
		return false;

	// Subsequent characters must be in this list:
	return (name.find_first_not_of(L"abcdefghijklmnopqrstuvwxyz_0123456789", 2) == wstring::npos);
}

bool parse_command_list_var_name(const wstring &name, const wstring *ini_namespace, CommandListVariable **target)
{
	CommandListVariables::iterator var = command_list_globals.end();

	if (name.length() < 2 || name[0] != L'$')
		return false;

	// We need value in lower case so our keys will be consistent in the
	// unordered_map. ParseCommandList will have already done this, but the
	// Key/Preset parsing code will not have, and rather than require it to
	// we do it here:
	wstring low_name(name);

	for (wchar_t& c : low_name)
		c = ascii_tolower(c);

	if (!ini_namespace->empty())
		var = command_list_globals.find(get_namespaced_var_name_lower(low_name, ini_namespace));

	if (var == command_list_globals.end())
		var = command_list_globals.find(low_name);

	if (var != command_list_globals.end()) {
		*target = &var->second;
		return true;
	}

	// d3dx_user.ini may refer to persistent variables by the path of the
	// declaring ini file instead of its namespace (see persistent_variable_key).
	// Both keys are accepted regardless of the current setting so that
	// switching it migrates the saved values either way.
	if (*ini_namespace == G->user_config) {
		auto path_var = persistent_variable_path_keys.find(low_name);
		if (path_var != persistent_variable_path_keys.end()) {
			*target = path_var->second;
			return true;
		}
	}

	return false;
}

bool CommandListOperand::parse_float(std::wstring_view operand, const wstring* ini_namespace, CommandListScope* scope, size_t& out_length)
{
	if (ParseFloatToken(operand, val, out_length))
	{
		type = ParamOverrideType::VALUE;
		return operand_allowed_in_context(type, scope);
	}
	return false;
}

bool CommandListOperand::parse_ini_param(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	if (ParseIniParamName(operand->c_str(), &param_idx, &param_component)) {
		type = ParamOverrideType::INI_PARAM;
		// Reserve space in IniParams for this variable:
		G->iniParamsReserved = max(G->iniParamsReserved, param_idx + 1);
		return operand_allowed_in_context(type, scope);
	}
	return false;
}

bool CommandListOperand::parse_variable(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	CommandListVariable* var = nullptr;

	if (find_local_variable(*operand, scope, &var) ||
		parse_command_list_var_name(*operand, ini_namespace, &var)) {
		type = ParamOverrideType::VARIABLE;
		var_ftarget = &var->fval;
		return operand_allowed_in_context(type, scope);
	}
	return false;
}

bool CommandListOperand::parse_slot(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	int ret;
	ret = texture_filter_target.ParseTarget(operand->c_str(), true, ini_namespace, scope, false);
	if (ret) {
		type = ParamOverrideType::TEXTURE;
		return operand_allowed_in_context(type, scope);
	}
	return false;
}

bool CommandListOperand::parse_target(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	int ret;
	ret = texture_filter_target.ParseTarget(operand->c_str(), true, ini_namespace, scope);
	if (ret) {
		type = ParamOverrideType::TEXTURE;
		return operand_allowed_in_context(type, scope);
	}
	return false;
}

bool CommandListOperand::parse_shader(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	if (!shader_target.ParseTarget(operand->c_str(), true, ini_namespace, scope))
		return false;
	type = ParamOverrideType::SHADER;
	if (!operand_allowed_in_context(type, scope))
		return false;

	const auto mode = shader_target.evaluation_mode;
	Dx12ShaderStage stage;
	if ((mode == ShaderTargetEvaluationMode::DCL_CB_TYPE || mode == ShaderTargetEvaluationMode::DCL_CB_SIZE ||
	     mode == ShaderTargetEvaluationMode::DCL_SRV_SAMPLED || mode == ShaderTargetEvaluationMode::SAMPLE_BIAS ||
	     mode == ShaderTargetEvaluationMode::SAMPLE_BIAS_RUN || mode == ShaderTargetEvaluationMode::SAMPLE_AFTER_DISCARD ||
	     mode == ShaderTargetEvaluationMode::SAMPLE_IDENTITY || mode == ShaderTargetEvaluationMode::BRANCH_PAIR ||
	     mode == ShaderTargetEvaluationMode::OUTPUT_SAMPLE || mode == ShaderTargetEvaluationMode::DISCARD_COUNT ||
	     mode == ShaderTargetEvaluationMode::SAMPLE_COUNT || mode == ShaderTargetEvaluationMode::MATERIAL_PASS) && Dx12ShaderStageFromType(shader_target.shader_type, &stage))
		G->pending_dxil_access_stages |= 1u << stage;
	return true;
}

bool CommandListOperand::parse_resource_filter(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	int ret;
	ret = filter_target.ParseTarget(operand->c_str(), true, ini_namespace, scope);
	if (ret) {
		type = ParamOverrideType::RESOURCE_FILTER;
		return operand_allowed_in_context(type, scope);
	}
	return false;
}

bool CommandListOperand::parse_scissor(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	int len1 = 0;
	int ret = swscanf_s(operand->c_str(), L"scissor%u_%n", &scissor, &len1);
	if (ret == 1 && scissor < D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE) {
		if (!wcscmp(operand->c_str() + len1, L"left"))
			type = ParamOverrideType::SCISSOR_LEFT;
		else if (!wcscmp(operand->c_str() + len1, L"top"))
			type = ParamOverrideType::SCISSOR_TOP;
		else if (!wcscmp(operand->c_str() + len1, L"right"))
			type = ParamOverrideType::SCISSOR_RIGHT;
		else if (!wcscmp(operand->c_str() + len1, L"bottom"))
			type = ParamOverrideType::SCISSOR_BOTTOM;
		else
			return false;
		return operand_allowed_in_context(type, scope);
	}
	return false;
}

bool CommandListOperand::parse_ini_keywords(const wstring* operand, const wstring* ini_namespace, CommandListScope* scope)
{
	if (operand->size() >= 14 && !wcsncmp(operand->c_str(), L"dxgi_format_", 12))
	{
		val = (float)ParseFormatString(operand->c_str(), false);

		if (val == -1.0f)
			return false;

		type = ParamOverrideType::VALUE;
	}
	else if (operand->size() >= 18 && !wcsncmp(operand->c_str(), L"d3d11_bind_", 11))
	{
		CustomResourceBindFlags flags = lookup_enum_val<const wchar_t*, CustomResourceBindFlags>(
			CustomResourceBindFlagNames, operand->c_str() + 11, CustomResourceBindFlags::INVALID);

		if (flags == CustomResourceBindFlags::INVALID)
			return false;

		val = (float)flags;
		type = ParamOverrideType::VALUE;
	}
	else
	{
		type = lookup_enum_val<const wchar_t*, ParamOverrideType>(ParamOverrideTypeNames, operand->c_str(), ParamOverrideType::INVALID);
	}

	if (type != ParamOverrideType::INVALID)
		return operand_allowed_in_context(type, scope);

	return false;
}

// Parse IniParams overrides, in forms such as
// x = 0.3 (set parameter to specific value, e.g. for shader partner filtering)
// y2 = ps-t0 (use parameter for texture filtering based on texture slot of shader type)
// z3 = rt_width / rt_height (set parameter to render target width/height)
// w4 = res_width / res_height (set parameter to resolution width/height)
bool ParseCommandListIniParamOverride(const wchar_t *section,
		const wchar_t *key, wstring *val, CommandList *command_list,
		const wstring *ini_namespace)
{
	ParamOverride *param = new ParamOverride();

	if (!ParseIniParamName(key, &param->param_idx, &param->param_component))
		goto bail;

	if (!param->expression.parse(val, ini_namespace, command_list->scope))
		goto bail;

	// Reserve space in IniParams for this variable:
	G->iniParamsReserved = max(G->iniParamsReserved, param->param_idx + 1);

	param->ini_line = L"[" + wstring(section) + L"] " + wstring(key) + L" = " + *val;
	command_list->commands.push_back(std::shared_ptr<CommandListCommand>(param));
	return true;
bail:
	delete param;
	return false;
}

bool ParseCommandListVariableAssignment(const wchar_t *section,
		const wchar_t *key, wstring *val, const wstring *raw_line,
		CommandList *command_list, CommandList *pre_command_list, CommandList *post_command_list,
		const wstring *ini_namespace)
{
	wstring line = key;

	// Declaration without assignment?
	if (line.empty() && raw_line)
		line = *raw_line;

	bool declare_local = !line.compare(0, 5, L"local");

	if (!declare_local && line[0] != L'$')
		return false;

	CommandArgumentReader args(L"variable_assignment", line, section, ini_namespace, pre_command_list->scope);

	wstring name;

	if (declare_local)
	{
		if (!args.GetToken(&name))
			return args.Fail();

		if (!args.ConsumeSeparator(SeparatorMode::Space))
			return args.Fail();

		if (!args.PeekToken(&name, CommandArgumentReader::PeekMode::Argument))
			return args.Fail();

		// Local variables are shared between pre and post command lists.
		if (!declare_local_variable(section, name, pre_command_list, ini_namespace))
			return false;

		// Declaration without assignment?
		if (val->empty())
			return true;
	}
	else
	{
		if (!args.PeekToken(&name, CommandArgumentReader::PeekMode::Argument))
			return args.Fail();
	}

	// Skip variable pool (e.g. `$PoolFoo[0]`).
	if (name.back() == L']')
		return false;

	CommandListVariable* var = nullptr;

	bool loading_user_config = *ini_namespace == G->user_config;

	// Persistent user config may only assign variables that are still persistent.
	// Treat variables that lost the "persist" flag since the previous config load
	// as unknown so their stale values can be handled by HandleUnknownPersistentSettings().
	if (!args.GetVariable(var, false, CommandArgumentReader::PeekMode::Argument)
		|| (loading_user_config && !(var->flags & VariableFlags::PERSIST)))
	{
		// Remember unrecognized persistent variable.
		if (loading_user_config)
		{
			float value;
			size_t len;
			if (ParseFloatToken(*val, value, len))
				RegisterUnknownSetting(name.c_str(), value);
		}

		// Report only "locked" variable error for now to avoid `d3dx_user.ini` error spam.
		// TODO: Refactor syntax parsing errors reporting.
		if (var && var->flags & VariableFlags::LOCKED)
			return args.Fail();
		else
			return false;
	}

	VariableAssignment* command = new VariableAssignment();

	command->var = var;

	if (!command->expression.parse(val, ini_namespace, command_list->scope))
		goto bail;

	if (declare_local && command_list == pre_command_list)
		var->flags |= VariableFlags::LOCAL_PRE_INITIALIZER;

	command->ini_line = L"[" + wstring(section) + L"] " + line + L" = " + *val;
	command_list->commands.push_back(std::shared_ptr<CommandListCommand>(command));
	return true;

bail:
	delete command;
	return false;
}

#pragma endregion VariablesAndIniParams


#pragma region ResourcePool

ResourcePool::~ResourcePool()
{
	ResourcePoolCache::iterator i;

	for (i = cache.begin(); i != cache.end(); i++) {
		if (i->second.first)
			i->second.first->Release();
	}
	cache.clear();
}

void ResourcePool::emplace(uint32_t hash, ID3D11Resource *resource, ID3D11Device *device)
{
	if (resource)
		resource->AddRef();
	cache.emplace(hash, pair<ID3D11Resource*, ID3D11Device*>{resource, device});
}

template <typename ResourceType,
	 typename DescType,
	HRESULT (__stdcall ID3D11Device::*CreateResource)(THIS_
	      const DescType *pDesc,
	      const D3D11_SUBRESOURCE_DATA *pInitialData,
	      ResourceType **ppTexture)
	>
static ResourceType* GetResourceFromPool(
		wstring *ini_line,
		ResourceType *src_resource,
		ResourceType *dst_resource,
		ResourcePool *resource_pool,
		CommandListState *state,
		DescType *desc)
{
	ResourceType *resource = NULL;
	DescType old_desc;
	uint32_t hash;
	size_t size;
	HRESULT hr;
	ResourcePoolCache::iterator pool_i;
	ID3D11Device *old_device = NULL;

	// We don't want to use the CalTexture2D/3DDescHash functions because
	// the resolution override could produce the same hash for distinct
	// texture descriptions. This hash isn't exposed to the user, so
	// doesn't matter what we use - just has to be fast.
	hash = crc32c_hw(0, desc, sizeof(DescType));

	pool_i = Profiling::lookup_map(resource_pool->cache, hash, &Profiling::resource_pool_lookup_overhead);
	if (pool_i != resource_pool->cache.end()) {
		resource = (ResourceType*)pool_i->second.first;
		old_device = pool_i->second.second;
		if (!resource)
			return NULL;

		if (old_device == state->mOrigDevice1) {
			if (resource == dst_resource)
				return NULL;

			LogDebug("Switching cached resource %S\n", ini_line->c_str());
			Profiling::resource_pool_swaps++;
			resource->AddRef();
			return resource;
		}

		LogInfo("Device mismatch, discarding %S from resource pool\n", ini_line->c_str());
		resource_pool->cache.erase(pool_i);
		resource->Release();
	}

	LogInfo("Creating cached resource %S\n", ini_line->c_str());
	Profiling::resources_created++;
	Profiling::Spike::Scope spike(Profiling::Spike::MOD_RESOURCE_ON_USE, ini_line->c_str());

	hr = (state->mOrigDevice1->*CreateResource)(desc, NULL, &resource);
	if (FAILED(hr)) {
		LogInfo("Resource copy failed %S: 0x%x\n", ini_line->c_str(), hr);
		LogResourceDesc(desc);
		src_resource->GetDesc(&old_desc);
		LogInfo("Original resource was:\n");
		LogResourceDesc(&old_desc);

		// Prevent further attempts:
		resource_pool->emplace(hash, NULL, NULL);

		return NULL;
	}
	resource_pool->emplace(hash, resource, state->mOrigDevice1);
	TrackResourceAllocation(resource, ResourceOrigin::Copy);
	size = resource_pool->cache.size();
	if (size > 1)
		LogInfo("  NOTICE: cache now contains %Ii resources\n", size);

	LogDebugResourceDesc(desc);
	return resource;
}

#pragma endregion ResourcePool


#pragma region ResourceFilter

ResourceFilter* ResourceFilter::ResolveFilter()
{
	return source_filter ? source_filter->ResolveFilter() : this;
}

bool ResourceFilter::SetSource(ResourceFilter* src)
{
	if (src == source_filter)
		return true;

	if (!src)
	{
		source_filter = nullptr;
		return true;
	}

	ResourceFilter* root = src->ResolveFilter();

	// Prevent self-reference.
	if (root == this) {
		LogOverlayW(LOG_NOTICE, L"Ignoring cyclic filter reference `%ls` <=> `%ls`\n",
			name.c_str(), src->name.c_str());
		return false;
	}

	source_filter = root;
	return true;
}

void ResourceFilter::CopyMetadataFrom(const ResourceFilter& src)
{
	is_empty = src.is_empty;

	match_fingerprint = src.match_fingerprint;
	match_distance = src.match_distance;
	match_dhash = src.match_dhash;
	match_format = src.match_format;
	match_confidence = src.match_confidence;
}

IniParserResult ResourceFilterTarget::ParseTargetPrefix(const wchar_t*& target, size_t& length)
{
	switch (target[0]) {
	case L'@':
		evaluation_mode = ResourceFilterTargetEvaluationMode::FILTER_IDENTITY;
		target++;
		length--;
		return IniParserResult::TOKEN_FOUND;
	}
	return IniParserResult::TOKEN_NOT_FOUND;
}

IniParserResult ResourceFilterTarget::ParseTargetMember(
	const wchar_t*& target, size_t& length, wstring& temp_target, const wstring* ini_namespace, CommandListScope* scope
)
{
	//LogInfo("ResourceFilterTarget::ParseTargetMember: target=%ls, length=%d\n", target, length);

	if (length < 15) // Smallest possible match is "filtera->format".
		return IniParserResult::TOKEN_NOT_FOUND;

	static constexpr MemberInfo members[] = {
		{ L"->format",      8, ResourceFilterTargetEvaluationMode::FORMAT },
		{ L"->confidence", 12, ResourceFilterTargetEvaluationMode::CONFIDENCE },
	};

	return SyntaxTarget::ParseTargetMember(members, target, length, temp_target, evaluation_mode, ini_namespace, scope);
}

bool ResourceFilterTarget::ParseTarget(const wchar_t* target, bool is_source, const wstring* ini_namespace, CommandListScope* scope)
{
	IniParserResult ret;
	std::wstring temp_target;

	filter = nullptr;

	if (!target)
		return false;

	size_t length = wcslen(target);

	if (length == 4 && is_source && !_wcsnicmp(target, L"null", 4))
	{
		type = ResourceFilterTargetType::EMPTY;
		return true;
	}

	// Consume an optional target prefix (`@`).
	ret = ParseTargetPrefix(target, length);
	//LogInfo("ParseTarget: %d at ParseTargetPrefix\n", ret);
	if (ret == IniParserResult::SYNTAX_ERROR)
		return false;

	// Target must start with "filter".
	if (length < 7 || _wcsnicmp(target, L"filter", 6))
		return false;

	// Consume an optional member suffix. Not compatible with identity prefix.
	if (evaluation_mode != ResourceFilterTargetEvaluationMode::FILTER_IDENTITY)
	{
		ret = ParseTargetMember(target, length, temp_target, ini_namespace, scope);
		//LogInfo("ParseTarget: %d at ParseTargetMember\n", ret);
		if (ret == IniParserResult::SYNTAX_ERROR)
			return false;
	}

	wstring filter_id(target);
	wstring namespaced_section;

	ResourceFilters::iterator resource_filter = resourceFilters.end();
	if (get_namespaced_section_name_lower(&filter_id, ini_namespace, &namespaced_section))
		resource_filter = resourceFilters.find(namespaced_section);
	if (resource_filter == resourceFilters.end())
		resource_filter = resourceFilters.find(filter_id);
	if (resource_filter == resourceFilters.end())
		return false;

	filter = &resource_filter->second;

	type = ResourceFilterTargetType::FILTER;

	return true;
}

float ResourceFilterTarget::GetFilterId(CommandListState* state)
{
	ResourceFilter* resource_filter = GetFilter();

	if (!resource_filter || resource_filter->is_empty)
		return 0.0f;

	// Hash 64-bit pointer to mix bits
	uint64_t hash = HashPointer(resource_filter);

	// Encode 64-bit hash as float30 to preserve as much precision as possible at low cost.
	return EncodeFloat30((uint32_t)hash);
}

#pragma endregion ResourceFilter


#pragma endregion ResourceFilterTargetDirective

void ResourceFilterCopyOperation::CopyFilterToFilter(CommandListState* state)
{
	// Operation enters "failed" state when recursively resolved SRC root is DST.
	// It allows to bail on cyclic reference to avoid runtime overhead from warnings spam.
	if (failed_root) {
		if (src.filter && failed_root != src.filter->ResolveFilter())
			failed_root = nullptr;  // Recover from "failed" state if SRC root changed.
		else
			return;
	}

	if (options & ResourceCopyOptions::COPY_MASK)
	{
		if (options & ResourceCopyOptions::COPY) {
			COMMAND_LIST_LOG(state, "  copying filter fields\n");
			dst.filter->CopyMetadataFrom(*src.filter);
		}
	}
	else {
		COMMAND_LIST_LOG(state, "  copying filter by reference\n");
		if (!dst.filter->SetSource(src.filter)) {
			// Cyclic reference encountered. Enter "failed" state.
			failed_root = src.filter->ResolveFilter();
		}
	}
}

void ResourceFilterCopyOperation::run(CommandListState* state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	switch (src.type)
	{
	case ResourceFilterTargetType::FILTER:
		CopyFilterToFilter(state);
		return;

	case ResourceFilterTargetType::EMPTY:
		// Reset filter proxy state.
		dst.filter->SetSource(nullptr);
		return;
	}
}

static bool parse_filter_target_copy_source(
	const wchar_t* section, const wstring& val, ResourceFilterTarget& src, ResourceCopyOptions& options,
	CommandList* command_list, const wstring* ini_namespace, const wchar_t* key
)
{
	wstring token;
	ResourceCopyOptions option;
	bool src_found = false;
	size_t unknown_token_count = 0;

	CommandArgumentReader args(L"filter_copy", val, section, ini_namespace, command_list->scope);

	while (args.PeekToken(&token))
	{
		if (args.GetEnum(ResourceCopyOptionNames, ResourceCopyOptions::INVALID, &option))
		{
			options |= option;
			continue;
		}

		if (!src_found && args.GetFilter(&src, true, CommandArgumentReader::PeekMode::Token, true))
		{
			src_found = true;
			continue;
		}

		args.ConsumeToken();

		if (!args.Finished())
		{
			if (!args.ConsumeSeparator(SeparatorMode::Space))
				return args.Fail();
		}

		unknown_token_count++;

		if (unknown_token_count > 1 && !args.Finished())
		{
			LogOverlayW(LOG_WARNING, L"WARNING: Unknown option: %ls\n", token.c_str());
			options |= ResourceCopyOptions::UNKNOWN;
		}
	}

	if (options & ResourceCopyOptions::UNKNOWN) {
		LogOverlayW(LOG_WARNING, L"Filter copy source contains invalid options: \"%ls = %ls\"\n - [%ls] @ [%ls]\n",
			key, val.c_str(), section, ini_namespace->c_str());
	}

	return src_found;
}

static CommandListCommand* parse_resource_filter_copy_operation(
	const wchar_t* section, ResourceFilterTarget& dst, ResourceFilterTarget& src, ResourceCopyOptions options, CommandList* command_list, const wstring* ini_namespace
)
{
	// DST must be non-evaluatable filter target.
	if (dst.type != ResourceFilterTargetType::FILTER || dst.evaluation_mode != ResourceFilterTargetEvaluationMode::INVALID)
		return nullptr;

	// SRC must be non-evaluatable filter target or empty target.
	if (src.type == ResourceFilterTargetType::INVALID || src.evaluation_mode != ResourceFilterTargetEvaluationMode::INVALID)
		return nullptr;

	if (!(options & ResourceCopyOptions::REFERENCE) && (options & ResourceCopyOptions::COPY_TYPE_MASK)) {
		const wchar_t* src_name = src.filter ? src.filter->name.c_str() : L"null";
		if (options & ResourceCopyOptions::COPY)
			LogOverlayW(LOG_WARNING, L"WIP: Filter `copy` is not supported (`%ls = copy %ls`)\n - [%ls] @ [%ls]\n",
				dst.filter->name.c_str(), src_name, section, ini_namespace->c_str());
		else if (options & ResourceCopyOptions::COPY_DESC)
			LogOverlayW(LOG_WARNING, L"WIP: Filter `copy_desc` is not supported (`%ls = copy_desc %ls`)\n - [%ls] @ [%ls]\n",
				dst.filter->name.c_str(), src_name, section, ini_namespace->c_str());
		return nullptr;
	}
	else
	{
		options |= ResourceCopyOptions::REFERENCE;
	}

	ResourceFilterCopyOperation* operation = new ResourceFilterCopyOperation();

	operation->src = std::move(src);
	operation->dst = std::move(dst);
	operation->options = options;

	return operation;
}

bool ParseCommandListResourceFilterTargetDirective(
	const wchar_t* section, const wchar_t* key, wstring* val, CommandList* command_list, const wstring* ini_namespace
)
{
	//LogInfo("Parsing ParseResourceFilterTargetDirective: `%ls = %ls`\n", key, val->c_str());

	ResourceFilterTarget dst = ResourceFilterTarget();

	if (!dst.ParseTarget(key, false, ini_namespace, command_list->scope))
		return false;

	CommandListCommand* operation = nullptr;

	ResourceCopyOptions options = ResourceCopyOptions::INVALID;
	ResourceFilterTarget src = ResourceFilterTarget();

	if (!parse_filter_target_copy_source(section, *val, src, options, command_list, ini_namespace, key))
		return false;

	// 1. Copy NULL to Filter (reset filter proxy mode).
	//   FilterFoo = null
	// 2. Copy Filter To Filter
	//   FilterFoo = copy FilterFoo
	//   FilterFoo = ref FilterFoo
	operation = parse_resource_filter_copy_operation(section, dst, src, options, command_list, ini_namespace);

	if (operation == nullptr)
		return false;

	//LogInfo("Parsed ParseResourceFilterTargetDirective: `%ls = %ls`\n", key, val->c_str());

	operation->ini_line = L"[" + wstring(section) + L"] " + wstring(key) + L" = " + *val;
	command_list->commands.push_back(std::shared_ptr<CommandListCommand>(operation));

	return true;
}

#pragma endregion ResourceFilterTargetDirective


#pragma region CustomResource

CustomSamplerState::CustomSamplerState()
{
	memset(&desc, 0, sizeof(desc));
	desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	desc.MaxAnisotropy = 1;
	desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
	desc.MaxLOD = D3D11_FLOAT32_MAX;
}

CustomSamplerState::~CustomSamplerState()
{
	if (state)
		state->Release();
}

ID3D11SamplerState* CustomSamplerState::Get(ID3D11Device *device, const wstring &name)
{
	ID3D11SamplerState *created = NULL, *old = state;
	HRESULT hr;

	// A description the device refused stays refused, so a failure is
	// not retried until the device changes
	if (device == this->device.load(std::memory_order_acquire))
		return state;

	hr = device->CreateSamplerState(&desc, &created);
	if (FAILED(hr)) {
		created = NULL;
		if (!warned)
			LogOverlayW(LOG_WARNING, L"Could not create the sampler of [%ls]: 0x%x\n", name.c_str(), hr);
		warned = true;
	}

	// Command lists of deferred contexts may get here at the same time
	// without a lock: the device is only set once state is the sampler
	// made for it
	state = created;
	this->device.store(device, std::memory_order_release);
	if (old)
		old->Release();
	return created;
}

CustomResource::CustomResource() :
	resource(NULL),
	device(NULL),
	view(NULL),
	is_null(true),
	substantiated(false),
	written_by_command_list(false),
	bind_flags((D3D11_BIND_FLAG)0),
	misc_flags((D3D11_RESOURCE_MISC_FLAG)0),
	stride(0),
	offset(0),
	buf_size(0),
	format(DXGI_FORMAT_UNKNOWN),
	source_stride(0),
	max_copies_per_frame(0),
	frame_no(0),
	copies_this_frame(0),
	pool(nullptr),
	pool_index(-2),
	override_type(CustomResourceType::INVALID),
	override_bind_flags(CustomResourceBindFlags::INVALID),
	override_misc_flags(ResourceMiscFlags::INVALID),
	override_format((DXGI_FORMAT)-1),
	override_width(-1),
	override_height(-1),
	override_depth(-1),
	override_mips(-1),
	override_array(-1),
	override_msaa(-1),
	override_msaa_quality(-1),
	override_byte_width(-1),
	override_stride(-1),
	width_multiply(1.0f),
	height_multiply(1.0f),
	initial_data(NULL),
	initial_data_size(0)
{}

CustomResource::~CustomResource()
{
	VideoStream *stream;
	{
		VideoResourceLock video_lock(!dx12_unloading && override_type == CustomResourceType::VIDEO ? &video_mutex : nullptr);
		stream = std::exchange(video, nullptr);
	}
	VideoRelease(stream);
	if (resource)
		resource->Release();
	if (view)
		view->Release();
	if (pool_index < 0)
		free(initial_data);
}

bool CustomResource::AddFlags(D3D11_BIND_FLAG extra_bind_flags, D3D11_RESOURCE_MISC_FLAG extra_misc_flags, bool recursive)
{
	if (pool && recursive)
		return pool->PropagateFlags(extra_bind_flags, extra_misc_flags);

	misc_flags = (D3D11_RESOURCE_MISC_FLAG)(misc_flags | extra_misc_flags);

	// Enforce uniqueness of D3D11_BIND_CONSTANT_BUFFER flag (it's incompatible with other flags).
	if (extra_bind_flags & D3D11_BIND_CONSTANT_BUFFER) {

		// CBs are incompatible with every other bind flags.
		if (bind_flags && bind_flags != D3D11_BIND_CONSTANT_BUFFER) {
			LogOverlayW(LOG_WARNING, L"Cannot add bind flag 'constant_buffer' to resource because it has incompatible bind flags '%ls'\n - [%ls]",
				name.c_str(), lookup_enum_bit_names(CustomResourceBindFlagNames, (CustomResourceBindFlags)bind_flags).c_str());
			return false;
		}
		bind_flags = D3D11_BIND_CONSTANT_BUFFER;

		// Structured/raw buffer flags are meaningless for CBs.
		misc_flags = (D3D11_RESOURCE_MISC_FLAG)(misc_flags & ~(D3D11_RESOURCE_MISC_BUFFER_STRUCTURED | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS));

		return true;
	}

	// Don't add non-CB flags to an existing CB resource.
	if (bind_flags & D3D11_BIND_CONSTANT_BUFFER) {
		LogOverlayW(LOG_WARNING, L"Cannot add bind flags '%ls' to resource '%ls' because it has incompatible bind flag 'constant_buffer'",
			lookup_enum_bit_names(CustomResourceBindFlagNames, (CustomResourceBindFlags)extra_bind_flags).c_str(), name.c_str());
		return false;
	}

	bind_flags = (D3D11_BIND_FLAG)(bind_flags | extra_bind_flags);

	return true;
}

// Takes ownership of data. Must be allocated with malloc() and must not be freed by the caller.
void CustomResource::InitializeHandleInfo(void* data, size_t data_size)
{
	if (!data || !data_size)
		return;

	if (!handle_info)
		handle_info = std::make_unique<ResourceHandleInfo>();

	handle_info->SetDataCache(data, data_size);
}

void CustomResource::SetHashReference(ID3D11Resource *source, UINT origin, UINT size)
{
	handle_info.reset();
	hash_reference = source;
	hash_offset = origin;
	hash_reference_size = size;
}

void CustomResource::CopyHashStateFrom(const CustomResource &src)
{
	CriticalSectionGuard(&G->mCriticalSection);

	hash_reference = src.hash_reference;
	hash_reference_size = src.hash_reference_size;
	hash_offset = src.hash_offset;
	if (src.handle_info && src.handle_info->cached_data) {
		auto info = std::make_unique<ResourceHandleInfo>();
		info->InitializeDataCache(src.handle_info->cached_data_size, src.handle_info->cached_data_offset);
		info->cached_data = src.handle_info->cached_data;
		handle_info = std::move(info);
	} else {
		handle_info.reset();
	}
}

void CustomResource::SetHandleInfo(ID3D11Resource *source, size_t offset, size_t data_size, CustomResource *source_custom, UINT origin)
{
	CriticalSectionGuard(&G->mCriticalSection);

	ResourceHandleInfo *src = nullptr;
	if (source_custom && source_custom->hash_reference != source && offset >= source_custom->hash_offset) {
		auto *info = source_custom->GetHandleInfo();
		const size_t relative_offset = offset - source_custom->hash_offset;
		if (info && relative_offset < info->cached_data_size) {
			src = info;
			offset = relative_offset;
		}
	}
	if (!src)
		src = GetBufferHashInfo(source);

	hash_reference = nullptr;
	hash_offset = origin;
	if (!src || !src->cached_data || offset >= src->cached_data_size) {
		handle_info.reset();
		return;
	}
	auto data = src->cached_data;
	const size_t available = src->cached_data_size - offset;
	const size_t first = src->cached_data_offset + offset;
	if (!handle_info)
		handle_info = std::make_unique<ResourceHandleInfo>();
	handle_info->InitializeDataCache(data_size ? min(data_size, available) : available, first);
	handle_info->cached_data = std::move(data);
}

ResourceHandleInfo* CustomResource::GetHandleInfo()
{
	if (!handle_info || !handle_info->cached_data || !handle_info->cached_data_size) {
		return nullptr;
	}

	return handle_info.get();
}

void CustomResource::Substantiate(ID3D11Device *mOrigDevice1,
		D3D11_BIND_FLAG bind_flags, D3D11_RESOURCE_MISC_FLAG misc_flags)
{
	// We only allow a custom resource to be substantiated once. Otherwise
	// we could end up reloading it again if it is later set to null. Also
	// prevents us from endlessly retrying to load a custom resource from a
	// file that doesn't exist:
	if (substantiated)
		return;
	substantiated = true;

	// If this custom resource has already been set through other means we
	// won't overwrite it:
	if (resource || view)
		return;

	// Made by VideoSubstantiate, which needs what the command list has
	if (override_type == CustomResourceType::VIDEO)
		return;

	InterlockedIncrement((volatile LONG*)&Profiling::resources_created);
	Profiling::Spike::Scope spike(Profiling::Spike::MOD_RESOURCE_ON_USE, filename.empty() ? name.c_str() : filename.c_str());

	// Add any extra bind flags necessary for the current assignment. This
	// covers many (but not all) of the cases 3DMigoto cannot deduce
	// earlier during parsing - it will cover custom resources copied by
	// reference to other custom resources when the "this" resource target
	// is assigned. There are some complicated cases that could still need
	// bind_flags to be manually specified - where multiple bind flags are
	// required and cannot be deduced at parse time.
	this->bind_flags = (D3D11_BIND_FLAG)(this->bind_flags | bind_flags);
	this->misc_flags = (D3D11_RESOURCE_MISC_FLAG)(this->misc_flags | misc_flags);

	// If the resource section has enough information to create a resource
	// we do so the first time it is loaded from. The reason we do it this
	// late is to make sure we know which device is actually being used to
	// render the game - FC4 creates about a dozen devices with different
	// parameters while probing the hardware before it settles on the one
	// it will actually use.

	const bool buffer = override_type == CustomResourceType::BUFFER
		|| override_type == CustomResourceType::STRUCTURED_BUFFER
		|| override_type == CustomResourceType::RAW_BUFFER;
	if (!filename.empty() || buffer) {
		if (file_buffer && file_buffer->suspended) {
			resource = RestoreBuffer(mOrigDevice1);
			if (!resource) {
				substantiated = false;
				return;
			}
		} else {
			resource = filename.empty() ? SubstantiateBuffer(mOrigDevice1) : LoadFile(mOrigDevice1, buffer);
		}
		if (!resource && file_buffer) {
			file_buffer.reset();
			resource = LoadFile(mOrigDevice1, buffer, false);
		}
		if (resource) {
			if (filename.empty())
				TrackResourceAllocation(resource, ResourceOrigin::Generated);
			device = mOrigDevice1;
			is_null = false;
			if (buffer)
				OverrideOutOfBandInfo(&format, &stride);
		}
		return;
	}

	CriticalSectionGuard(&resource_creation_mode_lock);
	switch (override_type) {
		case CustomResourceType::TEXTURE1D:
			SubstantiateTexture1D(mOrigDevice1);
			break;
		case CustomResourceType::TEXTURE2D:
		case CustomResourceType::CUBE:
			SubstantiateTexture2D(mOrigDevice1);
			break;
		case CustomResourceType::TEXTURE3D:
			SubstantiateTexture3D(mOrigDevice1);
			break;
	}
	if (resource)
		TrackResourceAllocation(resource, ResourceOrigin::Generated);
}

D3D11_BUFFER_DESC CustomResource::BufferDesc(UINT size)
{
	D3D11_BUFFER_DESC desc = {};
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = bind_flags;
	desc.MiscFlags = misc_flags;
	desc.ByteWidth = size;
	if (override_type == CustomResourceType::STRUCTURED_BUFFER)
		desc.StructureByteStride = size;
	OverrideBufferDesc(&desc);
	return desc;
}

ID3D11Buffer *CustomResource::CreateBuffer(ID3D11Device *device, const D3D11_BUFFER_DESC &desc, const void *data)
{
	D3D11_SUBRESOURCE_DATA initial = { data };
	ID3D11Buffer *buffer = nullptr;
	HRESULT hr;
	{
		Profiling::Spike::Scope spike(Profiling::Spike::RESOURCE_FILE_BUFFER, filename.c_str());
		spike.add_bytes(desc.ByteWidth);
		hr = device->CreateBuffer(&desc, desc.ByteWidth ? &initial : nullptr, &buffer);
	}
	if (FAILED(hr)) {
		LogOverlayW(LOG_NOTICE, L"Failed to substantiate custom %ls [%ls]: 0x%x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), hr);
		LogResourceDesc(&desc);
		return nullptr;
	}
	LogInfo("Substantiated custom %S [%S], bind_flags=0x%03x\n",
			lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), desc.BindFlags);
	LogDebugResourceDesc(&desc);
	return buffer;
}

ID3D11Buffer *CustomResource::SubstantiateBuffer(ID3D11Device *device)
{
	auto desc = BufferDesc((UINT)initial_data_size);
	std::unique_ptr<uint8_t[]> padded;
	if (desc.ByteWidth > initial_data_size) {
		padded.reset(new (std::nothrow) uint8_t[desc.ByteWidth]());
		if (!padded) {
			LogInfo("Out of memory enlarging buffer: [%S]\n", name.c_str());
			return nullptr;
		}
		if (initial_data_size)
			memcpy(padded.get(), initial_data, initial_data_size);
	}
	CriticalSectionGuard(&resource_creation_mode_lock);
	return CreateBuffer(device, desc, padded ? padded.get() : initial_data);
}

void CustomResource::SubstantiateTexture1D(ID3D11Device *mOrigDevice1)
{
	ID3D11Texture1D *tex1d;
	D3D11_TEXTURE1D_DESC desc;
	HRESULT hr;

	memset(&desc, 0, sizeof(desc));
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = bind_flags;
	desc.MiscFlags = misc_flags;
	OverrideTexDesc(&desc);

	hr = mOrigDevice1->CreateTexture1D(&desc, NULL, &tex1d);
	if (SUCCEEDED(hr)) {
		LogInfo("Substantiated custom %S [%S], bind_flags=0x%03x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), desc.BindFlags);
		LogDebugResourceDesc(&desc);
		resource = (ID3D11Resource*)tex1d;
		device = mOrigDevice1;
		is_null = false;
	} else {
		LogOverlayW(LOG_NOTICE, L"Failed to substantiate custom %ls [%ls]: 0x%x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), hr);
		LogResourceDesc(&desc);
	}
}

void CustomResource::SubstantiateTexture2D(ID3D11Device *mOrigDevice1)
{
	ID3D11Texture2D *tex2d;
	D3D11_TEXTURE2D_DESC desc;
	HRESULT hr;

	memset(&desc, 0, sizeof(desc));
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = bind_flags;
	desc.MiscFlags = misc_flags;
	OverrideTexDesc(&desc);

	hr = mOrigDevice1->CreateTexture2D(&desc, NULL, &tex2d);
	if (SUCCEEDED(hr)) {
		LogInfo("Substantiated custom %S [%S], bind_flags=0x%03x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), desc.BindFlags);
		LogDebugResourceDesc(&desc);
		resource = (ID3D11Resource*)tex2d;
		device = mOrigDevice1;
		is_null = false;
	} else {
		LogOverlayW(LOG_NOTICE, L"Failed to substantiate custom %ls [%ls]: 0x%x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), hr);
		LogResourceDesc(&desc);
	}
}

void CustomResource::SubstantiateTexture3D(ID3D11Device *mOrigDevice1)
{
	ID3D11Texture3D *tex3d;
	D3D11_TEXTURE3D_DESC desc;
	HRESULT hr;

	memset(&desc, 0, sizeof(desc));
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = bind_flags;
	desc.MiscFlags = misc_flags;
	OverrideTexDesc(&desc);

	hr = mOrigDevice1->CreateTexture3D(&desc, NULL, &tex3d);
	if (SUCCEEDED(hr)) {
		LogInfo("Substantiated custom %S [%S], bind_flags=0x%03x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), desc.BindFlags);
		LogDebugResourceDesc(&desc);
		resource = (ID3D11Resource*)tex3d;
		device = mOrigDevice1;
		is_null = false;
	} else {
		LogOverlayW(LOG_NOTICE, L"Failed to substantiate custom %ls [%ls]: 0x%x\n",
				lookup_enum_name(CustomResourceTypeNames, override_type), name.c_str(), hr);
		LogResourceDesc(&desc);
	}
}

void CustomResource::OverrideBufferDesc(D3D11_BUFFER_DESC *desc)
{
	switch (override_type) {
		case CustomResourceType::STRUCTURED_BUFFER:
			desc->MiscFlags |= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			break;
		case CustomResourceType::RAW_BUFFER:
			desc->MiscFlags |= D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			break;
	}

	if (override_stride != -1)
		desc->StructureByteStride = override_stride;
	else if (override_format != (DXGI_FORMAT)-1 && override_format != DXGI_FORMAT_UNKNOWN)
		desc->StructureByteStride = dxgi_format_size(override_format);

	if (override_byte_width != -1)
		desc->ByteWidth = override_byte_width;
	else if (override_array != -1)
		desc->ByteWidth = desc->StructureByteStride * override_array;

	if (override_bind_flags != CustomResourceBindFlags::INVALID)
		desc->BindFlags = (D3D11_BIND_FLAG)override_bind_flags;
	if (override_misc_flags != ResourceMiscFlags::INVALID)
		desc->MiscFlags = (D3D11_RESOURCE_MISC_FLAG)override_misc_flags;
}

void CustomResource::OverrideTexDesc(D3D11_TEXTURE1D_DESC *desc)
{
	if (override_width != -1)
		desc->Width = override_width;
	if (override_mips != -1)
		desc->MipLevels = override_mips;
	if (override_array != -1)
		desc->ArraySize = override_array;
	if (override_format != (DXGI_FORMAT)-1)
		desc->Format = override_format;

	desc->Width = (UINT)(desc->Width * width_multiply);

	if (override_bind_flags != CustomResourceBindFlags::INVALID)
		desc->BindFlags = (D3D11_BIND_FLAG)override_bind_flags;
	if (override_misc_flags != ResourceMiscFlags::INVALID)
		desc->MiscFlags = (D3D11_RESOURCE_MISC_FLAG)override_misc_flags;
}

void CustomResource::OverrideTexDesc(D3D11_TEXTURE2D_DESC *desc)
{
	if (override_width != -1)
		desc->Width = override_width;
	if (override_height != -1)
		desc->Height = override_height;
	if (override_mips != -1)
		desc->MipLevels = override_mips;
	if (override_format != (DXGI_FORMAT)-1)
		desc->Format = override_format;
	if (override_array != -1)
		desc->ArraySize = override_array;
	if (override_msaa != -1)
		desc->SampleDesc.Count = override_msaa;
	if (override_msaa_quality != -1)
		desc->SampleDesc.Quality = override_msaa_quality;

	if (override_type == CustomResourceType::CUBE) {
		desc->MiscFlags |= D3D11_RESOURCE_MISC_TEXTURECUBE;
		if (override_array != -1)
			desc->ArraySize = override_array * 6;
	}

	desc->Width = (UINT)(desc->Width * width_multiply);
	desc->Height = (UINT)(desc->Height * height_multiply);

	if (override_bind_flags != CustomResourceBindFlags::INVALID)
		desc->BindFlags = (D3D11_BIND_FLAG)override_bind_flags;
	if (override_misc_flags != ResourceMiscFlags::INVALID)
		desc->MiscFlags = (D3D11_RESOURCE_MISC_FLAG)override_misc_flags;
}

void CustomResource::OverrideTexDesc(D3D11_TEXTURE3D_DESC *desc)
{
	if (override_width != -1)
		desc->Width = override_width;
	if (override_height != -1)
		desc->Height = override_height;
	if (override_depth != -1)
		desc->Height = override_depth;
	if (override_mips != -1)
		desc->MipLevels = override_mips;
	if (override_format != (DXGI_FORMAT)-1)
		desc->Format = override_format;

	desc->Width = (UINT)(desc->Width * width_multiply);
	desc->Height = (UINT)(desc->Height * height_multiply);

	if (override_bind_flags != CustomResourceBindFlags::INVALID)
		desc->BindFlags = (D3D11_BIND_FLAG)override_bind_flags;
	if (override_misc_flags != ResourceMiscFlags::INVALID)
		desc->MiscFlags = (D3D11_RESOURCE_MISC_FLAG)override_misc_flags;
}

void CustomResource::OverrideOutOfBandInfo(DXGI_FORMAT *format, UINT *stride)
{
	if (override_format != (DXGI_FORMAT)-1)
		*format = override_format;
	if (override_stride != -1)
		*stride = override_stride;
}

void CustomResource::ResetRuntimeState()
{
	file_buffer.reset();
	vk_buffer_binding.reset();
	if (resource) {
		resource->Release();
		resource = nullptr;
	}

	if (view) {
		view->Release();
		view = nullptr;
	}

	device = nullptr;

	is_null = false;
	substantiated = false;

	copies_this_frame = 0;
	frame_no = 0;
}

VideoStream *CustomResource::ResetVideoRuntimeState()
{
	VideoStream *stream = std::exchange(video, nullptr);
	ResetRuntimeState();
	return stream;
}

VideoResourceLock CustomResource::LockVideo()
{
	return VideoResourceLock(override_type == CustomResourceType::VIDEO ? &video_mutex : nullptr);
}

void CustomResource::CopyMetadataFrom(const CustomResource& src)
{
	max_copies_per_frame = src.max_copies_per_frame;

	filename = src.filename;

	override_type = src.override_type;
	override_format = src.override_format;
	override_color_space = src.override_color_space;
	override_byte_width = src.override_byte_width;
	override_stride = src.override_stride;
	override_array = src.override_array;

	override_width = src.override_width;
	override_height = src.override_height;
	override_depth = src.override_depth;
	override_mips = src.override_mips;
	override_msaa = src.override_msaa;
	override_msaa_quality = src.override_msaa_quality;

	width_multiply = src.width_multiply;
	height_multiply = src.height_multiply;

	override_bind_flags = src.override_bind_flags;
	override_misc_flags = src.override_misc_flags;

	bind_flags = src.bind_flags;
	misc_flags = src.misc_flags;

	initial_data = src.initial_data;
	initial_data_size = src.initial_data_size;
}

// Returns 1 for definite dsv formats
// Returns 2 for typeless variants of dsv formats (have a stencil buffer)
// Returns -1 for possible typecast depth formats, but with no stencil buffer they may not be
static int is_dsv_format(DXGI_FORMAT fmt)
{
	switch(fmt)
	{
		case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_D24_UNORM_S8_UINT:
		case DXGI_FORMAT_D16_UNORM:
			return 1;
		case DXGI_FORMAT_R32G8X24_TYPELESS:
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
		case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
		case DXGI_FORMAT_R24G8_TYPELESS:
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
			return 2;
		case DXGI_FORMAT_R32_TYPELESS:
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R16_TYPELESS:
		case DXGI_FORMAT_R16_UNORM:
			return -1;
		default:
			return 0;
	}
}

// Transfer a resource from one device to another. First came across this
// possibility in DOAXVV where showing the news creates a new temporary device
// & context, and due to another bug [Constants] would be re-run, which allowed
// certain mods to copy one resource to another crashing the game. For that
// game we want to disallow re-running [Constants], but the possibility of
// running into more of these issues remains, particularly given that many
// games tend to create & destroy devices on startup where we would actually
// prefer the final device to own resources (in contrast to DOAXVV where we
// want the first device to remain the owner). This attempts to transfer
// resources between devices on demand so that whichever device is currently in
// use will own the resources, however this is very slow and if it ever crops
// up in a fast path we'd need to look for ways to avoid this.
//
// This does not handle all edge cases (depth buffers, dynamic destinations and
// MSAA are not supported by UpdateSubresource), and knowing DirectX there will
// probably be more undocumented surprise combinations that don't work either.
//
// TODO: Refactor this - the four cases are very similar with some differences
//
static ID3D11Resource * inter_device_resource_transfer(ID3D11Device *dst_dev, ID3D11DeviceContext *dst_ctx, ID3D11Resource *src_res, wstring *name)
{
	ID3D11Device *src_dev = NULL;
	ID3D11DeviceContext *src_ctx = NULL;
	ID3D11Resource *stg_res = NULL;
	ID3D11Resource *dtg_res = NULL;
	ID3D11Resource *dst_res = NULL;
	D3D11_RESOURCE_DIMENSION dimension;
	D3D11_MAPPED_SUBRESOURCE src_map;
	UINT item, level, index;
	const char *reason = "";

	Profiling::inter_device_copies++;

	// Not really anything sensible we can do with the resource creation
	// mode in the general case here as yet - if we copy via the CPU we
	// will lose the 2nd perspective, but we have no way to even know if
	// one even exists. Tbh we might be
	// better off just trying to avoid getting down this code path - maybe
	// just discarding resources for re-substantiation and re-running
	// Contants will be sufficient in most cases
	LockResourceCreationMode();

	src_res->GetDevice(&src_dev);
	reason = "Source device unavailable\n";
	if (!src_dev)
		goto err;

	src_dev->GetImmediateContext(&src_ctx);
	reason = "Source context unavailable\n";
	if (!src_ctx)
		goto err;

	src_res->GetType(&dimension);
	switch (dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
		{
			ID3D11Buffer *buf = (ID3D11Buffer*)src_res;
			D3D11_BUFFER_DESC buf_desc;
			buf->GetDesc(&buf_desc);

			reason = "Dynamic Buffers unsupported\n";
			if (buf_desc.Usage == D3D11_USAGE_DYNAMIC)
				goto err;
			if (buf_desc.Usage == D3D11_USAGE_IMMUTABLE)
				buf_desc.Usage = D3D11_USAGE_DEFAULT;

			dst_dev->CreateBuffer(&buf_desc, NULL, (ID3D11Buffer**)&dst_res);
			if (!dst_res) {
				reason = "Error creating final destination Buffer\n";
				LogResourceDesc(&buf_desc);
				goto err;
			}

			buf_desc.Usage = D3D11_USAGE_STAGING;
			buf_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			buf_desc.BindFlags = 0;
			src_dev->CreateBuffer(&buf_desc, NULL, (ID3D11Buffer**)&stg_res);
			if (!stg_res) {
				reason = "Error creating source staging Buffer\n";
				LogResourceDesc(&buf_desc);
				goto err;
			}
			src_ctx->CopyResource(stg_res, src_res);

			// Buffers only have a single subresource:
			index = 0;
			reason = "Error mapping source staging Buffer\n";
			if (FAILED(src_ctx->Map(stg_res, index, D3D11_MAP_READ, 0, &src_map)))
				goto err;
			dst_ctx->UpdateSubresource(dst_res, index, NULL, src_map.pData, src_map.RowPitch, src_map.DepthPitch);
			src_ctx->Unmap(stg_res, index);
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
		{
			ID3D11Texture1D *tex1d = (ID3D11Texture1D*)src_res;
			D3D11_TEXTURE1D_DESC tex1d_desc;
			tex1d->GetDesc(&tex1d_desc);

			reason = "Dynamic Texture1Ds unsupported\n";
			if (tex1d_desc.Usage == D3D11_USAGE_DYNAMIC)
				goto err;
			if (tex1d_desc.Usage == D3D11_USAGE_IMMUTABLE)
				tex1d_desc.Usage = D3D11_USAGE_DEFAULT;

			// It's not clear to me from the UpdateSubresource documentation if the
			// reason depth/stencil buffers aren't supported is down to the bind flags,
			// or the format... For now, erring on the side of throwing an error either
			// way, but trying to continue if it is just the format
			if ((tex1d_desc.BindFlags & D3D11_BIND_DEPTH_STENCIL)) {
				reason = "depth/stencil buffers unsupported";
				goto err;
			}
			if (is_dsv_format(tex1d_desc.Format) > 0) {
				LogOverlayW(LOG_NOTICE, L"Inter-device transfer of [%ls] with depth/stencil format %S may or may not work. Please report success/failure.\n",
						name->c_str(), TexFormatStr(tex1d_desc.Format));
			}

			dst_dev->CreateTexture1D(&tex1d_desc, NULL, (ID3D11Texture1D**)&dst_res);
			if (!dst_res) {
				reason = "Error creating final destination Texture1D\n";
				LogResourceDesc(&tex1d_desc);
				goto err;
			}

			tex1d_desc.Usage = D3D11_USAGE_STAGING;
			tex1d_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			tex1d_desc.BindFlags = 0;
			tex1d_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS;
			src_dev->CreateTexture1D(&tex1d_desc, NULL, (ID3D11Texture1D**)&stg_res);
			if (!stg_res) {
				reason = "Error creating staging Texture1D\n";
				LogResourceDesc(&tex1d_desc);
				goto err;
			}
			src_ctx->CopyResource(stg_res, src_res);

			for (item = 0; item < tex1d_desc.ArraySize; item++) {
				for (level = 0; level < tex1d_desc.MipLevels; level++) {
					index = D3D11CalcSubresource(level, item, max(tex1d_desc.MipLevels, 1));
					reason = "Error mapping source staging Texture1D\n";
					if (FAILED(src_ctx->Map(stg_res, index, D3D11_MAP_READ, 0, &src_map)))
						goto err;
					dst_ctx->UpdateSubresource(dst_res, index, NULL, src_map.pData, src_map.RowPitch, src_map.DepthPitch);
					src_ctx->Unmap(stg_res, index);
				}
			}
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
		{
			ID3D11Texture2D *tex2d = (ID3D11Texture2D*)src_res;
			D3D11_TEXTURE2D_DESC tex2d_desc;
			tex2d->GetDesc(&tex2d_desc);

			reason = "Dynamic Texture2Ds unsupported\n";
			if (tex2d_desc.Usage == D3D11_USAGE_DYNAMIC)
				goto err;
			if (tex2d_desc.Usage == D3D11_USAGE_IMMUTABLE)
				tex2d_desc.Usage = D3D11_USAGE_DEFAULT;

			if (tex2d_desc.SampleDesc.Count > 1) {
				// Not sure how to handle this one - I'd be surprised if it works for map/unmap
				// and while we can resolve MSAA (for supported formats) on the source device,
				// what do we do to restore the lost samples on the destination?
				reason = "MSAA resources unsupported";
				goto err;
			}

			// It's not clear to me from the UpdateSubresource documentation if the
			// reason depth/stencil buffers aren't supported is down to the bind flags,
			// or the format... For now, erring on the side of throwing an error either
			// way, but trying to continue if it is just the format
			if ((tex2d_desc.BindFlags & D3D11_BIND_DEPTH_STENCIL)) {
				reason = "depth/stencil buffers unsupported";
				goto err;
			}
			if (is_dsv_format(tex2d_desc.Format) > 0) {
				LogOverlayW(LOG_NOTICE, L"Inter-device transfer of [%ls] with depth/stencil format %S may or may not work. Please report success/failure.\n",
						name->c_str(), TexFormatStr(tex2d_desc.Format));
			}

			dst_dev->CreateTexture2D(&tex2d_desc, NULL, (ID3D11Texture2D**)&dst_res);
			if (!dst_res) {
				reason = "Error creating final destination Texture2D\n";
				LogResourceDesc(&tex2d_desc);
				goto err;
			}

			tex2d_desc.Usage = D3D11_USAGE_STAGING;
			tex2d_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			tex2d_desc.BindFlags = 0;
			tex2d_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS;
			src_dev->CreateTexture2D(&tex2d_desc, NULL, (ID3D11Texture2D**)&stg_res);
			if (!stg_res) {
				reason = "Error creating staging Texture2D\n";
				LogResourceDesc(&tex2d_desc);
				goto err;
			}
			src_ctx->CopyResource(stg_res, src_res);

			for (item = 0; item < tex2d_desc.ArraySize; item++) {
				for (level = 0; level < tex2d_desc.MipLevels; level++) {
					index = D3D11CalcSubresource(level, item, max(tex2d_desc.MipLevels, 1));
					reason = "Error mapping source staging Texture2D\n";
					if (FAILED(src_ctx->Map(stg_res, index, D3D11_MAP_READ, 0, &src_map)))
						goto err;
					dst_ctx->UpdateSubresource(dst_res, index, NULL, src_map.pData, src_map.RowPitch, src_map.DepthPitch);
					src_ctx->Unmap(stg_res, index);
				}
			}
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
		{
			ID3D11Texture3D *tex3d = (ID3D11Texture3D*)src_res;
			D3D11_TEXTURE3D_DESC tex3d_desc;
			tex3d->GetDesc(&tex3d_desc);

			reason = "Dynamic Texture3Ds unsupported\n";
			if (tex3d_desc.Usage == D3D11_USAGE_DYNAMIC)
				goto err;
			if (tex3d_desc.Usage == D3D11_USAGE_IMMUTABLE)
				tex3d_desc.Usage = D3D11_USAGE_DEFAULT;

			dst_dev->CreateTexture3D(&tex3d_desc, NULL, (ID3D11Texture3D**)&dst_res);
			if (!dst_res) {
				reason = "Error creating final destination Texture3D\n";
				LogResourceDesc(&tex3d_desc);
				goto err;
			}

			tex3d_desc.Usage = D3D11_USAGE_STAGING;
			tex3d_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			tex3d_desc.BindFlags = 0;
			tex3d_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS;
			src_dev->CreateTexture3D(&tex3d_desc, NULL, (ID3D11Texture3D**)&stg_res);
			if (!stg_res) {
				reason = "Error creating staging Texture3D\n";
				LogResourceDesc(&tex3d_desc);
				goto err;
			}
			src_ctx->CopyResource(stg_res, src_res);

			for (level = 0; level < tex3d_desc.MipLevels; level++) {
				// 3D Textures cannot be arrays, so only mip-map level counts for subresource index:
				index = level;
				reason = "Error mapping source staging Texture3D\n";
				if (FAILED(src_ctx->Map(stg_res, index, D3D11_MAP_READ, 0, &src_map)))
					goto err;
				dst_ctx->UpdateSubresource(dst_res, index, NULL, src_map.pData, src_map.RowPitch, src_map.DepthPitch);
				src_ctx->Unmap(stg_res, index);
			}
			break;
		}
		default:
			reason = "Unknown dimension\n";
			goto err;
	}

out:
	if (stg_res)
		stg_res->Release();
	if (src_ctx)
		src_ctx->Release();
	if (src_dev)
		src_dev->Release();
	UnlockResourceCreationMode();
	return dst_res;

err:
	LogOverlay(LOG_DIRE, "Inter-device transfer of [%S] failed: %s\n", name->c_str(), reason);
	if (dst_res)
		dst_res->Release();
	dst_res = NULL;
	goto out;
}

void CustomResource::expire(ID3D11Device *mOrigDevice1, ID3D11DeviceContext *mOrigContext1)
{
	ID3D11Resource *new_resource = NULL;

	if (!resource || is_null)
		return;

	// Check for device mismatches and handle via expiring cached
	// resources, flagging for re-substantiation and/or performing
	// inter-device transfers if necessary. We cache the device rather than
	// querying it from the resource via GetDevice(), because if ReShade is
	// in use GetDevice() will return the real device, but we will compare
	// it with the ReShade device and think there has been a device swap
	// when there has not been.
	if (device == mOrigDevice1)
		return;

	ReleaseSharedFileResources(device);

	// Attempt to transfer resource to new device by staging to the CPU and
	// back. Rather slow, but ensures the contents are up to date.
	// TODO: Search other custom resources for references to this resource
	//       and update those. Not urgent as yet, but will be important if
	//       we allow the === and !== operators to check if one custom
	//       resource matches another.
	// TODO: Track if resource is dirty (used as render/depth target/UAV,
	//       ever assigned or copied to) and re-substantiate if clean.
	// TODO: Use sharable resources to skip copy back to CPU (limited to 2D
	//       non-mip-mapped resources)
	// TODO: Option to skip inter-device copies instead of transfer
	// TODO: Option to discard individual resources instead of transfer
	// TODO: Option to discard all custom resources and re-run [Constants]
	//       on new device (for convoluted startup sequences)
	LogInfo("Device mismatch, transferring [%S] to new device\n", name.c_str());
	new_resource = inter_device_resource_transfer(
			mOrigDevice1, mOrigContext1, resource, &name);

	// Old resource is no longer usable, regardless of transfer result.
	ResetRuntimeState();

	if (new_resource) {
		// Inter-device copy succeeded, switch to the new resource:
		resource = new_resource;
		device = mOrigDevice1;
		substantiated = true;
	}
	else {
		// Inter-device copy failed / skipped. Flag resource for
		// re-substantiation (if possible for this resource):
		is_null = true;
	}
}

#pragma endregion CustomResource


#pragma region CustomResourcePool

#pragma region CustomResourcePoolAPI

void CustomResourcePool::Initialize(size_t pool_size)
{
	if (source_pool)
		return source_pool->Initialize(pool_size);

	this->pool_size = pool_size;

	// Extend elements cache for larger pool size.
	// Never shrink the cache to avoid reallocations at runtime.
	if (elements.size() < pool_size)
		elements.resize(pool_size);

	if (index_type & PoolIndexType::INDEX_TABLE_MASK || expiration_timeout_frames != UINT32_MAX)
		index_table.resize(pool_size);

	if (index_type & PoolIndexType::INDEX_TABLE_MASK)
	{
		if (!index_map)
			index_map = std::make_unique<FlatHashMap<uint32_t, size_t>>(pool_size * 2);
		last_replacement_index = pool_size - 1;
	}

	if (!lazy_initialization)
	{
		for (size_t i = 0; i < pool_size; ++i) {
			InitializeVariable(i);
			InitializeResource(i);
		}
	}
}

bool CustomResourcePool::PropagateFlags(D3D11_BIND_FLAG bind_flags, D3D11_RESOURCE_MISC_FLAG misc_flags)
{
	if (source_pool)
		return source_pool->PropagateFlags(bind_flags, misc_flags);

	bool ret = resource_template->AddFlags(bind_flags, misc_flags, false);

	for (const PoolElement& element : elements) {
		if (element.resource) {
			if (!element.resource->AddFlags(bind_flags, misc_flags, false))
				ret = false;
		}
	}

	return ret;
}

static SpatialPoolMisses spatial_misses;

SpatialPoolMisses TakeSpatialPoolMisses()
{
	SpatialPoolMisses taken = spatial_misses;

	spatial_misses = {};
	return taken;
}

size_t CustomResourcePool::GetElementIndex(float id, bool use_ring_index, bool is_assignment)
{
	SaveStateForUndo();
	ExpireElements();

	size_t pool_index;

	// Treat pool index as RING to directly get underlying custom resource.
	PoolIndexType pool_index_type = use_ring_index ? PoolIndexType::RING : index_type;

	switch (pool_index_type) {
	case PoolIndexType::RING:
	case PoolIndexType::STATIC:
	{
		// Allows to continuously loop through a pool
		// For pool [ResourceA, ResourceB, ResourceC]
		//   ResourcePoolFoo[-1] returns ResourceC pool_index (2)
		//   ResourcePoolFoo[3] returns ResourceA pool_index (0)
		if (id >= 0 && id < pool_size)
			pool_index = (size_t)id;
		else {
			if (!std::isfinite(id))
				return SIZE_MAX;
			const double remainder = std::fmod(std::trunc(static_cast<double>(id)), static_cast<double>(pool_size));
			pool_index = static_cast<size_t>(remainder < 0 ? remainder + pool_size : remainder);
		}

		if (expiration_timeout_frames != UINT32_MAX)
			PostponeExpiration(index_table[pool_index], is_assignment);

		return pool_index;
	}
	case PoolIndexType::FIFO:
	{
		// UID-based rolling FIFO indexing:
		//
		// - New UIDs take an unassigned slot (never used or expired) first.
		// - Existing UIDs keep their assigned slot.
		// - When every slot is assigned, the oldest slot assignment is overwritten.
		//   With expiration, the least recently updated slot is overwritten instead,
		//   so UIDs updated every frame stay mapped.
		//
		// For pool_size of 2 [ResourcePoolFoo_0, ResourcePoolFoo_1]:
		//   ResourcePoolFoo[11] -> ResourcePoolFoo_0 (pool_index 0)
		//   ResourcePoolFoo[22] -> ResourcePoolFoo_1 (pool_index 1)
		//	 ResourcePoolFoo[33] -> ResourcePoolFoo_0 (pool_index 0, evicts UID 11)
		//   ResourcePoolFoo[22] -> ResourcePoolFoo_1 (pool_index 1, existing assignment)
		//   ResourcePoolFoo[44] -> ResourcePoolFoo_1 (pool_index 1, evicts UID 22)
		uint32_t key = BitCastToUint(id);

		if (index_map->find(key, pool_index))
		{
			// Return existing UID -> slot mapping

			if (expiration_timeout_frames != UINT32_MAX)
				PostponeExpiration(index_table[pool_index], is_assignment);

			return pool_index;
		}

		// Prevent new slot allocation on read access when `allocate_slot_on_missing` is disabled.
		if (!allocate_slot_on_missing && !is_assignment)
			return SIZE_MAX;

		pool_index = SIZE_MAX;
		if (index_map->size() < pool_size)
		{
			for (size_t i = 1; i <= pool_size; ++i)
			{
				size_t slot = (last_replacement_index + i) % pool_size;
				if (index_table[slot].key == UINT32_MAX)
				{
					pool_index = slot;
					break;
				}
			}
		}

		if (pool_index == SIZE_MAX)
		{
			pool_index = (last_replacement_index + 1) % pool_size;
			if (expiration_timeout_frames != UINT32_MAX)
			{
				for (size_t i = 2; i <= pool_size; ++i)
				{
					size_t slot = (last_replacement_index + i) % pool_size;
					if (index_table[slot].last_update_frame < index_table[pool_index].last_update_frame)
						pool_index = slot;
				}
			}
			last_replacement_index = pool_index;
		}

		AssignSlot(pool_index, key, is_assignment);

		return pool_index;
	}
	case PoolIndexType::SPATIAL:
	{
		// Spatial cache indexing:
		// 
		// - Exact spatial cell lookup for stable objects.
		// - Nearby-cell reuse for objects that moved within spatial_radius.
		// - FIFO replacement when the cache has no suitable existing slot.
		// 
		// The input ID is a spatial hash (uint32_t) bitcast to float.
		// The hash encodes quantized XYZ cell coordinates and preserves spatial locality.
		// Objects mapped to the same spatial cell share the same pool slot.
		uint32_t spatial_hash = BitCastToUint(id);

		if (index_map->find(spatial_hash, pool_index))
		{
			// Fast path: exact spatial cell match.
			// The object remains associated with its existing pool slot.

			if (expiration_timeout_frames != UINT32_MAX)
				PostponeExpiration(index_table[pool_index], is_assignment);

			return pool_index;
		}

		// Slow path: no exact cell match.
		// 
		// Search existing slots for the nearest spatial cell within the allowed radius.
		// This preserves resources for objects that moved only slightly between frames.
		//
		// Chebyshev distance is used because spatial cells form a square/cubic grid.
		// It treats all cells inside a radius-N axis-aligned cube as equally close:
		// 
		//   distance = max(abs(a.x - b.x), abs(a.y - b.y), ...)
		//
		// Unlike Euclidean distance, diagonal movement does not cost more than
		// axis-aligned movement, which matches grid-cell adjacency.
		uint32_t closest_distance = UINT32_MAX;

		size_t nearest_slot = SIZE_MAX;
		size_t empty_slot = SIZE_MAX;

		GridPos query_cell = UnpackCellCoords(spatial_hash);

		for (size_t i = 0; i < index_table.size(); ++i)
		{
			PoolSlot& pool_slot = index_table[i];

			if (pool_slot.key == UINT32_MAX)
			{
				// UINT32_MAX indicates an unused slot.
				// Remember the first available slot for later use.
				if (empty_slot == SIZE_MAX)
					empty_slot = i;
				continue;
			}

			GridPos slot_cell = UnpackCellCoords(pool_slot.key);

			uint32_t d = SpatialDistanceChebyshev(query_cell, slot_cell);

			if (d < closest_distance)
			{
				closest_distance = d;
				nearest_slot = i;

				// Defensive early-out. Exact matches are normally handled by index_map.
				if (d == 0)
					break;
			}
		}

		// Scale the spatial reuse radius with frame time so the allowed cell
		// displacement remains approximately consistent across different FPS.
		// `spatial_radius` is defined relative to a 120 FPS reference frame.
		// A longer frame therefore permits a proportionally larger cell distance.
		float frame_scale = G->gFrameTime * 120.0f;
		uint32_t effective_radius = static_cast<uint32_t>(std::ceil(spatial_radius * frame_scale));

		// Existing nearby spatial entry is a valid lookup hit.
		if (closest_distance <= effective_radius && nearest_slot != SIZE_MAX)
		{
			// Reuse the slot belonging to the closest nearby spatial cell.
			// This keeps resources stable when objects move within the radius.
			pool_index = nearest_slot;

			AssignSlot(pool_index, spatial_hash, is_assignment);

			spatial_misses.nearby++;
			return pool_index;
		}

		spatial_misses.outside++;
		if (nearest_slot != SIZE_MAX && closest_distance <= effective_radius * 2)
			spatial_misses.within_twice++;

		// No cached resource matches this lookup.
		// Prevent new slot allocation on read access when `allocate_slot_on_missing` is disabled.
		if (!allocate_slot_on_missing && !is_assignment)
			return SIZE_MAX;

		// Normal allocation path.
		if (empty_slot != SIZE_MAX)
		{
			// No nearby match found. Allocate an unused pool slot.
			pool_index = empty_slot;
		}
		else
		{
			// Pool is full and no nearby slot is suitable.
			// Evict the oldest slot using FIFO replacement order.
			pool_index = (last_replacement_index + 1) % pool_size;
			last_replacement_index = pool_index;
		}

		// Associate the selected slot with the new spatial cell.
		AssignSlot(pool_index, spatial_hash, is_assignment);

		return pool_index;
	}

	default:
		assert(false);
		return SIZE_MAX;
	}
}

uint32_t CustomResourcePool::GetSlotKey(size_t slot) const
{
	return index_map && slot < index_table.size() ? index_table[slot].key : UINT32_MAX;
}

CustomResource* CustomResourcePool::GetResource(float id, bool template_lookup, bool use_ring_index, bool is_assignment)
{
	if (source_pool)
		return source_pool->GetResource(id, template_lookup, use_ring_index, is_assignment);

	// During static evaluation (parsing time) we cannot evaluate dynamic indexes
	// So parsing-time config has to be applied to the entire pool
	if (template_lookup)
		return resource_template;

	return GetLocalResource(id, use_ring_index, is_assignment);
}

CustomResource* CustomResourcePool::GetLocalResource(float id, bool use_ring_index, bool is_assignment)
{
	size_t pool_index = GetElementIndex(id, use_ring_index, is_assignment);

	if (pool_index == SIZE_MAX)
		return resource_template;

	PoolElement& element = elements[pool_index];

	if (is_assignment)
		SwitchElementType(element, element_type_switch_reset ? PoolElement::Type::Resource : PoolElement::Type::Mixed);

	if (!element.resource && lazy_initialization)
		InitializeResource(pool_index);

	return element.resource;
}

CommandListVariable* CustomResourcePool::GetVariable(float id, bool template_lookup, bool use_ring_index, bool is_assignment)
{
	if (source_pool)
		return source_pool->GetVariable(id, template_lookup, use_ring_index, is_assignment);

	// During static evaluation (parsing time) we cannot evaluate dynamic indexes
	// So parsing-time config has to be applied to the entire pool
	if (template_lookup)
		return variable_template.get();

	size_t pool_index = GetElementIndex(id, use_ring_index, is_assignment);

	if (pool_index == SIZE_MAX)
		return variable_template.get();

	PoolElement& element = elements[pool_index];

	if (is_assignment)
		SwitchElementType(element, element_type_switch_reset ? PoolElement::Type::Variable : PoolElement::Type::Mixed);

	if (!element.variable && lazy_initialization)
		InitializeVariable(pool_index);

	return element.variable;
}

unsigned CustomResourcePool::GetLastUpdateFrame(float id, bool use_ring_index)
{
	if (source_pool)
		return source_pool->GetLastUpdateFrame(id, use_ring_index);

	size_t pool_index = GetElementIndex(id, use_ring_index, false);

	if (pool_index == SIZE_MAX)
		return 0;

	PoolSlot& slot = index_table[pool_index];

	return slot.last_update_frame;
}

size_t CustomResourcePool::GetPoolSize()
{
	return ResolvePool()->pool_size;
}

bool CustomResourcePool::SetSourcePool(CustomResourcePool* src)
{
	if (src == source_pool)
		return true;

	SaveStateForUndo();

	if (!src)
	{
		source_pool = nullptr;
		return true;
	}

	CustomResourcePool* root = src->ResolvePool();

	// Prevent self-reference.
	if (root == this) {
		LogOverlayW(LOG_NOTICE, L"Ignoring cyclic pool reference `%ls` <=> `%ls`\n",
			name.c_str(), src->name.c_str());
		return false;
	}

	source_pool = root;
	return true;
}

CustomResourcePool* CustomResourcePool::ResolvePool()
{
	return source_pool ? source_pool->ResolvePool() : this;
}

void CustomResourcePool::CopyMetadataFrom(const CustomResourcePool& src)
{
	// Disable pool proxy mode.
	SetSourcePool(nullptr);

	// Reset index metadata, keep resources in slots untouched.
	ResetPool(false);

	pool_size = src.pool_size;
	index_type = src.index_type;
	lazy_initialization = src.lazy_initialization;

	// Import pool resource template settings.
	if (resource_template && src.resource_template)
		resource_template->CopyMetadataFrom(*src.resource_template);

	// Copy variable template.
	if (variable_template && src.variable_template)
		variable_template->CopyStateFrom(*src.variable_template);

	spatial_radius = src.spatial_radius;

	expiration_timeout_frames = src.expiration_timeout_frames;
	reset_expired_elements = src.reset_expired_elements;

	// Initialize index state and resize resources vector.
	Initialize(src.pool_size);
}

void CustomResourcePool::ResetElements(PoolElement::ResetType reset_type)
{
	if (source_pool)
		return source_pool->ResetElements(reset_type);

	SaveStateForUndo();
	for (size_t i = 0; i < pool_size; ++i)
		ResetElement(i, reset_type);
}

void CustomResourcePool::ResetPool(bool reset_elements)
{
	SaveStateForUndo();
	// Disable pool proxy mode.
	if (source_pool) {
		source_pool = nullptr;
		return;
	}

	// Clear slot metadata.
	if (index_type != PoolIndexType::RING || expiration_timeout_frames != UINT32_MAX) {
		for (PoolSlot& slot : index_table)
		{
			slot.key = UINT32_MAX;
			slot.last_update_frame = 0;
		}
	}

	// Reset index state.
	if (index_type & PoolIndexType::INDEX_TABLE_MASK) {
		if (custom_resource_keep_log) {
			std::erase_if(*custom_resource_keep_log, [this](const PresentationResource &target) {
				return target.resource->pool == this && target.pool_key != UINT32_MAX;
			});
		}
		last_replacement_index = elements.empty() ? 0 : pool_size - 1;
		index_map->clear();
	}

	// Reset elements to default state.
	if (reset_elements)
		ResetElements();
}

void CustomResourcePool::RestoreState(const SavedState &state)
{
	source_pool = state.source_pool;
	for (size_t i = 0; i < state.types.size() && i < elements.size(); i++)
		elements[i].type = state.types[i];
	if (state.index_map)
		index_map = std::make_unique<FlatHashMap<uint32_t, size_t>>(*state.index_map);
	else
		index_map.reset();
	index_table = state.index_table;
	last_replacement_index = state.last_replacement_index;
	last_expiration_run = state.last_expiration_run;
}

#pragma endregion CustomResourcePoolAPI

#pragma region CustomResourcePoolImpl

void CustomResourcePool::SaveStateForUndo()
{
	if (!pool_undo_log || saved_in_undo_epoch == pool_undo_epoch)
		return;
	saved_in_undo_epoch = pool_undo_epoch;

	// Expiry comes out the same whoever touches the pool first in a frame,
	// and resets resources, which nothing undoes. So it is done before, and
	// kept: a repeat of [Present] put back to the slots saved here does not
	// expire again what the frame's [Present] did already.
	ExpireElements();

	SavedState state;
	state.source_pool = source_pool;
	state.types.reserve(elements.size());
	for (const PoolElement &element : elements)
		state.types.push_back(element.type);
	if (index_map)
		state.index_map = std::make_unique<FlatHashMap<uint32_t, size_t>>(*index_map);
	state.index_table = index_table;
	state.last_replacement_index = last_replacement_index;
	state.last_expiration_run = last_expiration_run;
	pool_undo_log->emplace_back(this, std::move(state));
}

void CustomResourcePool::InitializeResource(size_t pool_index)
{
	PoolElement& element = elements[pool_index];

	if (!element.resource) {
		wstring resource_id = wstring(name) + L"_" + std::to_wstring(pool_index);

		element.resource = &customResources[resource_id];

		element.resource->name = resource_id;
		element.resource->pool = this;
		element.resource->pool_index = (int)pool_index;
	}

	element.resource->CopyMetadataFrom(*resource_template);
}

void CustomResourcePool::InitializeVariable(size_t pool_index)
{
	PoolElement& element = elements[pool_index];

	if (!element.variable) {
		wstring variable_id = L"$" + name + L"[" + std::to_wstring(pool_index) + L"]";
		element.variable = RegisterGlobalVariable(variable_id, &variable_template->fval, variable_template->flags);
		if (element.variable && !persist_path_name.empty())
			element.variable->persist_path_name = L"$" + persist_path_name + L"[" + std::to_wstring(pool_index) + L"]";
	}
	else {
		LogVariableWrite(&element.variable->fval);
		element.variable->fval = variable_template->fval;
		element.variable->flags = variable_template->flags;
	}
}

void CustomResourcePool::AssignSlot(size_t slot, uint32_t key, bool is_assignment)
{
	PoolSlot& pool_slot = index_table[slot];

	if (index_type & PoolIndexType::INDEX_TABLE_MASK)
	{
		// Remove previous mapping if slot occupied
		if (pool_slot.key != UINT32_MAX)
			index_map->erase(pool_slot.key);

		// Update lookup table for keyed indexing modes
		index_map->insert(key, slot);

		// Install new mapping.
		pool_slot.key = key;
	}

	if (expiration_timeout_frames != UINT32_MAX)
		PostponeExpiration(pool_slot, is_assignment);
}

void CustomResourcePool::SwitchElementType(PoolElement& element, PoolElement::Type new_type)
{
	if (element.type == new_type)
		return;

	switch (element.type)
	{
	case PoolElement::Type::Resource:
		ResetResource(element.resource);
		break;

	case PoolElement::Type::Variable:
		ResetVariable(element.variable);
		break;
	}

	element.type = new_type;
}

void CustomResourcePool::ResetResource(CustomResource* custom_resource)
{
	if (!custom_resource)
		return;

	custom_resource->stride = 0;
	custom_resource->offset = 0;
	custom_resource->format = DXGI_FORMAT_UNKNOWN;
	custom_resource->buf_size = 0;
	custom_resource->is_null = true;
	custom_resource->vk_buffer_binding.reset();
}

void CustomResourcePool::ResetVariable(CommandListVariable* variable)
{
	if (!variable)
		return;

	LogVariableWrite(&variable->fval);
	variable->fval = variable_template->fval;
}

void CustomResourcePool::ResetElement(size_t pool_index, PoolElement::ResetType reset_type)
{
	PoolElement& element = elements[pool_index];
	switch (element.type)
	{
	case PoolElement::Type::Resource:
		if (reset_type == PoolElement::ResetType::All || reset_type == PoolElement::ResetType::Resource)
		{
			ResetResource(element.resource);
			element.type = PoolElement::Type::None;
		}
		return;

	case PoolElement::Type::Variable:
		if (reset_type == PoolElement::ResetType::All || reset_type == PoolElement::ResetType::Variable)
		{
			ResetVariable(element.variable);
			element.type = PoolElement::Type::None;
		}
		return;

	case PoolElement::Type::Mixed:
		// For Mixed type we do not reset element type.
		// As of now, it's only used for SwitchElementType, which is effectively disabled for Mixed type pools.
		switch (reset_type) {
		case PoolElement::ResetType::All:
			ResetResource(element.resource);
			ResetVariable(element.variable);
			return;

		case PoolElement::ResetType::Resource:
			ResetResource(element.resource);
			return;

		case PoolElement::ResetType::Variable:
			ResetVariable(element.variable);
			return;
		}
		return;

	case PoolElement::Type::None:
		return;
	}
}

void CustomResourcePool::PostponeExpiration(PoolSlot& pool_slot, bool is_assignment)
{
	if (!is_assignment && !read_refreshes_expiration)
		return;

	pool_slot.last_update_frame = G->frame_no;
}

void CustomResourcePool::ExpireElements()
{
	if (expiration_timeout_frames == UINT32_MAX)
		return;

	if (last_expiration_run == G->frame_no)
		return;

	last_expiration_run = G->frame_no;

	// Kept like the slots it frees (see SaveStateForUndo)
	VariableWriteLog *write_log = variable_write_log;
	variable_write_log = nullptr;

	for (size_t i = 0; i < index_table.size(); ++i)
	{
		PoolSlot& pool_slot = index_table[i];

		if (pool_slot.last_update_frame == UINT32_MAX)
			continue;

		if (G->frame_no - pool_slot.last_update_frame > expiration_timeout_frames)
		{
			pool_slot.last_update_frame = UINT32_MAX;

			if (index_type & PoolIndexType::INDEX_TABLE_MASK)
			{
				index_map->erase(pool_slot.key);
				pool_slot.key = UINT32_MAX;
			}

			if (reset_expired_elements)
				ResetElement(i);
		}
	}

	variable_write_log = write_log;
}

#pragma endregion CustomResourcePoolImpl

#pragma endregion CustomResourcePool


MemberArg::MemberArg() = default;
MemberArg::~MemberArg() = default;
MemberArg::MemberArg(MemberArg&&) noexcept = default;
MemberArg& MemberArg::operator=(MemberArg&&) noexcept = default;

ResourceCopyTarget::ResourceCopyTarget() = default;
ResourceCopyTarget::~ResourceCopyTarget() = default;
ResourceCopyTarget::ResourceCopyTarget(ResourceCopyTarget&&) noexcept = default;
ResourceCopyTarget& ResourceCopyTarget::operator=(ResourceCopyTarget&&) noexcept = default;

float MemberArg::GetValue(CommandListState* state)
{
	if (expression)
		return expression->evaluate(state);

	return variable ? *variable : constant_value;
}

const std::wstring& MemberArg::GetString() const
{
	return constant_string;
}

IniParserResult SyntaxTarget::extract_arguments(const wchar_t* target, size_t& length, const wchar_t*& args_start, const wchar_t*& args_end)
{
	args_start = nullptr;
	args_end = nullptr;

	if (length == 0 || target[length - 1] != L')')
		return IniParserResult::TOKEN_NOT_FOUND;

	size_t depth = 1;
	for (size_t i = length - 1; i > 1; ) {
		--i;
		if (target[i] == L')')
			++depth;
		else if (target[i] == L'(' && --depth == 0) {
			args_start = target + i + 1;
			args_end = target + length - 1;
			length = i;
			return IniParserResult::TOKEN_FOUND;
		}
	}
	return IniParserResult::SYNTAX_ERROR;
}

bool SyntaxTarget::suffix_equals(const wchar_t* str, size_t len, const wchar_t* suffix, size_t suffix_len)
{
	return len >= suffix_len && !wmemcmp(str + len - suffix_len, suffix, suffix_len);
}

template<typename Mode, size_t N>
IniParserResult SyntaxTarget::ParseTargetMember(
    const MemberInfo<Mode> (&members)[N],
    const wchar_t*& target,
    size_t& length,
    wstring& temp_target,
    Mode& evaluation_mode,
    const wstring* ini_namespace,
    CommandListScope* scope)
{
    const wchar_t* args_start = nullptr;
    const wchar_t* args_end = nullptr;

    IniParserResult args_result =
        extract_arguments(target, length, args_start, args_end);

    if (args_result == IniParserResult::SYNTAX_ERROR)
        return IniParserResult::SYNTAX_ERROR;

    for (const auto& member : members)
    {
        if (length < member.len + 2)
            break;

        const wchar_t* member_pos = target + length - member.len;

        if (member_pos[1] != L'>')
            continue;

        if (!suffix_equals(target, length, member.keyword, member.len))
            continue;

        if (!ParseMemberArguments(
                member,
                args_start,
                args_end,
                ini_namespace,
                scope))
            return IniParserResult::SYNTAX_ERROR;

        evaluation_mode = member.mode;

        length -= member.len;

        temp_target.assign(target, length);
        target = temp_target.c_str();

        return IniParserResult::TOKEN_FOUND;
    }

    return IniParserResult::TOKEN_NOT_FOUND;
}

template<typename Mode>
bool SyntaxTarget::ParseMemberArguments(
	const MemberInfo<Mode>& member,
	const wchar_t* args_start,
	const wchar_t* args_end,
	const wstring* ini_namespace,
	CommandListScope* scope)
{
	size_t num_args = member.num_args();

	if (!args_start)
		return num_args == 0;

	wstring argument_text(args_start, args_end - args_start);

	CommandArgumentReader args(member.keyword, argument_text, L"", ini_namespace, scope);

	for (size_t i = 0; i < num_args; i++)
	{
		switch (member.args[i])
		{
		case MemberArg::Type::String:
		{
			wstring value;

			if (!args.GetToken(&value, CommandArgumentReader::PeekMode::Argument))
				return args.Fail();

			member_args[i].constant_string = value;
			member_args[i].type = MemberArg::Type::String;
			break;
		}

		case MemberArg::Type::Hash:
		{
			uint64_t hash;

			if (!args.GetHash(&hash))
				return args.Fail();

			member_args[i].constant_hash = hash;
			member_args[i].type = MemberArg::Type::Hash;
			break;
		}

		case MemberArg::Type::Resource:
		{
			auto resource = std::make_unique<ResourceCopyTarget>();

			if (!args.GetTarget(resource.get(), true, CommandArgumentReader::PeekMode::Token, false, false))
				return args.Fail();

			member_args[i].resource = std::move(resource);
			member_args[i].type = MemberArg::Type::Resource;
			break;
		}

		case MemberArg::Type::Filter:
		{
			auto filter = std::make_unique<ResourceFilterTarget>();

			if (!args.GetFilter(filter.get(), true, CommandArgumentReader::PeekMode::Token, true))
				return args.Fail();

			member_args[i].filter = std::move(filter);
			member_args[i].type = MemberArg::Type::Filter;
			break;
		}

		case MemberArg::Type::Unsigned:
		case MemberArg::Type::Signed:
		case MemberArg::Type::Float:
		{
			unique_ptr<CommandListExpression> expression;

			if (!args.GetExpression(&expression))
				return false;

			const CommandListOperand *operand = expression->evaluatable->as_operand;
			MemberArg number;
			number.type = member.args[i];
			if (operand && operand->type == ParamOverrideType::VALUE)
				number.constant_value = operand->val;
			else if (operand && operand->type == ParamOverrideType::VARIABLE)
				number.variable = operand->var_ftarget;
			else
				number.expression = std::move(expression);
			member_args[i] = std::move(number);
			break;
		}

		default:
			return false;
		}

		if (i + 1 < num_args)
		{
			if (!args.ConsumeSeparator(SeparatorMode::Comma))
				return args.Fail();
		}
	}

	return args.Finished();
}

IniParserResult ShaderTarget::ParseShaderPipelineSlot(const wchar_t*& target, size_t length, bool is_source)
{
	//LogInfo("ParseShaderPipelineSlot: target=%ls, length=%d, is_source=%d\n", target, length, is_source);

	// WARNING: This test is especially susceptible to an uninitialised
	//          %n fooling it into thinking it has parsed the entire string
	//          if the stack garbage happens to contain operand->length().
	//          This is because the %n does not immediately follow another
	//          conversion specification and does not alter the return
	//          value, so the return value will not distinguish between
	//          early termination and completion, and since %lc will match
	//          any character this can trigger easily. Seems to only occur
	//          on vs2013, though I'm not positive if vs2017 zeroes out
	//          len1 or dumb luck gave different values in the stack.

	int len1 = 0;
	int ret = swscanf_s(target, L"%lcs%n", &shader_type, 1, &len1);

	if (ret == 1 && len1 == length) {
		switch (shader_type) {
		case L'v': case L'h': case L'd': case L'g': case L'p': case L'c':
			return IniParserResult::TOKEN_FOUND;
		}
	}

	return IniParserResult::TOKEN_NOT_FOUND;
}

bool ShaderTarget::ParseTarget(const wchar_t* target, bool is_source, const wstring* ini_namespace, CommandListScope* scope)
{
	IniParserResult ret;
	size_t length = wcslen(target);
	std::wstring temp_target;

	if (!target || length < 2)
		return false;

	//LogInfo("ShaderTarget::ParseTarget: `%ls` is_source=%d\n", target, is_source);

	// Consume an optional member suffix.
	ret = ParseTargetMember(target, length, temp_target, ini_namespace, scope);
	//LogInfo("ParseTarget: %d at ParseTargetMember\n", ret);
	if (ret == IniParserResult::SYNTAX_ERROR)
		return false;

	if (evaluation_mode == ShaderTargetEvaluationMode::MATERIAL_PASS) {
		layout = FindTextureLayout(member_args[0].GetString(), ini_namespace);
		if (!layout || std::wstring_view(target, length) != L"ps")
			return false;
	}
	if (evaluation_mode == ShaderTargetEvaluationMode::MATERIAL_SLOT) {
		const int role = MaterialTextureRole(member_args[0].GetString());
		if (role < 0 || std::wstring_view(target, length) != L"ps")
			return false;
		member_args[0].type = MemberArg::Type::Unsigned;
		member_args[0].constant_value = static_cast<float>(role);
	}

	// Parse the remainder as a pipeline slot (e.g. `vs`, `ps`, `cs`).
	ret = ParseShaderPipelineSlot(target, length, is_source);
	//LogInfo("ParseTarget: %d at ParseTargetPipelineSlot\n", ret);
	if (ret != IniParserResult::TOKEN_NOT_FOUND)
		return ret == IniParserResult::TOKEN_FOUND;

	//LogInfo("ParseTarget: 0 at END\n");
	return false;
}

IniParserResult ShaderTarget::ParseTargetMember(
	const wchar_t*& target, size_t& length, wstring& temp_target, const wstring* ini_namespace, CommandListScope* scope
)
{
	//LogInfo("ShaderTarget::ParseTargetMember: target=%ls, length=%d\n", target, length);

	if (length < 11) // Smallest possible match is "vs->cb_mask".
		return IniParserResult::TOKEN_NOT_FOUND;

	static constexpr MemberInfo members[] = {
		{ L"->cb_mask",         9, ShaderTargetEvaluationMode::DCL_CB_MASK },
		{ L"->cb_type",         9, ShaderTargetEvaluationMode::DCL_CB_TYPE, {{
			MemberArg::Type::Unsigned, // Slot ID
		}} },
		{ L"->cb_size",         9, ShaderTargetEvaluationMode::DCL_CB_SIZE, {{
			MemberArg::Type::Unsigned, // Slot ID
		}} },
		{ L"->srv_set",         9, ShaderTargetEvaluationMode::DCL_SRV_SET, {{
			MemberArg::Type::Unsigned, // Slot ID
		}} },
		{ L"->srv_mask",       10, ShaderTargetEvaluationMode::DCL_SRV_MASK },
		{ L"->srv_type",       10, ShaderTargetEvaluationMode::DCL_SRV_TYPE, {{
			MemberArg::Type::Unsigned, // Slot ID
		}} },
		{ L"->srv_stride",     12, ShaderTargetEvaluationMode::DCL_SRV_STRIDE, {{
			MemberArg::Type::Unsigned, // Slot ID
		}} },
		{ L"->srv_sampled",    13, ShaderTargetEvaluationMode::DCL_SRV_SAMPLED, {{
			MemberArg::Type::Unsigned, // Place in the order the code samples its textures
		}} },
		{ L"->sample_bias",    13, ShaderTargetEvaluationMode::SAMPLE_BIAS, {{MemberArg::Type::Unsigned}} },
		{ L"->branch_pair",    13, ShaderTargetEvaluationMode::BRANCH_PAIR, {{
			MemberArg::Type::Unsigned, MemberArg::Type::Unsigned
		}} },
		{ L"->sample_count",   14, ShaderTargetEvaluationMode::SAMPLE_COUNT },
		{ L"->target_count",   14, ShaderTargetEvaluationMode::DCL_TARGET_COUNT },
		{ L"->cb_last_slot",   14, ShaderTargetEvaluationMode::DCL_CB_LAST_SLOT },
		{ L"->srv_dimension",  15, ShaderTargetEvaluationMode::DCL_SRV_DIMENSION, {{
			MemberArg::Type::Unsigned, // Slot ID
		}} },
		{ L"->cb_slot_count",  15, ShaderTargetEvaluationMode::DCL_CB_SLOT_COUNT },
		{ L"->cb_first_slot",  15, ShaderTargetEvaluationMode::DCL_CB_FIRST_SLOT },
		{ L"->srv_last_slot",  15, ShaderTargetEvaluationMode::DCL_SRV_LAST_SLOT },
		{ L"->discard_count",  15, ShaderTargetEvaluationMode::DISCARD_COUNT },
		{ L"->material_pass",  15, ShaderTargetEvaluationMode::MATERIAL_PASS, {{MemberArg::Type::String}} },
		{ L"->material_slot",  15, ShaderTargetEvaluationMode::MATERIAL_SLOT, {{MemberArg::Type::String}} },
		{ L"->output_sample",  15, ShaderTargetEvaluationMode::OUTPUT_SAMPLE, {{MemberArg::Type::Unsigned}} },
		{ L"->srv_slot_count", 16, ShaderTargetEvaluationMode::DCL_SRV_SLOT_COUNT },
		{ L"->srv_first_slot", 16, ShaderTargetEvaluationMode::DCL_SRV_FIRST_SLOT },
		{ L"->sample_bias_run", 17, ShaderTargetEvaluationMode::SAMPLE_BIAS_RUN, {{MemberArg::Type::Unsigned}} },
		{ L"->sample_identity", 17, ShaderTargetEvaluationMode::SAMPLE_IDENTITY, {{MemberArg::Type::Unsigned}} },
		{ L"->srv_original_format", 21, ShaderTargetEvaluationMode::DCL_SRV_ORIGINAL_FORMAT, {{
			MemberArg::Type::Unsigned, // Slot ID
		}} },
		{ L"->sample_after_discard", 22, ShaderTargetEvaluationMode::SAMPLE_AFTER_DISCARD, {{
			MemberArg::Type::Unsigned, MemberArg::Type::Unsigned
		}} },
	};

	return SyntaxTarget::ParseTargetMember(members, target, length, temp_target, evaluation_mode, ini_namespace, scope);
}

#pragma region ParseResourceCopyTarget

IniParserResult ResourceCopyTarget::ParseTargetPrefix(const wchar_t*& target, size_t& length)
{
	switch (target[0]) {
	case L'$':
		if ((target[length - 1] == L']') && !wcsncmp(target, L"$pool", 5)) {
			evaluation_mode = ResourceCopyTargetEvaluationMode::VARIABLE;
			target++;
			length--;
			return IniParserResult::TOKEN_FOUND;
		}
	case L'@':
		evaluation_mode = ResourceCopyTargetEvaluationMode::RESOURCE_IDENTITY;
		target++;
		length--;
		return IniParserResult::TOKEN_FOUND;
	case L'#':
		evaluation_mode = ResourceCopyTargetEvaluationMode::POOL_INDEX;
		target++;
		length--;
		return IniParserResult::TOKEN_FOUND;
	}
	return IniParserResult::TOKEN_NOT_FOUND;
}

IniParserResult ResourceCopyTarget::ParseTargetMember(
	const wchar_t*& target, size_t& length, wstring& temp_target, const wstring* ini_namespace, CommandListScope* scope
)
{
	//LogInfo("ParseTargetMember: target=%ls, length=%d\n", target, length);

	if (length < 8 // Smallest possible match is "ib->size", so this check rejects almost everything except custom resources.
		|| !(evaluation_mode & ResourceCopyTargetEvaluationMode::RESOURCE_MASK)) // Members are supported only for Resources.
	{
		return IniParserResult::TOKEN_NOT_FOUND;
	}

	static constexpr MemberInfo members[] = {
		{ L"->mips",           6, ResourceCopyTargetEvaluationMode::RESOURCE_MIPS },
		{ L"->size",           6, ResourceCopyTargetEvaluationMode::RESOURCE_SIZE },
		{ L"->uint",           6, ResourceCopyTargetEvaluationMode::RESOURCE_UINT, {{
			MemberArg::Type::Unsigned  // Byte Offset
		}} },
		{ L"->array",          7, ResourceCopyTargetEvaluationMode::RESOURCE_ARRAY },
		{ L"->index",          7, ResourceCopyTargetEvaluationMode::POOL_INDEX },
		{ L"->width",          7, ResourceCopyTargetEvaluationMode::RESOURCE_WIDTH },
		{ L"->float",          7, ResourceCopyTargetEvaluationMode::RESOURCE_FLOAT, {{
			MemberArg::Type::Unsigned  // Byte Offset
		}} },
		{ L"->offset",         8, ResourceCopyTargetEvaluationMode::RESOURCE_OFFSET },
		{ L"->stride",         8, ResourceCopyTargetEvaluationMode::RESOURCE_STRIDE },
		{ L"->format",         8, ResourceCopyTargetEvaluationMode::RESOURCE_FORMAT },
		{ L"->height",         8, ResourceCopyTargetEvaluationMode::RESOURCE_HEIGHT },
		{ L"->region",         8, ResourceCopyTargetEvaluationMode::RESOURCE_REGION, {{
			MemberArg::Type::Unsigned, // Byte Offset 
			MemberArg::Type::Unsigned  // Byte Size 
		}} },
		{ L"->bindflags",     11, ResourceCopyTargetEvaluationMode::RESOURCE_BIND_FLAGS },
		{ L"->lastframe",     11, ResourceCopyTargetEvaluationMode::POOL_LAST_FRAME },
		{ L"->hashregion",    12, ResourceCopyTargetEvaluationMode::RESOURCE_REGION_HASH, {{
			MemberArg::Type::Unsigned, // Byte Offset 
			MemberArg::Type::Unsigned  // Byte Size 
		}} },
		{ L"->spatialhash",   13, ResourceCopyTargetEvaluationMode::RESOURCE_SPATIAL_HASH, {{
			MemberArg::Type::Unsigned, // X Byte Offset 
			MemberArg::Type::Unsigned, // Y Byte Offset 
			MemberArg::Type::Unsigned, // Z Byte Offset 
			MemberArg::Type::Float     // Cell Size
		}} },
		{ L"->sourcestride",  14, ResourceCopyTargetEvaluationMode::RESOURCE_SOURCE_STRIDE },
		{ L"->elementformat", 15, ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_FORMAT, {{
			MemberArg::Type::String,  // Semantic Name
			MemberArg::Type::Unsigned // Semantic Index
		}} },
		{ L"->elementoffset", 15, ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_OFFSET, {{
			MemberArg::Type::String,  // Semantic Name
			MemberArg::Type::Unsigned // Semantic Index
		}} },
		{ L"->hammingdistance", 17, ResourceCopyTargetEvaluationMode::RESOURCE_HAMMING_DISTANCE, {{
			MemberArg::Type::Filter,  // Dhash Filter
		}} },
		{ L"->fingerprintdistance", 21, ResourceCopyTargetEvaluationMode::RESOURCE_FINGERPRINT_DISTANCE, {{
			MemberArg::Type::Filter,
		}} },
	};

	IniParserResult ret = SyntaxTarget::ParseTargetMember(members, target, length, temp_target, evaluation_mode, ini_namespace, scope);

	if (ret == IniParserResult::TOKEN_FOUND && (evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_HAMMING_DISTANCE ||
		evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_FINGERPRINT_DISTANCE))
		G->track_texture_subresources = true;

	return ret;
}

IniParserResult ResourceCopyTarget::ParseTargetCustomResource(const wchar_t*& target, size_t length, const wstring* ini_namespace, CommandListScope* scope)
{
	//LogInfo("ParseTargetCustomResource: target=%ls, length=%d\n", target, length);
	if (length < 9 || wcsncmp(target, L"resource", 8))
		return IniParserResult::TOKEN_NOT_FOUND;

	// Exit early for non-resource type evaluation modes (essentially on invalid syntax)
	if (!(evaluation_mode & ResourceCopyTargetEvaluationMode::RESOURCE_MASK))
		return IniParserResult::SYNTAX_ERROR;

	// section name should already have been transformed to lower
	// case from ParseCommandList, so our keys will be consistent
	// in the unordered_map:
	wstring resource_id(target);
	wstring namespaced_section;

	CustomResources::iterator res = customResources.end();
	if (get_namespaced_section_name_lower(&resource_id, ini_namespace, &namespaced_section))
		res = customResources.find(namespaced_section);
	if (res == customResources.end())
		res = customResources.find(resource_id);
	if (res == customResources.end())
		return IniParserResult::SYNTAX_ERROR;

	static_custom_resource = &res->second;
	++static_custom_resource->parsed_targets;
	type = ResourceCopyTargetType::CUSTOM_RESOURCE;

	return IniParserResult::TOKEN_FOUND;
}

// Bounds of a range written as "<start>:<end>" inside brackets, for
// PoolFoo[$a:$b] and ps-t[$a:$b] alike. `colon` is their separator in `text`.
// Both bounds are left unset when either expression does not parse.
bool ResourceCopyTarget::ParseRangeBounds(const wstring& text, size_t colon, const wstring* ini_namespace, CommandListScope* scope)
{
	wstring start_text = text.substr(0, colon);
	wstring end_text = text.substr(colon + 1);

	range_start = std::make_unique<CommandListExpression>();
	range_end = std::make_unique<CommandListExpression>();

	if (range_start->parse(&start_text, ini_namespace, scope) && range_end->parse(&end_text, ini_namespace, scope))
		return true;

	range_start.reset();
	range_end.reset();
	return false;
}

IniParserResult ResourceCopyTarget::ParseTargetPool(const wchar_t*& target, size_t length, const wstring* ini_namespace, CommandListScope* scope, bool is_source)
{
	if (length < 5 || wcsncmp(target, L"pool", 4))
		return IniParserResult::TOKEN_NOT_FOUND;

	//LogInfo("ParseTargetPool: target=%ls, length=%d\n", target, length);

	wstring pool_id;
	wstring pool_index_text;

	if (target[length - 1] == L']')
	{
		// Parse PoolName[$id] or PoolName[0]
		const wchar_t* pool_index_open_pos = wcschr(target, L'[');
		if (pool_index_open_pos && pool_index_open_pos > target) {
			pool_index_text = wstring(pool_index_open_pos + 1, target + length - 1);
			length = pool_index_open_pos - target;
			pool_id = wstring(target, target + length);
		}
		else {
			// Invalid syntax (opening `[` not found or located after closing `]`)
			return IniParserResult::SYNTAX_ERROR;
		}
	}
	else if (evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_IDENTITY)
	{
		// Treat @PoolName as POOL_IDENTITY
		evaluation_mode = ResourceCopyTargetEvaluationMode::POOL_IDENTITY;
		pool_id = wstring(target);
	}
	else if (evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_INDEX
			|| evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_SIZE)
	{
		// Treat #PoolName and PoolName->Size as POOL_SIZE
		evaluation_mode = ResourceCopyTargetEvaluationMode::POOL_SIZE;
		pool_id = wstring(target);
	}
	else if (evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE
			|| evaluation_mode == ResourceCopyTargetEvaluationMode::VARIABLE)
	{
		pool_id = wstring(target);
	}

	if (!pool_id.empty())
	{
		wstring namespaced_section;
		CustomResourcePools::iterator con = customResourcePools.end();
		if (get_namespaced_section_name_lower(&pool_id, ini_namespace, &namespaced_section))
			con = customResourcePools.find(namespaced_section);
		if (con == customResourcePools.end())
			con = customResourcePools.find(pool_id);
		if (con != customResourcePools.end())
			custom_resource_pool = &con->second;

		// d3dx_user.ini may refer to pool variables by the path of the
		// declaring ini file instead of its namespace (see
		// persistent_variable_key). Both keys are accepted regardless of
		// the current setting so that switching it migrates saved values:
		if (custom_resource_pool == nullptr && *ini_namespace == G->user_config) {
			auto path_con = custom_resource_pool_path_keys.find(pool_id);
			if (path_con != custom_resource_pool_path_keys.end())
				custom_resource_pool = path_con->second;
		}
	}

	if (custom_resource_pool == nullptr)
		return IniParserResult::SYNTAX_ERROR;

	// No pool index specified, treat target as non-evaluatable pool.
	if (pool_index_text.empty()) {
		type = ResourceCopyTargetType::POOL;
		return IniParserResult::TOKEN_FOUND;
	}

	// Pool range operation. Only DST is supported for now.
	if (pool_index_text == L"*") {
		if (is_source)
			return IniParserResult::SYNTAX_ERROR;
		type = ResourceCopyTargetType::POOL;
		if (evaluation_mode == ResourceCopyTargetEvaluationMode::VARIABLE)
			evaluation_mode = ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_VARIABLE;
		else
			evaluation_mode = ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_RESOURCE;
		return IniParserResult::TOKEN_FOUND;
	}

	// Pool range: PoolFoo[$a:$b], resources only.
	size_t colon = pool_index_text.find(L':');
	if (colon != wstring::npos) {
		if (evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
			return IniParserResult::SYNTAX_ERROR;

		if (!ParseRangeBounds(pool_index_text, colon, ini_namespace, scope))
			return IniParserResult::SYNTAX_ERROR;

		type = ResourceCopyTargetType::POOL;
		evaluation_mode = ResourceCopyTargetEvaluationMode::POOL_RANGE;
		return IniParserResult::TOKEN_FOUND;
	}

	// Handle resource pool index
	if (custom_resource_pool->index_type == PoolIndexType::STATIC)
	{
		// Parse value for STATIC index type.
		float static_pool_index;
		if (!TryParseFloatLiteral(pool_index_text, static_pool_index))
			return IniParserResult::SYNTAX_ERROR;

		// Statically resolve custom resource or variable from pool.
		switch (evaluation_mode)
		{
		case ResourceCopyTargetEvaluationMode::VARIABLE:
			//LogInfo("ParseTargetPool: STATIC VARIABLE pool_index=%f\n", static_pool_index);
			static_pool_variable = custom_resource_pool->GetVariable(static_pool_index, false, false, !is_source);
			type = ResourceCopyTargetType::VARIABLE;
			return IniParserResult::TOKEN_FOUND;

		default:
			//LogInfo("ParseTargetPool: STATIC RESOURCE pool_index=%f\n", static_pool_index);
			static_custom_resource = custom_resource_pool->GetResource(static_pool_index, false, false, !is_source);
			type = ResourceCopyTargetType::CUSTOM_RESOURCE;
			return IniParserResult::TOKEN_FOUND;
		}
	}
	else
	{
		// Parse expression for any dynamic index type.
		pool_dynamic_index_expression = std::make_unique<CommandListExpression>();
		if (!pool_dynamic_index_expression->parse(&pool_index_text, ini_namespace, scope)) {
			pool_dynamic_index_expression.reset();
			return IniParserResult::SYNTAX_ERROR;
		}

		// Custom resource or variable will be resolved dynamically by operation parser.
		switch (evaluation_mode)
		{
		case ResourceCopyTargetEvaluationMode::VARIABLE:
			//LogInfo("ParseTargetPool: DYNAMIC VARIABLE pool_index_text=%ls\n", pool_index_text.c_str());
			type = ResourceCopyTargetType::VARIABLE;
			return IniParserResult::TOKEN_FOUND;

		default:
			//LogInfo("ParseTargetPool: DYNAMIC RESOURCE pool_index_text=%ls\n", pool_index_text.c_str());
			type = ResourceCopyTargetType::CUSTOM_RESOURCE;
			return IniParserResult::TOKEN_FOUND;
		}
	}

	return IniParserResult::SYNTAX_ERROR;
}

static constexpr bool is_shader_resource(wchar_t shader_type) {
	switch (shader_type) {
		case L'v': case L'h': case L'd': case L'g': case L'p': case L'c':
		return true;
	default:
		return false;
	}
}

constexpr bool token_equals(const wchar_t* str, size_t len, const wchar_t* token, size_t token_len)
{
	return len == token_len && wmemcmp(str, token, token_len) == 0;
}

// Slot given in brackets: ps-t[$i] (any slot type) or ps-t[$a:$b] (t, u, cb).
IniParserResult ResourceCopyTarget::ParseTargetSlotExpression(const wchar_t* text, size_t length, const wstring* ini_namespace, CommandListScope* scope)
{
	struct SlotTypeInfo {
		const wchar_t* keyword; // Follows the stage letter when has_stage
		size_t len;
		ResourceCopyTargetType type;
		bool has_stage;
		bool range_allowed;
		unsigned max_slot_count;
	};

	static constexpr SlotTypeInfo slot_types[] = {
		{ L"o",    1, ResourceCopyTargetType::RENDER_TARGET,         false, false, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT            },
		{ L"vb",   2, ResourceCopyTargetType::VERTEX_BUFFER,         false, false, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT         },
		{ L"so",   2, ResourceCopyTargetType::STREAM_OUTPUT,         false, false, D3D11_SO_STREAM_COUNT                             },
		{ L"s-t",  3, ResourceCopyTargetType::SHADER_RESOURCE,       true,  true,  D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT      },
		{ L"s-u",  3, ResourceCopyTargetType::UNORDERED_ACCESS_VIEW, true,  true,  D3D11_1_UAV_SLOT_COUNT                            },
		{ L"s-cb", 4, ResourceCopyTargetType::CONSTANT_BUFFER,       true,  true,  D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT },
	};

	const wchar_t* open = wmemchr(text, L'[', length);
	if (!open || text[length - 1] != L']')
		return IniParserResult::TOKEN_NOT_FOUND;

	size_t prefix_len = open - text;
	const SlotTypeInfo* info = nullptr;
	for (const auto& t : slot_types) {
		if (t.has_stage) {
			if (prefix_len == t.len + 1 && is_shader_resource(text[0]) && !wmemcmp(text + 1, t.keyword, t.len)) {
				shader_type = text[0];
				info = &t;
				break;
			}
		} else if (prefix_len == t.len && !wmemcmp(text, t.keyword, t.len)) {
			info = &t;
			break;
		}
	}
	if (!info)
		return IniParserResult::TOKEN_NOT_FOUND;

	if (info->type == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW && shader_type != L'p' && shader_type != L'c')
		return IniParserResult::SYNTAX_ERROR;

	type = info->type;
	max_slot = info->max_slot_count;

	wstring inner(open + 1, text + length - 1);

	ResourceFilterTarget filter;
	if (filter.ParseTarget(inner.c_str(), false, ini_namespace, scope)) {
		slot_filter = filter.GetFilter();
		evaluation_mode = ResourceCopyTargetEvaluationMode::SLOT_FILTER;
		return IniParserResult::TOKEN_FOUND;
	}

	size_t colon = inner.find(L':');

	if (colon == wstring::npos) {
		slot_expression = std::make_unique<CommandListExpression>();
		if (!slot_expression->parse(&inner, ini_namespace, scope)) {
			slot_expression.reset();
			return IniParserResult::SYNTAX_ERROR;
		}
		return IniParserResult::TOKEN_FOUND;
	}

	if (!info->range_allowed || evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
		return IniParserResult::SYNTAX_ERROR;

	if (!ParseRangeBounds(inner, colon, ini_namespace, scope))
		return IniParserResult::SYNTAX_ERROR;

	evaluation_mode = ResourceCopyTargetEvaluationMode::SLOT_RANGE;
	return IniParserResult::TOKEN_FOUND;
}

IniParserResult ResourceCopyTarget::ParseTargetPipelineSlot(const wchar_t*& target, size_t length, bool is_source, const wstring* ini_namespace, CommandListScope* scope)
{
	//LogInfo("ParseTargetPipelineSlot: target=%ls, length=%d, is_source=%d\n", target, length, is_source);

	int ret, len;

	if (length > 2 && target[length - 1] == L']') {
		IniParserResult expression_ret = ParseTargetSlotExpression(target, length, ini_namespace, scope);
		if (expression_ret != IniParserResult::TOKEN_NOT_FOUND)
			return expression_ret;
	}

	struct TargetInfo {
		const wchar_t* keyword;
		size_t len;
		ResourceCopyTargetType type;
		bool source_only;
		bool parse_shader = false;
		unsigned max_slot_count = 0;
	};

	static constexpr TargetInfo targets[] = {
		{ L"ib",            2, ResourceCopyTargetType::INDEX_BUFFER,          false                                                           },
		// o7 (length: min = 2, max = 2)
		{ L"o%u%n",         2, ResourceCopyTargetType::RENDER_TARGET,         false, false, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT            },
		// XXX: Any reason to allow access to sequential swap chains? Given
		// they either won't exist or are read only I can't think of one.
		{ L"bb",            2, ResourceCopyTargetType::SWAP_CHAIN,            true,                                                           },
		{ L"od",            2, ResourceCopyTargetType::DEPTH_STENCIL_TARGET,  false,                                                          },
		// vb31 (length: min = 3, max = 4)
		{ L"vb%u%n",        3, ResourceCopyTargetType::VERTEX_BUFFER,         false, false, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT         },
		// so3 (length: min = 3, max = 3)
		{ L"so%u%n",        3, ResourceCopyTargetType::STREAM_OUTPUT,         false, false, D3D11_SO_STREAM_COUNT                             },
		{ L"this",          4, ResourceCopyTargetType::THIS_RESOURCE,         false,                                                          },
		{ L"null",          4, ResourceCopyTargetType::EMPTY,                 true,                                                           },
		{ L"r_bb",          4, ResourceCopyTargetType::REAL_SWAP_CHAIN,       true,                                                           },
		{ L"f_bb",          4, ResourceCopyTargetType::FAKE_SWAP_CHAIN,       true,                                                           },
		// vs-t127 (length: min = 5, max = 7)
		{ L"%lcs-t%u%n",    5, ResourceCopyTargetType::SHADER_RESOURCE,       false,  true, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT      },
		// cs-u7 (length: min = 5, max = 5)
		{ L"%lcs-u%u%n",    5, ResourceCopyTargetType::UNORDERED_ACCESS_VIEW, false,  true, D3D11_1_UAV_SLOT_COUNT                            },
		// vs-cb13 (length: min = 6, max = 7)
		{ L"%lcs-cb%u%n",   6, ResourceCopyTargetType::CONSTANT_BUFFER,       false,  true, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT },
		// Alternate means to assign IniParams
		{ L"iniparams",     9, ResourceCopyTargetType::INI_PARAMS,            true,                                                           }, 
		{ L"cursor_mask",  11, ResourceCopyTargetType::CURSOR_MASK,           true,                                                           },
		{ L"cursor_color", 12, ResourceCopyTargetType::CURSOR_COLOR,          true,                                                           },

		// vs-s15 is not here: samplers are not resources, see parse_sampler_binding()
	};

	// Consume member keyword (adjust `target` and `length` accordingly).
	bool found = false;
	for (const auto& t : targets) {
		// Targets are listed by ASC length. Exit loop if token length is shorter than minimal length of current target.
		if (length < t.len)
			break;
		// Skip to next target if this one has to be a source (rhd), but destination (lhd) is being parsed (avoids unneeded "wmemcmp" calls).
		if (t.source_only && !is_source)
			continue;
		// Match token against pattern with shader type and slot id.
		if (t.parse_shader) {
			ret = swscanf_s(target, t.keyword, &shader_type, 1, &slot, &len);
			if (ret == 2 && len == length && slot < t.max_slot_count) {
				type = t.type;
				if (type == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW) {
					// These views are only valid for pixel and compute shaders:
					if (shader_type != L'p' && shader_type != L'c') {
						return IniParserResult::SYNTAX_ERROR;
					}
				}
				//LogInfo("ParseTargetPipelineSlot: TOKEN_FOUND target=%ls, shader_type=%lc, slot=%d\n", t.keyword, shader_type, slot);
				return is_shader_resource(shader_type) ? IniParserResult::TOKEN_FOUND : IniParserResult::SYNTAX_ERROR;
			}
		}
		// Match token against pattern with slot id only.
		else if (t.max_slot_count) 
		{
			ret = swscanf_s(target, t.keyword, &slot, &len);
			if (ret == 1 && len == length && slot < t.max_slot_count) {
				type = t.type;
				//LogInfo("ParseTargetPipelineSlot: TOKEN_FOUND target=%ls, slot=%d\n", t.keyword, slot);
				return IniParserResult::TOKEN_FOUND;
			}
		}
		// Match token against exact string.
		else if (token_equals(target, length, t.keyword, t.len)) {
			type = t.type;

			if (type & ResourceCopyTargetType::SWAP_CHAIN_MASK) {
				// Holding a reference on the back buffer will prevent
				// ResizeBuffers() from working, so forbid caching any views of
				// the back buffer. Leaving it bound could also be a problem,
				// but since this is usually only used from custom shader
				// sections they will take care of unbinding it automatically:
				forbid_view_cache = true;
			}

			//LogInfo("ParseTargetPipelineSlot: TOKEN_FOUND target=%ls\n", t.keyword);
			return IniParserResult::TOKEN_FOUND;
		}
	}

	return IniParserResult::TOKEN_NOT_FOUND;
}

bool contains_whitespace(const wchar_t* str, size_t len)
{
	while (len--)
		if (iswspace(*str++))
			return true;
	return false;
}

bool ResourceCopyTarget::IsRange() const
{
	return evaluation_mode == ResourceCopyTargetEvaluationMode::SLOT_RANGE
		|| evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_RANGE;
}

bool ResourceCopyTarget::AcceptParsedTarget(IniParserResult ret, bool allow_range) const
{
	return ret == IniParserResult::TOKEN_FOUND && (allow_range || !IsRange());
}

bool ResourceCopyTarget::ParseTarget(const wchar_t *target, bool is_source, const wstring *ini_namespace, CommandListScope* scope, bool allow_custom, bool allow_range)
{
	IniParserResult ret;
	size_t length = wcslen(target);
	std::wstring temp_target;

	if (!target || length < 2)
		return false;

	//LogInfo("ParseTarget: `%ls` allow_custom=%d, is_source=%d\n", target, allow_custom, is_source);

	if (allow_custom)
	{
		// Consume an optional target prefix (`@` or `#` or `$`).
		ret = ParseTargetPrefix(target, length);
		//LogInfo("ParseTarget: %d at ParseTargetPrefix\n", ret);
		if (ret == IniParserResult::SYNTAX_ERROR)
			return false;

		// Parse pool variable early.
		if (evaluation_mode == ResourceCopyTargetEvaluationMode::VARIABLE)
		{
			// Parse pool variable (e.g. `$PoolFoo[0]`).
			ret = ParseTargetPool(target, length, ini_namespace, scope, is_source);
			//LogInfo("ParseTarget: %d at ParseTargetPool\n", ret);
			return AcceptParsedTarget(ret, allow_range);
		}

		// Consume an optional resource member suffix (e.g. `->HashRegion(0, 16)` or `->Length`).
		ret = ParseTargetMember(target, length, temp_target, ini_namespace, scope);
		//LogInfo("ParseTarget: %d at ParseTargetMember\n", ret);
		if (ret == IniParserResult::SYNTAX_ERROR)
			return false;

		// Parse the remainder as a custom resource (e.g. `ResourceFoo`).
		ret = ParseTargetCustomResource(target, length, ini_namespace, scope);
		//LogInfo("ParseTarget: %d at ParseTargetCustomResource\n", ret);
		if (ret != IniParserResult::TOKEN_NOT_FOUND)
			return AcceptParsedTarget(ret, allow_range);

		// Parse the remainder as a resource pool (e.g. `PoolFoo`).
		ret = ParseTargetPool(target, length, ini_namespace, scope, is_source);
		//LogInfo("ParseTarget: %d at ParseTargetPool\n", ret);
		if (ret != IniParserResult::TOKEN_NOT_FOUND)
			return AcceptParsedTarget(ret, allow_range);
	}

	// Parse the remainder as a pipeline slot (e.g. `vb0`, `this`, `null`).
	ret = ParseTargetPipelineSlot(target, length, is_source, ini_namespace, scope);
	//LogInfo("ParseTarget: %d at ParseTargetPipelineSlot\n", ret);
	if (ret != IniParserResult::TOKEN_NOT_FOUND)
		return AcceptParsedTarget(ret, allow_range);

	//LogInfo("ParseTarget: 0 at END\n");
	return false;
}

#pragma endregion ParseResourceCopyTarget


#pragma region DeferredBindFlags

// (src, dst) pairs of custom resources linked by a reference copy during the
// current config load. src must eventually carry every bind flag dst carries.
static std::vector<std::pair<CustomResource*, CustomResource*>> deferred_bind_flags;

static void DeferBindFlagsPropagation(CustomResource* src, CustomResource* dst)
{
	if (src && dst && src != dst)
		deferred_bind_flags.emplace_back(src, dst);
}

void ClearDeferredBindFlags()
{
	deferred_bind_flags.clear();
}

void PropagateDeferredBindFlags()
{
	// A chain like "ResourceA = ref ResourceB" + "ps-t0 = ref ResourceA" can
	// be parsed in either order, and the one-hop propagation done while
	// parsing only sees the flags dst has at that moment. Walk the edges
	// until nothing changes so flags flow through the whole chain
	// regardless of parse order.
	bool changed;
	do {
		changed = false;
		for (const auto& edge : deferred_bind_flags) {
			CustomResource* src = edge.first;
			CustomResource* dst = edge.second;

			if (!(dst->bind_flags & ~src->bind_flags) && !(dst->misc_flags & ~src->misc_flags))
				continue;

			D3D11_BIND_FLAG old_bind_flags = src->bind_flags;
			D3D11_RESOURCE_MISC_FLAG old_misc_flags = src->misc_flags;

			// Incompatible flags (e.g. constant_buffer) are warned about by
			// AddFlags and leave src unchanged, so they cannot loop forever.
			src->AddFlags(dst->bind_flags, dst->misc_flags, true);

			if (src->bind_flags != old_bind_flags || src->misc_flags != old_misc_flags)
				changed = true;
		}
	} while (changed);

	deferred_bind_flags.clear();
}

#pragma endregion DeferredBindFlags


#pragma region PoolCopyOperation

static CommandListCommand* parse_pool_copy_operation(
	const wchar_t* section, ResourceCopyTarget& dst, ResourceCopyTarget& src, ResourceCopyOptions options, CommandList* command_list, const wstring* ini_namespace
)
{
	//LogInfoW(L"parse_pool_copy_operation dst_type=%ls, dst_mode=%ls, src_type=%ls, src_mode=%ls\n",
	//	lookup_enum_name(ResourceCopyTargetTypeNames, dst.type), lookup_enum_name(ResourceCopyTargetEvaluationModeNames, dst.evaluation_mode),
	//	lookup_enum_name(ResourceCopyTargetTypeNames, src.type), lookup_enum_name(ResourceCopyTargetEvaluationModeNames, src.evaluation_mode));

	switch (src.type)
	{
	case ResourceCopyTargetType::POOL:
		if (!(options & ResourceCopyOptions::COPY_TYPE_MASK))
			// Pool can be copied only to another pool, prefer proxy mode by default.
			options |= ResourceCopyOptions::REFERENCE;
		else if (options & ResourceCopyOptions::COPY) {
			// Cannot use `copy` for pool to pool, only `ref` and `copy_desc` are supported.
			LogOverlayW(LOG_WARNING, L"Cannot copy `%ls` to `%ls` (deep `copy` is not supported)\n - [% ls] @[% ls]\n", src.custom_resource_pool->name.c_str(), dst.custom_resource_pool->name.c_str(), section, ini_namespace->c_str());
			return nullptr;
		}
		src.custom_resource_pool->PropagateFlags(dst.custom_resource_pool->resource_template->bind_flags, dst.custom_resource_pool->resource_template->misc_flags);
		DeferBindFlagsPropagation(src.custom_resource_pool->resource_template, dst.custom_resource_pool->resource_template);
		break;

	case ResourceCopyTargetType::EMPTY:
		break;

	default:
		return nullptr;
	}

	PoolCopyOperation* operation = new PoolCopyOperation();

	operation->src = std::move(src);
	operation->dst = std::move(dst);
	operation->options = options;

	return operation;
}

void PoolCopyOperation::CopyPoolToPool(CommandListState* state)
{
	// Operation enters "failed" state when recursively resolved SRC root is DST.
	// It allows to bail on cyclic reference to avoid runtime overhead from warnings spam.
	if (failed_root) {
		if (src.custom_resource_pool && failed_root != src.custom_resource_pool->ResolvePool())
			failed_root = nullptr;  // Recover from "failed" state if SRC root changed.
		else
			return;
	}

	if (options & ResourceCopyOptions::COPY_MASK)
	{
		if (options & ResourceCopyOptions::COPY_DESC) {
			COMMAND_LIST_LOG(state, "  copying pool metadata\n");
			dst.custom_resource_pool->CopyMetadataFrom(*src.custom_resource_pool);
		}
	}
	else {
		COMMAND_LIST_LOG(state, "  copying pool by reference\n");
		if (!dst.custom_resource_pool->SetSourcePool(src.custom_resource_pool)) {
			// Cyclic reference encountered. Enter "failed" state.
			failed_root = src.custom_resource_pool->ResolvePool();
		}
	}
}

void PoolCopyOperation::run(CommandListState* state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	// Pools change without going through SetResource():
	invalidate_resolved_resources(state);

	switch (src.type)
	{
	case ResourceCopyTargetType::POOL:
		CopyPoolToPool(state);
		return;

	case ResourceCopyTargetType::EMPTY:
		switch (dst.evaluation_mode)
		{
		case ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_RESOURCE:
			// Set all pool resourcers to null.
			dst.custom_resource_pool->ResetElements(PoolElement::ResetType::Resource);
			return;

		case ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_VARIABLE:
			// Set all pool variables to `pool_variable_default_value`.
			dst.custom_resource_pool->ResetElements(PoolElement::ResetType::Variable);
			return;

		default:
			// Reset pool index metadata and proxy state.
			dst.custom_resource_pool->ResetPool(false);
			return;
		}
	}
}

#pragma endregion PoolCopyOperation


#pragma region SlotFilterOperation

// Release any SRV references still held by the cache when it is destroyed.
InitialTexturesSnapshot::~InitialTexturesSnapshot()
{
	Clear();
}

void InitialTexturesSnapshot::ResetMatches()
{
	if (active)
		std::fill(accepted.begin() + first_srv_slot, accepted.begin() + last_srv_slot + 1, Match{});
}

// Release the references acquired by the most recent snapshot and reset its state.
void InitialTexturesSnapshot::Clear()
{
	if (!active)
		return;

	// Snapshot references are confined to the recorded pixel-shader SRV range.
	for (UINT slot = first_srv_slot; slot <= last_srv_slot; ++slot)
	{
		if (initial_textures[slot])
		{
			// Release the reference acquired by PSGetShaderResources.
			initial_textures[slot]->Release();
			initial_textures[slot] = nullptr;
			srv_format[slot] = DXGI_FORMAT_UNKNOWN;
			if (dhashes) (*dhashes)[slot].view = nullptr;
			if (fingerprints) (*fingerprints)[slot].view = nullptr;
		}
	}

	active = false;
}

// Resolve the binding metadata for the pixel shader currently bound to the context.
// Returns nullptr if the current shader or its binding metadata cannot be found.
const ShaderBindings* ResolvePixelShaderBindings(CommandListState* state)
{
	if (!state || !state->mHackerContext)
		return nullptr;

	ID3D11PixelShader* shader = state->mHackerContext->mCurrentPixelShaderHandle.Get();

	if (!shader)
		return state->mHackerContext->Dx12CurrentShaderBindings(L'p');

	const ShaderBindings *bindings;
	if (!state->mHackerContext->BoundShaderInfo(shader, nullptr, &bindings))
		return nullptr;
	return bindings;
}

void InitialTexturesSnapshot::SnapshotInitialTextures(CommandListState* state)
{
	if (!state || !state->mHackerContext || !state->mOrigContext1)
		return;

	const unsigned current_frame_number = G->frame_no;
	const unsigned current_call_number = state->mHackerContext->GetCallNumber();

	// A snapshot is taken at most once per draw.
	if (active)
	{
        // A snapshot is reusable only within the same frame AND draw.
        if (frame_number == current_frame_number && call_number == current_call_number)
			return;

		// Clear existing snapshot.
		Clear();
	}

	// Mark the snapshot as active for this draw.
	active = true;
	frame_number = current_frame_number;
	call_number = current_call_number;

	// Resolve the resource slots declared by the currently bound pixel shader.
	const ShaderBindings* bindings = ResolvePixelShaderBindings(state);

	// Without a full binding table, snapshot the entire D3D12 SRV range.
	if (!bindings && state->mHackerContext->IsDx12ShimContext())
	{
		first_srv_slot = 0;
		last_srv_slot = SLOT_COUNT - 1;
		state->mOrigContext1->PSGetShaderResources(0, SLOT_COUNT, initial_textures.data());
		ResetMatches();
		return;
	}

	if (!bindings || !bindings->resource_slots.count)
		return;

	const auto& range = bindings->resource_slots;

	// Remember the complete range so matching and restoration use the same slots.
	// The range may include slots that are not declared as SRVs.
	first_srv_slot = range.first;
	last_srv_slot = range.last;

	const auto& resources = bindings->resources;

	UINT slot = range.first;

	while (slot <= range.last)
	{
		// Skip slots not declared as SRVs by this shader.
		while (slot <= range.last && !(static_cast<float>(resources[slot].type) > 0.0f))
			++slot;

		if (slot > range.last)
			break;

		// Collect a contiguous run of declared SRV slots.
		// Querying contiguous runs avoids requesting undeclared slots.
		const UINT first = slot;

		while (slot <= range.last && static_cast<float>(resources[slot].type) > 0.0f)
			++slot;

		const UINT count = slot - first;

		// PSGetShaderResources AddRefs each returned non-null view.
		// These references are retained by the cache until next SnapshotInitialTextures or Clear.
		GetCommandListSrvs(state, L'p', first, count, initial_textures.data() + first);

	}
	ResetMatches();
}

// Capture the initial pixel-shader SRV references for the current draw.
// This snapshot is shared by all TextureOverrideOperations executed during the draw.
void SnapshotInitialTexturesOperation::run(CommandListState* state)
{
	if (!state || !state->mHackerContext)
		return;

	InitialTexturesSnapshot& snapshot = state->mHackerContext->GetInitialTexturesSnapshot();

	snapshot.SnapshotInitialTextures(state);
}

// Configure the source and destination targets used to restore initial SRV references.
RestoreInitialTexturesOperation::RestoreInitialTexturesOperation()
{
	// The initial texture reference is the source.
	src.type = ResourceCopyTargetType::SHADER_RESOURCE;
	src.evaluation_mode = ResourceCopyTargetEvaluationMode::RESOURCE;

	// Restore the reference to the corresponding pixel-shader SRV slot.
	dst.type = ResourceCopyTargetType::SHADER_RESOURCE;
	dst.evaluation_mode = ResourceCopyTargetEvaluationMode::RESOURCE;
	dst.shader_type = L'p';

	// Restore references rather than copying resource contents.
	options = ResourceCopyOptions::REFERENCE;
}

// Restore all initial pixel-shader SRV references captured by the current draw.
void RestoreInitialTexturesOperation::run(CommandListState* state)
{
	if (!state || !state->mHackerContext)
		return;

	InitialTexturesSnapshot& snapshot = state->mHackerContext->GetInitialTexturesSnapshot();

	// Only active snapshot can be restored.
	if (!snapshot.active)
		return;

	// The snapshot must be restored using the same frame AND draw in which it was captured.
	// Clear it if that invariant has been violated.
	if (snapshot.frame_number != G->frame_no || snapshot.call_number != state->mHackerContext->GetCallNumber())
	{
		assert(false);
		snapshot.Clear();
		return;
	}

	// A slot that still has its initial SRV needs nothing
	ID3D11ShaderResourceView* bound[InitialTexturesSnapshot::SLOT_COUNT];
	GetCommandListSrvs(state, L'p', snapshot.first_srv_slot,
		snapshot.last_srv_slot - snapshot.first_srv_slot + 1, bound + snapshot.first_srv_slot);

	for (UINT slot = snapshot.first_srv_slot; slot <= snapshot.last_srv_slot; ++slot)
	{
		ID3D11ShaderResourceView* initial_srv = snapshot.initial_textures[slot];

		if (bound[slot])
			bound[slot]->Release();

		// Ignore undeclared slots and declared slots that had no bound SRV.
		if (!initial_srv || bound[slot] == initial_srv)
			continue;

		// Retrieve the resource associated with the initial SRV.
		ID3D11Resource* initial_resource = nullptr;
		initial_srv->GetResource(&initial_resource);

		if (!initial_resource)
			continue;

		// Restore this slot through the inherited resource-copy mechanism.
		dst.slot = slot;

		CopyResourceToResource(state, ResourceCopyInfo(initial_resource, initial_srv));

		initial_resource->Release();
	}

	// All SRV slots were reset to initial textures, any existing matches data is now obsolete.
	snapshot.ResetMatches();
}

static unsigned texture_distance(const ResourceFilter &filter, const TextureHash &hash)
{
	if (filter.match_fingerprint)
		return filter.match_fingerprint->distance(std::get<TextureFingerprint>(hash.value));
	return HammingDistance(filter.match_dhash, std::get<uint64_t>(hash.value));
}

static bool matches_texture_format(const ResourceFilter &filter, DXGI_FORMAT format)
{
	if (filter.match_format != DXGI_FORMAT_UNKNOWN)
		return format == filter.match_format;
	return !filter.match_fingerprint || !TextureFingerprint::requires_format(format);
}

static unsigned find_best_texture(CommandListState *state, const ResourceFilter &filter,
	std::array<unsigned, InitialTexturesSnapshot::SLOT_COUNT> &distances)
{
	auto &snapshot = state->mHackerContext->GetInitialTexturesSnapshot();
	const bool fingerprint = filter.match_fingerprint.has_value();
	auto &cache = fingerprint ? snapshot.fingerprints : snapshot.dhashes;
	if (!cache)
		cache = std::make_unique<InitialTexturesSnapshot::Queries>();

	std::array<TextureHashQuery*, InitialTexturesSnapshot::SLOT_COUNT> requests;
	UINT count = 0;
	for (UINT slot = snapshot.first_srv_slot; slot <= snapshot.last_srv_slot; ++slot) {
		auto *srv = snapshot.initial_textures[slot];
		if (!srv)
			continue;
		auto &format = snapshot.srv_format[slot];
		if (format == DXGI_FORMAT_UNKNOWN) {
			D3D11_SHADER_RESOURCE_VIEW_DESC desc;
			srv->GetDesc(&desc);
			format = desc.Format;
		}
		if (!matches_texture_format(filter, format))
			continue;
		auto &query = (*cache)[slot];
		if (query.view)
			continue;
		query = {};
		query.view = srv;
		if (fingerprint)
			query.hash.value = TextureFingerprint{};
		srv->GetResource(&query.resource);
		if (query.resource)
			requests[count++] = &query;
	}
	if (count) {
		GetTextureHashes(state->mHackerContext, {requests.data(), count});
		for (UINT i = 0; i < count; ++i)
			requests[i]->resource->Release();
	}

	distances.fill(UINT_MAX);
	unsigned best = UINT_MAX, second = UINT_MAX;
	UINT winner = 0;
	bool pending = false;
	for (UINT slot = snapshot.first_srv_slot; slot <= snapshot.last_srv_slot; ++slot) {
		auto &query = (*cache)[slot];
		if (!query.view || !matches_texture_format(filter, snapshot.srv_format[slot]))
			continue;
		pending |= query.pending;
		if (!query.known)
			continue;
		const unsigned distance = texture_distance(filter, query.hash);
		distances[slot] = distance;
		if (distance < best) {
			second = best;
			best = distance;
			winner = slot;
		} else if (fingerprint && distance < second && (distance != best ||
			query.sample != (*cache)[winner].sample)) {
			second = distance;
		}
	}
	if (!fingerprint)
		return pending && best != 0 ? UINT_MAX : best;
	// Repeated bindings of one sample may tie. Distinct samples must have a clear winner.
	return pending || best == UINT_MAX || 2 * best >= second ? UINT_MAX : best;
}

void SlotFilterOperation::OverrideMatchingTextures(CommandListState* state)
{
	if (!state || !state->mHackerContext || !dst.slot_filter)
		return;

	InitialTexturesSnapshot& snapshot = state->mHackerContext->GetInitialTexturesSnapshot();

	unsigned current_call_number = state->mHackerContext->GetCallNumber();

	// All matching operations must use the snapshot captured for the current draw.
	if (!snapshot.active || snapshot.frame_number != G->frame_no || snapshot.call_number != current_call_number)
	{
		// Try to capture a snapshot automatically.
		snapshot.SnapshotInitialTextures(state);

		if (!snapshot.active || snapshot.frame_number != G->frame_no || snapshot.call_number != current_call_number)
		{
			assert(false);
			return;
		}
	}

	ResourceFilter* slot_filter = dst.GetSlotFilter();

	if (slot_filter->match_distance < 0)
		return;
	const bool fingerprint = slot_filter->match_fingerprint.has_value();
	const unsigned limit = fingerprint ? unsigned(slot_filter->match_distance) :
		static_cast<unsigned>((1.0f - slot_filter->match_confidence) * 64.0f);
	std::array<unsigned, SLOT_COUNT> distances;
	const unsigned best = find_best_texture(state, *slot_filter, distances);
	if (best > limit)
		return;

	ResourceCopyInfo source_info;
	Microsoft::WRL::ComPtr<ID3D11Resource> source_resource;
	source_resource.Attach(src.GetResource(state, &source_info, &dst));
	source_info.resource = source_resource.Get();
	Microsoft::WRL::ComPtr<ID3D11View> source_view;
	source_view.Attach(source_info.view);
	if (!source_info.resource && src.type != ResourceCopyTargetType::EMPTY)
		return;

	for (UINT slot = snapshot.first_srv_slot; slot <= snapshot.last_srv_slot; ++slot) {
		auto &previous = snapshot.accepted[slot];
		// An accepted fingerprint takes precedence across metrics, regardless of command order.
		if (distances[slot] != best || (previous.fingerprint == fingerprint ? best > previous.distance : previous.fingerprint))
			continue;
		dst.slot = slot;
		if (CopyResourceToResource(state, source_info))
			previous = {best, fingerprint};
	}
}

void SlotFilterOperation::run(CommandListState* state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	OverrideMatchingTextures(state);
}

#pragma endregion SlotFilterOperation


#pragma region ParseResourceCopyOperation

static CommandListCommand* parse_resource_copy_operation(
	const wchar_t* section, ResourceCopyTarget& dst, ResourceCopyTarget& src, ResourceCopyOptions options, CommandList* command_list, const wstring* ini_namespace
)
{
	//LogInfoW(L"parse_resource_copy_operation dst_type=%ls, dst_mode=%ls, src_type=%ls, src_mode=%ls\n",
	//	lookup_enum_name(ResourceCopyTargetTypeNames, dst.type), lookup_enum_name(ResourceCopyTargetEvaluationModeNames, dst.evaluation_mode),
	//	lookup_enum_name(ResourceCopyTargetTypeNames, src.type), lookup_enum_name(ResourceCopyTargetEvaluationModeNames, src.evaluation_mode));

	if (!(options & ResourceCopyOptions::COPY_TYPE_MASK)) {
		// If the copy method was not speficied make a guess.
		// References aren't always safe (e.g. a resource can't be both
		// an input and an output), and a resource may not have been
		// created with the right usage flags, so we'll err on the side
		// of doing a full copy if we aren't fairly sure.
		//
		// If we're merely copying a resource from one shader to
		// another without changnig the usage (e.g. giving the vertex
		// shader access to a constant buffer or texture from the pixel
		// shader) a reference is probably safe (unless the game
		// reassigns it to a different usage later and doesn't know
		// that our reference is still bound somewhere), but it would
		// not be safe to give a vertex shader access to the depth
		// buffer of the output merger stage, for example.
		//
		// If we are copying a resource into a custom resource (e.g.
		// for use from another draw call), do a full copy by default
		// in case the game alters the original.
		//
		// If we are assigning a render target, do so by reference
		// since we probably want the result reflected in the resource
		// we assigned to it. Mostly this would already work due to the
		// custom resource rules, but adding this rule should make
		// assigning the back buffer to a render target work.
		if (dst.type == ResourceCopyTargetType::CUSTOM_RESOURCE
			|| dst.type == ResourceCopyTargetType::POOL)
			options |= ResourceCopyOptions::COPY;
		else if (dst.type == ResourceCopyTargetType::RENDER_TARGET)
			options |= ResourceCopyOptions::REFERENCE;
		else if (src.type == ResourceCopyTargetType::CUSTOM_RESOURCE)
			options |= ResourceCopyOptions::REFERENCE;
		else if (src.type == dst.type)
			options |= ResourceCopyOptions::REFERENCE;
		else if (dst.type == ResourceCopyTargetType::SHADER_RESOURCE
				&& (src.type == ResourceCopyTargetType::INI_PARAMS
					|| src.type == ResourceCopyTargetType::CURSOR_MASK
					|| src.type == ResourceCopyTargetType::CURSOR_COLOR))
			options |= ResourceCopyOptions::REFERENCE;
		else
			options |= ResourceCopyOptions::COPY;
	}

	// FIXME: If custom resources are copied to other custom resources by
	// reference that are in turn bound to the pipeline we may not
	// propagate all the bind flags correctly depending on the order
	// everything is parsed. We'd need to construct a dependency graph
	// to fix this, but it's not clear that this combination would really
	// be used in practice, so for now this will do. Update: We now
	// or in the bind flags in use when the custom resource is first
	// Substantiate()ed, which will cover most of these missing cases - the
	// remaining exceptions would be where differing bind flags are used at
	// different times and we still can't deduce it here
	// FIXME: The constant buffer bind flag can't be combined with others
	if (src.type == ResourceCopyTargetType::CUSTOM_RESOURCE && (options & ResourceCopyOptions::REFERENCE)) {
		CustomResource* src_custom_resource = src.GetCustomResource(nullptr, true);
		D3D11_RESOURCE_MISC_FLAG misc_flags = (D3D11_RESOURCE_MISC_FLAG)0;
		D3D11_BIND_FLAG bind_flags = dst.BindFlags(NULL, &misc_flags);
		if (!src_custom_resource->AddFlags(bind_flags, misc_flags, true)) {
			LogOverlayW(LOG_WARNING, L"To use resources with incompatible flags explicitly add 'copy' keyword, e.g. 'vs-cb0 = copy ResourceRWBufferCB'\n - [%ls] @ [%ls]\n", section, ini_namespace->c_str());
			return nullptr;
		}
		// dst may gain more flags from sections parsed after this one,
		// resolved by PropagateDeferredBindFlags() once parsing is complete.
		if (dst.type == ResourceCopyTargetType::CUSTOM_RESOURCE || dst.type == ResourceCopyTargetType::POOL)
			DeferBindFlagsPropagation(src_custom_resource, dst.GetCustomResource(nullptr));
	}

	if (dst.type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
		CustomResource* dst_custom_resource = dst.GetCustomResource(nullptr);
		if (dst_custom_resource)
			dst_custom_resource->written_by_command_list = true;
	}

	if (options == ResourceCopyOptions::COPY && src.type == ResourceCopyTargetType::CUSTOM_RESOURCE
			&& src.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE
			&& dst.type == ResourceCopyTargetType::SHADER_RESOURCE && !dst.slot_filter && !dst.slot_expression
			&& dst.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE && src.StaticCustomResource())
		src.StaticCustomResource()->has_shader_copy = true;

	ResourceCopyOperation* operation = new ResourceCopyOperation();

	operation->src = std::move(src);
	operation->dst = std::move(dst);
	operation->options = options;

	return operation;
}

#pragma endregion ParseResourceCopyOperation

#pragma region ParseSlotFilterOperation

static CommandListCommand* parse_slot_filter_operation(
	const wchar_t* section, ResourceCopyTarget& dst, ResourceCopyTarget& src, ResourceCopyOptions options, CommandList* command_list, const wstring* ini_namespace
)
{
	//LogInfoW(L"parse_slot_filter_operation dst_type=%ls, dst_mode=%ls, src_type=%ls, src_mode=%ls\n",
	//	lookup_enum_name(ResourceCopyTargetTypeNames, dst.type), lookup_enum_name(ResourceCopyTargetEvaluationModeNames, dst.evaluation_mode),
	//	lookup_enum_name(ResourceCopyTargetTypeNames, src.type), lookup_enum_name(ResourceCopyTargetEvaluationModeNames, src.evaluation_mode));

	if (dst.shader_type != L'p' || dst.type != ResourceCopyTargetType::SHADER_RESOURCE)
	{
		LogOverlayW(LOG_WARNING, L"Work in progress - slot filtering is only supported for ps-t slots\n - [%ls] @ [%ls]\n", section, ini_namespace->c_str());
		return nullptr;
	}

	// Configure the inherited ResourceCopyTarget as a pixel-shader SRV.
	// Its slot is selected dynamically by OverrideMatchingTextures().
	dst.evaluation_mode = ResourceCopyTargetEvaluationMode::RESOURCE;
	dst.max_slot = D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;

	if (!(options & ResourceCopyOptions::COPY_TYPE_MASK))
	{
		switch (src.type)
		{
		case ResourceCopyTargetType::SHADER_RESOURCE:
		case ResourceCopyTargetType::CUSTOM_RESOURCE:
		case ResourceCopyTargetType::INI_PARAMS:
		case ResourceCopyTargetType::CURSOR_MASK:
		case ResourceCopyTargetType::CURSOR_COLOR:
			options |= ResourceCopyOptions::REFERENCE;
			break;

		default:
			options |= ResourceCopyOptions::COPY;
			break;
		}
	}

	// A referenced custom resource must support SRV binding.
	if (src.type == ResourceCopyTargetType::CUSTOM_RESOURCE && (options & ResourceCopyOptions::REFERENCE))
	{
		CustomResource* src_custom_resource = src.GetCustomResource(nullptr, true);

		if (!src_custom_resource)
			return nullptr;

		D3D11_RESOURCE_MISC_FLAG misc_flags = (D3D11_RESOURCE_MISC_FLAG)0;

		if (!src_custom_resource->AddFlags(dst.BindFlags(nullptr, &misc_flags), misc_flags, true))
		{
			LogOverlayW(LOG_WARNING, L"Cannot reference `%ls` as a shader resource; use the `copy` option instead\n - [%ls] @ [%ls]\n",
				src_custom_resource->name.c_str(), section, ini_namespace->c_str());
			return nullptr;
		}
	}

	SlotFilterOperation* operation = new SlotFilterOperation();

	operation->src = std::move(src);
	operation->dst = std::move(dst);
	operation->options = options;

	G->track_texture_subresources = true;

	return operation;
}

#pragma endregion ParseSlotFilterOperation

#pragma region LayoutElementOperation

static CommandListCommand* parse_layout_operation(
	const wchar_t* section, ResourceCopyTarget& dst, wstring* val, CommandList* command_list, const wstring* ini_namespace
)
{
	if (dst.type != ResourceCopyTargetType::VERTEX_BUFFER || dst.slot_expression)
		return nullptr;

	LayoutElementOperation* operation = new LayoutElementOperation();

	std::wstring arg0;

	switch (dst.evaluation_mode)
	{
	case ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_FORMAT:
	{
		//LogInfo("Parsed LAYOUT_ELEMENT_FORMAT: ");

		operation->override.replace.format = ParseFormatString(val->c_str(), true);

		if (operation->override.replace.format == (DXGI_FORMAT)-1) {
			LogOverlayW(LOG_WARNING, L"Unknown format \"%ls\"\n - [%ls] @ [%ls]\n", val->c_str(), section, ini_namespace->c_str());
			goto bail;
		}

		break;
	}
	case ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_OFFSET:
	{
		//LogInfo("Parsed LAYOUT_ELEMENT_OFFSET: ");

		float aligned_byte_offset;
		if (!TryParseFloatLiteral(*val, aligned_byte_offset))
			goto bail;

		operation->override.replace.aligned_byte_offset = (UINT)aligned_byte_offset;

		break;
	}
	default:
		return nullptr;
	}

	// SemanticName must be [A-Z_0-9] with max length of 256.
	arg0 = dst.member_args[0].GetString();
	std::transform(arg0.begin(), arg0.end(), arg0.begin(), ::towupper);
	if (arg0.size() > 256 || arg0.find_first_not_of(L"ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") != std::wstring::npos)
		goto bail;

	operation->override.match.semantic_name = std::string(arg0.begin(), arg0.end());
	operation->override.match.input_slot = dst.slot;

	//LogInfo("input_slot=%d, semantic_name=%s, semantic_index=%d ",
	//		operation->override.match.input_slot, operation->override.match.semantic_name.c_str(), operation->override.match.semantic_index);

	//switch (dst.evaluation_mode)
	//{
	//case ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_FORMAT:
	//	LogInfo("new_format=%s\n", TexFormatStr(operation->override.replace.format));
	//	break;
	//case ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_OFFSET:
	//	LogInfo("new_offset=%d\n", operation->override.replace.aligned_byte_offset);
	//	break;
	//}

	operation->dst = std::move(dst);

	return operation;

bail:
	//LogInfo("ERROR!\n");
	delete operation;
	return nullptr;
}

void LayoutElementOperation::run(CommandListState* state)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	override.match.semantic_index = (UINT)dst.member_args[1].GetValue(state);

	if (state->input_layout_overrides.empty())
		state->input_layout_overrides.reserve(16);

	//LogInfo("Adding override: semantic=%s index=%u slot=%u format=%d, total_overrides=%u\n",
	//	override.match.semantic_name.c_str(),
	//	override.match.semantic_index,
	//	override.match.input_slot,
	//	override.replace.format,
	//	state->input_layout_overrides.size());

	state->input_layout_overrides.push_back(&override);

	const auto& added = state->input_layout_overrides.back();
}

#pragma endregion LayoutElementOperation


#pragma region PoolVariableOperation

CommandListCommand* parse_pool_variable_operation(
	const wchar_t *section, ResourceCopyTarget& dst, wstring *val, CommandList *command_list, const wstring *ini_namespace, const wchar_t* key
)
{
	//LogInfoW(L"parse_pool_variable_operation dst_type=%ls, dst_mode=%ls, val=%ls\n",
	//	lookup_enum_name(ResourceCopyTargetTypeNames, dst.type), lookup_enum_name(ResourceCopyTargetEvaluationModeNames, dst.evaluation_mode), val->c_str());

	bool loading_user_config = *ini_namespace == G->user_config;

	// Persistent user config may only assign pool variables if pool still has persistent variables enabled.
	// Treat variables of pool that lost "pool_persist_variables" option since the previous config load
	// as unknown so their stale values can be handled by HandleUnknownPersistentSettings().
	if (!dst.custom_resource_pool
		|| (loading_user_config && !(dst.custom_resource_pool->variable_template->flags & VariableFlags::PERSIST)))
	{
		// Remember unrecognized persistent pool variable.
		if (loading_user_config)
		{
			float value;
			size_t len;
			if (ParseFloatToken(*val, value, len))
				RegisterUnknownSetting(key, value);
		}
		return nullptr;
	}

	if (val->empty())
		return nullptr;

	PoolVariableOperation* command = new PoolVariableOperation();

	if (!command->expression.parse(val, ini_namespace, command_list->scope))
		goto bail;

	command->dst = std::move(dst);

	return command;

bail:
	delete command;
	return nullptr;
}

void PoolVariableOperation::SetVariableValue(CommandListState* state, CommandListVariable* dst, float value)
{
	float orig = dst->fval;

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	LogVariableWrite(&dst->fval);
	dst->fval = value;
	if (G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Assign(value);

	if (G->analyse_frame || gLogVerbosity >= LogVerbosity::DEBUG)
		COMMAND_LIST_LOG(state, "  = %s\n", log_float(dst->fval).c_str());

	if ((dst->flags & VariableFlags::PERSIST) && dst->fval != orig)
		G->user_config_dirty = true;
}

void PoolVariableOperation::SetAllPoolVariables(CommandListState* state, float value)
{
	for (size_t slot_index = 0; slot_index < dst.custom_resource_pool->GetPoolSize(); ++slot_index)
	{
		CommandListVariable* dst_var = dst.custom_resource_pool->GetVariable((float)slot_index, false, true, true);
		SetVariableValue(state, dst_var, value);
	}
}

void PoolVariableOperation::run(CommandListState* state)
{
	float new_value = expression.evaluate(state);

	switch (dst.type)
	{
	case ResourceCopyTargetType::VARIABLE:
	{
		CommandListVariable* dst_var = dst.GetPoolVariable(state, true);
		SetVariableValue(state, dst_var, new_value);
		return;
	}
	case ResourceCopyTargetType::POOL:
	{
		SetAllPoolVariables(state, new_value);
		return;
	}
	}
}

bool PoolVariableOperation::optimise(HackerDevice* device)
{
	if (dst.pool_dynamic_index_expression && !dst.pool_dynamic_index_expression->optimise(device))
		return false;

	return expression.optimise(device);
}

#pragma endregion PoolVariableOperation

static bool parse_resource_copy_target_source(
	const wchar_t* section, const wstring& val, ResourceCopyTarget& src, ResourceCopyOptions& options,
	CommandList* command_list, const wstring* ini_namespace, const wchar_t* key
)
{
	wstring token;
	ResourceCopyOptions option;
	bool src_found = false;
	size_t unknown_token_count = 0;

	CommandArgumentReader args(L"resource_copy", val, section, ini_namespace, command_list->scope);

	while (args.PeekToken(&token))
	{

		if (args.GetEnum(ResourceCopyOptionNames, ResourceCopyOptions::INVALID, &option))
		{
			options |= option;
			continue;
		}

		if (!src_found && args.GetTarget(&src, true, CommandArgumentReader::PeekMode::Token, false, true))
		{
			src_found = true;
			continue;
		}

		args.ConsumeToken();

		if (!args.Finished())
		{
			if (!args.ConsumeSeparator(SeparatorMode::Space))
				return args.Fail();
		}

		unknown_token_count++;

		if (unknown_token_count > 1 && !args.Finished())
		{
			LogOverlayW(LOG_WARNING, L"WARNING: Unknown option: %ls\n", token.c_str());
			options |= ResourceCopyOptions::UNKNOWN;
		}
	}

	if (options & ResourceCopyOptions::UNKNOWN) {
		LogOverlayW(LOG_WARNING, L"Resource copy source contains invalid options: \"%ls = %ls\"\n - [%ls] @ [%ls]\n",
			key, val.c_str(), section, ini_namespace->c_str());
	}

	return src_found;
}

static CommandListCommand* parse_slot_range_operation(
	const wchar_t* section, ResourceCopyTarget& dst, ResourceCopyTarget& src, ResourceCopyOptions options, CommandList* command_list, const wstring* ini_namespace
);

static CommandListCommand* parse_pool_range_operation(
	const wchar_t *section, ResourceCopyTarget &dst, ResourceCopyTarget &src, ResourceCopyOptions options, const wstring *ini_namespace)
{
	if (dst.evaluation_mode != ResourceCopyTargetEvaluationMode::POOL_RANGE
		|| src.evaluation_mode != ResourceCopyTargetEvaluationMode::POOL_RANGE) {
		LogOverlayW(LOG_WARNING, L"A pool range must be paired with another pool range or a slot range\n - [%ls] @ [%ls]\n", section, ini_namespace->c_str());
		return nullptr;
	}

	if (!(options & ResourceCopyOptions::COPY_TYPE_MASK))
		options |= ResourceCopyOptions::COPY;

	if (options & ResourceCopyOptions::REFERENCE) {
		CustomResource *dst_template = dst.custom_resource_pool->resource_template;
		if (!src.custom_resource_pool->PropagateFlags(dst_template->bind_flags, dst_template->misc_flags)) {
			LogOverlayW(LOG_WARNING, L"Pool range source has incompatible bind flags\n - [%ls] @ [%ls]\n", section, ini_namespace->c_str());
			return nullptr;
		}
		DeferBindFlagsPropagation(src.custom_resource_pool->resource_template, dst_template);
	}

	auto *operation = new PoolRangeCopyOperation();
	operation->src = std::move(src);
	operation->dst = std::move(dst);
	operation->options = options;
	return operation;
}

// vs-s0 ... cs-s15
static IniParserResult parse_sampler_slot(const wchar_t *text, wchar_t *shader_type, unsigned *slot)
{
	int len = 0;

	// Every resource copy line comes through here, so the cheap test first
	if (!text[0] || wcsncmp(text + 1, L"s-s", 3))
		return IniParserResult::TOKEN_NOT_FOUND;
	if (swscanf_s(text, L"%lcs-s%u%n", shader_type, 1, slot, &len) != 2
	    || (size_t)len != wcslen(text) || !is_shader_resource(*shader_type))
		return IniParserResult::TOKEN_NOT_FOUND;
	if (*slot >= D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT)
		return IniParserResult::SYNTAX_ERROR;
	return IniParserResult::TOKEN_FOUND;
}

static bool is_sampler_resource(ResourceCopyTarget &target)
{
	CustomResource *resource;

	if (target.type != ResourceCopyTargetType::CUSTOM_RESOURCE || target.custom_resource_pool)
		return false;
	resource = target.GetCustomResource(nullptr);
	return resource && resource->sampler;
}

// ps-s0 = [ref] ResourceSampler and ps-s0 = null. A line that is about
// sampler slots but cannot be done is warned about and dropped here, so this
// only returns false for lines that are not about them.
static bool parse_sampler_binding(const wchar_t *section, const wchar_t *key, const wstring *val,
		CommandList *command_list, const wstring *ini_namespace)
{
	std::vector<wstring> words;
	SamplerBindCommand *command;
	CustomResource *resource = nullptr;
	ResourceCopyTarget src;
	wchar_t shader_type;
	unsigned slot;
	size_t last_blank;
	wstring word;

	switch (parse_sampler_slot(key, &shader_type, &slot)) {
	case IniParserResult::SYNTAX_ERROR:
		LogOverlayW(LOG_WARNING, L"Sampler slots go from 0 to %u: \"%ls = %ls\"\n - [%ls] @ [%ls]\n",
			D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1, key, val->c_str(), section, ini_namespace->c_str());
		return true;
	case IniParserResult::TOKEN_NOT_FOUND:
		// Values have their surrounding whitespace stripped, so the last
		// word starts after the last blank
		last_blank = val->find_last_of(L" \t");
		if (parse_sampler_slot(val->c_str() + (last_blank == wstring::npos ? 0 : last_blank + 1), &shader_type, &slot)
		    == IniParserResult::TOKEN_NOT_FOUND)
			return false;
		LogOverlayW(LOG_WARNING, L"The samplers of the game cannot be read, only bound over: \"%ls = %ls\"\n - [%ls] @ [%ls]\n",
			key, val->c_str(), section, ini_namespace->c_str());
		return true;
	}

	std::wistringstream tokens(*val);
	while (tokens >> word)
		words.push_back(word);

	if (words.size() == 2 && (!_wcsicmp(words[0].c_str(), L"ref") || !_wcsicmp(words[0].c_str(), L"reference")))
		words.erase(words.begin());

	if (words.size() != 1) {
		LogOverlayW(LOG_WARNING, L"A sampler slot takes a SamplerState resource or null, with nothing but an optional ref: \"%ls = %ls\"\n - [%ls] @ [%ls]\n",
			key, val->c_str(), section, ini_namespace->c_str());
		return true;
	}

	if (_wcsicmp(words[0].c_str(), L"null")) {
		if (!src.ParseTarget(words[0].c_str(), true, ini_namespace, command_list->scope)
		    || src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE
		    || !is_sampler_resource(src)) {
			LogOverlayW(LOG_WARNING, L"%ls is not a [Resource] section with type = SamplerState: \"%ls = %ls\"\n - [%ls] @ [%ls]\n",
				words[0].c_str(), key, val->c_str(), section, ini_namespace->c_str());
			return true;
		}
		resource = src.GetCustomResource(nullptr);
	}

	command = new SamplerBindCommand();
	command->shader_type = shader_type;
	command->slot = slot;
	command->resource = resource;
	command->ini_line = L"[" + wstring(section) + L"] " + wstring(key) + L" = " + *val;
	command_list->commands.push_back(std::shared_ptr<CommandListCommand>(command));
	return true;
}

bool ParseCommandListResourceCopyTargetDirective(
	const wchar_t *section, const wchar_t *key, wstring *val, CommandList *command_list, const wstring *ini_namespace
)
{
	//LogInfo("Parsing CommandListResourceCopyTargetDirective: `%ls = %ls`\n", key, val->c_str());

	if (parse_sampler_binding(section, key, val, command_list, ini_namespace))
		return true;

	ResourceCopyTarget dst = ResourceCopyTarget();

	if (!dst.ParseTarget(key, false, ini_namespace, command_list->scope, true, true))
	{
		if (dst.evaluation_mode != ResourceCopyTargetEvaluationMode::VARIABLE)
			return false;
	}

	CommandListCommand* operation = nullptr;

	switch (dst.evaluation_mode)
	{
	case ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_FORMAT:
	case ResourceCopyTargetEvaluationMode::LAYOUT_ELEMENT_OFFSET:
		// Vertex Buffer Layout Override
		// vb0->ElementFormat(BLENDINDICES, 0) = R16G16B16A16_FLOAT
		operation = parse_layout_operation(section, dst, val, command_list, ini_namespace);
		break;

	case ResourceCopyTargetEvaluationMode::VARIABLE:
		// Pool Variable - Copy Exression Result To Pool Variable
		// $PoolFoo[0] = $PoolBar[0] + $var + 1
		operation = parse_pool_variable_operation(section, dst, val, command_list, ini_namespace, key);
		break;

	case ResourceCopyTargetEvaluationMode::POOL_FULL_RANGE_VARIABLE:
		// Pool Full Range Variable Assignment - Copy SRC expression result to all pool variables.
		// $PoolFoo[*] = $PoolBar[0] + $var + 1.23
		if (val->size() != 4 || wcsncmp(val->c_str(), L"null", 4))
		{
			operation = parse_pool_variable_operation(section, dst, val, command_list, ini_namespace, key);
			break;
		}
		// "null" intentionally falls through to be handled by src.type == ResourceCopyTargetType::EMPTY case.
		[[fallthrough]];

	default:
		ResourceCopyOptions options = ResourceCopyOptions::INVALID;
		ResourceCopyTarget src = ResourceCopyTarget();

		if (!parse_resource_copy_target_source(section, *val, src, options, command_list, ini_namespace, key))
			return false;

		if (is_sampler_resource(dst) || is_sampler_resource(src)) {
			LogOverlayW(LOG_WARNING, L"A SamplerState resource can only be bound to a sampler slot (ps-s0 = ResourceFoo): \"%ls = %ls\"\n - [%ls] @ [%ls]\n",
				key, val->c_str(), section, ini_namespace->c_str());
			return true;
		}

		if (dst.evaluation_mode == ResourceCopyTargetEvaluationMode::SLOT_FILTER)
		{
			operation = parse_slot_filter_operation(section, dst, src, options, command_list, ini_namespace);
			break;
		}

		if (dst.evaluation_mode == ResourceCopyTargetEvaluationMode::SLOT_RANGE
			|| src.evaluation_mode == ResourceCopyTargetEvaluationMode::SLOT_RANGE)
		{
			// ps-t[$a:$b] = ref PoolFoo[$c:$d]  /  PoolFoo[$c:$d] = ref ps-t[$a:$b]
			operation = parse_slot_range_operation(section, dst, src, options, command_list, ini_namespace);
			break;
		}

		if (dst.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_RANGE
			|| src.evaluation_mode == ResourceCopyTargetEvaluationMode::POOL_RANGE) {
			operation = parse_pool_range_operation(section, dst, src, options, ini_namespace);
			break;
		}

		switch (src.type)
		{
		case ResourceCopyTargetType::VARIABLE:
			// = $PoolBar[0]
			// Only legal when DST is VARIABLE or POOL_FULL_RANGE_VARIABLE, which are already handled above.
			return false;

		case ResourceCopyTargetType::POOL:
			// = ref/copy PoolBar
			if (dst.type != ResourceCopyTargetType::POOL)
				return false;
			// 1. Copy Pool to Pool (`ref` and `copy_desc`).
			//  PoolFoo = ref/copy_desc PoolBar
			operation = parse_pool_copy_operation(section, dst, src, options, command_list, ini_namespace);
			break;

		case ResourceCopyTargetType::EMPTY:
			// = null
			if (dst.type == ResourceCopyTargetType::POOL)
				// 1. Copy NULL to Pool (reset pool proxy mode).
				//   PoolFoo = null
				// 2. Copy NULL to Pool Full Range Resource (assign NULL to all pool resources).
				//   PoolFoo[*] = null
				// 3. Copy NULL to Pool Full Range Variable (assign NULL to all pool resources).
				//   $PoolFoo[*] = null
				operation = parse_pool_copy_operation(section, dst, src, options, command_list, ini_namespace);
			else
				// Copy null to Resource (assign NULL to resource).
				//   ResourceFoo = null
				operation = parse_resource_copy_operation(section, dst, src, options, command_list, ini_namespace);
			break;

		default:
			// 1. Pool Resource - Copy Resource To Slot
			//   PoolFoo[0] = copy ResourceFoo
			// 2. Resource - Copy Resource To Resource
			//   ResourceFoo = copy vb0
			operation = parse_resource_copy_operation(section, dst, src, options, command_list, ini_namespace);
		}
	}

	if (operation == nullptr)
		return false;

	//LogInfo("Parsed CommandListResourceCopyTargetDirective: `%ls = %ls`\n", key, val->c_str());

	operation->ini_line = L"[" + wstring(section) + L"] " + wstring(key) + L" = " + *val;
	command_list->commands.push_back(std::shared_ptr<CommandListCommand>(operation));

	return true;
}


#pragma region ParseFlowControl

static bool ParseIfCommand(const wchar_t *section, const wstring *line,
		CommandList *pre_command_list, CommandList *post_command_list,
		const wstring *ini_namespace)
{
	IfCommand *operation = new IfCommand(section);
	wstring expression = line->substr(line->find_first_not_of(L" \t", 3));

	if (!operation->expression.parse(&expression, ini_namespace, pre_command_list->scope))
		goto bail;

	// New scope level to isolate local variables:
	pre_command_list->scope->emplace_front();

	return AddCommandToList(operation, NULL, NULL, pre_command_list, post_command_list, section, line->c_str(), NULL);
bail:
	delete operation;
	return false;
}

static bool ParseElseIfCommand(const wchar_t *section, const wstring *line, int prefix,
		CommandList *pre_command_list, CommandList *post_command_list,
		const wstring *ini_namespace)
{
	ElseIfCommand *operation = new ElseIfCommand(section);
	wstring expression = line->substr(line->find_first_not_of(L" \t", prefix));

	if (!operation->expression.parse(&expression, ini_namespace, pre_command_list->scope))
		goto bail;

	// Clear deepest scope level to isolate local variables:
	pre_command_list->scope->front().clear();

	// "else if" is implemented by nesting another if/endif inside the
	// parent if command's else clause. We add both an ElsePlaceholder and
	// an ElseIfCommand here, and will fix up the "endif" balance later.
	AddCommandToList(new ElsePlaceholder(), NULL, NULL, pre_command_list, post_command_list, section, line->c_str(), NULL);
	return AddCommandToList(operation, NULL, NULL, pre_command_list, post_command_list, section, line->c_str(), NULL);
bail:
	delete operation;
	return false;
}

static bool ParseElseCommand(const wchar_t *section,
		CommandList *pre_command_list, CommandList *post_command_list, const wstring* ini_namespace)
{
	// Clear deepest scope level to isolate local variables:
	pre_command_list->scope->front().clear();

	return AddCommandToList(new ElsePlaceholder(), NULL, NULL, pre_command_list, post_command_list, section, L"else", NULL);
}

static bool _ParseEndIfCommand(const wchar_t *section,
		CommandList *command_list, const wstring* ini_namespace, bool post, bool has_nested_else_if = false)
{
	CommandList::Commands::reverse_iterator rit;
	IfCommand *if_command;
	ElseIfCommand *else_if_command;
	ElsePlaceholder *else_command = NULL;
	CommandList::Commands::iterator else_pos = command_list->commands.end();

	for (rit = command_list->commands.rbegin(); rit != command_list->commands.rend(); rit++) {
		else_command = dynamic_cast<ElsePlaceholder*>(rit->get());
		if (else_command) {
			// C++ gotcha: reverse_iterator::base() points to the *next* element
			else_pos = rit.base() - 1;
		}

		if_command = dynamic_cast<IfCommand*>(rit->get());
		if (if_command) {
			// "else if" is treated as embedding another "if" block
			// in the else clause of the first "if" command. The
			// ElsePlaceholder was already inserted when the
			// ElseIfCommand was parsed, and this ElseIfCommand acts
			// as the nested IfCommand so the below code works as
			// is, but to balance the endifs we will need to repeat
			// this function until we find the original IfCommand:
			else_if_command = dynamic_cast<ElseIfCommand*>(rit->get());

			// Transfer the commands since the if command until the
			// endif into the if command's true/false lists
			if (post && !if_command->post_finalised) {
				// C++ gotcha: reverse_iterator::base() points to the *next* element
				if_command->true_commands_post->commands.assign(rit.base(), else_pos);
				if_command->true_commands_post->ini_section = if_command->ini_line;
				if (else_pos != command_list->commands.end()) {
					// Discard the else placeholder command:
					if_command->false_commands_post->commands.assign(else_pos + 1, command_list->commands.end());
					if_command->false_commands_post->ini_section = if_command->ini_line + L" <else>";
				}
				command_list->commands.erase(rit.base(), command_list->commands.end());
				if_command->post_finalised = true;
				if_command->has_nested_else_if = has_nested_else_if;
				if (else_if_command)
					return _ParseEndIfCommand(section, command_list, ini_namespace, post, true);
				return true;
			} else if (!post && !if_command->pre_finalised) {
				// C++ gotcha: reverse_iterator::base() points to the *next* element
				if_command->true_commands_pre->commands.assign(rit.base(), else_pos);
				if_command->true_commands_pre->ini_section = if_command->ini_line;
				if (else_pos != command_list->commands.end()) {
					// Discard the else placeholder command:
					if_command->false_commands_pre->commands.assign(else_pos + 1, command_list->commands.end());
					if_command->false_commands_pre->ini_section = if_command->ini_line + L" <else>";
				}
				command_list->commands.erase(rit.base(), command_list->commands.end());
				if_command->pre_finalised = true;
				if_command->has_nested_else_if = has_nested_else_if;
				if (else_if_command)
					return _ParseEndIfCommand(section, command_list, ini_namespace, post, true);
				return true;
			}
		}
	}
	LogOverlayW(LOG_WARNING, L"Statement \"endif\" missing \"if\"\n - [%ls] @ [%ls]\n", section, ini_namespace);
	return false;
}

static bool ParseEndIfCommand(const wchar_t *section,
		CommandList *pre_command_list, CommandList *post_command_list, const wstring* ini_namespace)
{
	bool ret;

	ret = _ParseEndIfCommand(section, pre_command_list, ini_namespace, false);
	if (post_command_list)
	    ret = ret && _ParseEndIfCommand(section, post_command_list, ini_namespace, true);

	if (ret)
		pre_command_list->scope->pop_front();

	return ret;
}

bool ParseCommandListFlowControl(const wchar_t *section, const wstring *line,
		CommandList *pre_command_list, CommandList *post_command_list,
		const wstring *ini_namespace)
{
	if (!wcsncmp(line->c_str(), L"if ", 3))
		return ParseIfCommand(section, line, pre_command_list, post_command_list, ini_namespace);
	if (!wcsncmp(line->c_str(), L"elif ", 5))
		return ParseElseIfCommand(section, line, 5, pre_command_list, post_command_list, ini_namespace);
	if (!wcsncmp(line->c_str(), L"else if ", 8))
		return ParseElseIfCommand(section, line, 8, pre_command_list, post_command_list, ini_namespace);
	if (!wcscmp(line->c_str(), L"else"))
		return ParseElseCommand(section, pre_command_list, post_command_list, ini_namespace);
	if (!wcscmp(line->c_str(), L"endif"))
		return ParseEndIfCommand(section, pre_command_list, post_command_list, ini_namespace);

	return false;
}

IfCommand::IfCommand(const wchar_t *section) :
	pre_finalised(false),
	post_finalised(false),
	has_nested_else_if(false),
	section(section)
{
	// Evaluating the condition only reads state:
	leaves_bindings_alone = true;

	auto make_branch = [](bool post, const wchar_t *placeholder) {
		auto branch = std::make_shared<CommandList>();
		branch->branch_body = true;
		branch->post = post;
		branch->ini_section = placeholder;
		// Keep the branch alive until optimisation finishes even if its parent is removed.
		dynamically_allocated_command_lists.push_back(branch);
		registered_command_lists.push_back(branch.get());
		return branch;
	};
	true_commands_pre = make_branch(false, L"if placeholder");
	true_commands_post = make_branch(true, L"if placeholder");
	false_commands_pre = make_branch(false, L"else placeholder");
	false_commands_post = make_branch(true, L"else placeholder");
}

static float evaluate_condition(CommandListExpression *expression, CommandListState *state)
{
	static unsigned calls;

	if (!Profiling::Spike::command_detail || ++calls % Profiling::Spike::SAMPLED_INTERVAL)
		return expression->evaluate(state);

	LARGE_INTEGER start, end;
	QueryPerformanceCounter(&start);
	float result = expression->evaluate(state);
	QueryPerformanceCounter(&end);
	Profiling::Spike::add_sampled(Profiling::Spike::CL_IF_CONDITIONS, end.QuadPart - start.QuadPart);
	return result;
}

void IfCommand::run(CommandListState *state)
{
	bool result = evaluate_condition(&expression, state);
	if (G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Result(result ? "true" : "false");
	if (result) {
		COMMAND_LIST_LOG(state, "%S: true {\n", ini_line.c_str());
		state->extra_indent++;
		if (state->post)
			_RunCommandList(true_commands_post.get(), state, false);
		else
			_RunCommandList(true_commands_pre.get(), state, false);
		state->extra_indent--;
		COMMAND_LIST_LOG(state, "} endif\n");
	} else {
		COMMAND_LIST_LOG(state, "%S: false\n", ini_line.c_str());
		if (!has_nested_else_if) {
			COMMAND_LIST_LOG(state, "[%S] else {\n", section.c_str());
			state->extra_indent++;
		}
		if (state->post)
			_RunCommandList(false_commands_post.get(), state, false);
		else
			_RunCommandList(false_commands_pre.get(), state, false);
		if (!has_nested_else_if) {
			state->extra_indent--;
			COMMAND_LIST_LOG(state, "} endif\n");
		}
	}
}

bool IfCommand::optimise(HackerDevice *device)
{
	return expression.optimise(device);
}

bool IfCommand::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	if ((post && !post_finalised) || (!post && !pre_finalised)) {
		LogOverlayW(LOG_WARNING, L"Statement \"if\" missing \"endif\":\n - \"%ls\"\n", ini_line.c_str());
		return true;
	}

	if (!static_evaluated)
	{
		is_static = expression.static_evaluate(&static_val);
		static_evaluated = true;
	}

	if (is_static) {
		if (static_val) {
			false_commands_pre->clear();
			false_commands_post->clear();
		}
		else {
			true_commands_pre->clear();
			true_commands_post->clear();
		}
	}

	if (post)
		return true_commands_post->noop() && false_commands_post->noop();

	return true_commands_pre->noop() && false_commands_pre->noop();
}

void CommandPlaceholder::run(CommandListState*)
{
	LogOverlay(LOG_DIRE, "BUG: Placeholder command executed: %S\n", ini_line.c_str());
}

bool CommandPlaceholder::noop(bool post, bool ignore_cto_pre, bool ignore_cto_post)
{
	LogOverlayW(LOG_WARNING, L"Command not terminated\n - [%ls]\n", ini_line.c_str());
	return true;
}

#pragma endregion ParseFlowControl


#pragma region ResourceCopyTarget

void ResourceCopyTarget::SetCustomResource(CustomResource* resource)
{
	static_custom_resource = resource;
}

template<typename StaticT, typename Getter>
StaticT* ResourceCopyTarget::GetPoolObject(StaticT* static_object, CommandListState* state, bool is_assignment, Getter getter)
{
	// Default hot path for non-pool object or for pool object with static indexing (e.g. PoolFoo[0]).
	if (static_object)
		return static_object;

	// ResourceCopyTarget without both static object and `pool_dynamic_index_expression` must be a pool.
	if (!pool_dynamic_index_expression) {
		if (type != ResourceCopyTargetType::POOL)
			return nullptr;
			//LogOverlayW(LOG_DIRE, L"BUG: GetPoolObject called for non-pool ResourceCopyTarget (type=%ls, mode=%ls) without static pool object or dynamic pool index, falling back to plugging pool object template\n",
			//	lookup_enum_name(ResourceCopyTargetTypeNames, type), lookup_enum_name(ResourceCopyTargetEvaluationModeNames, evaluation_mode));
		// Request a pool object template via pool proxy chain.
		return getter(FLT_MAX, true, is_assignment);
	}

	// Pool object with dynamic indexing (e.g. PoolFoo[$id])
	float id = state ? pool_dynamic_index_expression->evaluate(state) : 0.0f;

	return getter(id, state == nullptr, is_assignment);
}

CustomResource* ResourceCopyTarget::GetCustomResource(CommandListState* state, bool is_assignment)
{
	return GetPoolObject(
		static_custom_resource,
		state,
		is_assignment,
		[this](float id, bool template_lookup, bool assign)
		{ 
			return custom_resource_pool->GetResource(id, template_lookup, false, assign); 
		}
	);
}

CommandListVariable* ResourceCopyTarget::GetPoolVariable(CommandListState* state, bool is_assignment)
{
	return GetPoolObject(
		static_pool_variable,
		state,
		is_assignment,
		[this](float id, bool template_lookup, bool assign)
		{ 
			return custom_resource_pool->GetVariable(id, template_lookup, false, assign);
		}
	);
}

unsigned ResourceCopyTarget::ResolveSlot(CommandListState *state)
{
	if (!slot_expression) {
		if (state && state->binding_scope && shader_type == state->binding_scope->mapped_stage &&
				(type == ResourceCopyTargetType::SHADER_RESOURCE || type == ResourceCopyTargetType::CONSTANT_BUFFER)) {
			const auto base = type == ResourceCopyTargetType::CONSTANT_BUFFER ? ShaderFingerprint::Binding::cb_base : 0u;
			for (const auto &mapping : state->binding_scope->mappings)
				if (mapping.logical == slot + base)
					return mapping.physical - base;
		}
		if (type == ResourceCopyTargetType::SHADER_RESOURCE && shader_type == L'p' && state && state->pixel_slots &&
		    !state->mHackerContext->mCurrentPixelShaderHandle)
			return state->pixel_slots->resolve(slot);
		if (lod_texture && state && state->lod_textures && type == ResourceCopyTargetType::SHADER_RESOURCE &&
		    !state->post && !state->binding_scope && !state->pixel_slots && state->this_target &&
		    state->this_target->type == ResourceCopyTargetType::INDEX_BUFFER)
			return state->lod_textures->resolve(lod_texture, slot);
		return slot;
	}

	float value = slot_expression->evaluate(state);
	if (value < 0 || value >= (float)max_slot) {
		LogOverlayW(LOG_WARNING, L"Slot index %f out of range for %lcs slot type (max %u)\n", value, shader_type, max_slot - 1);
		return UINT_MAX;
	}
	return (unsigned)value;
}

unsigned ResourceCopyTarget::RangeLimit()
{
	return (type == ResourceCopyTargetType::POOL) ? (unsigned)custom_resource_pool->GetPoolSize() : max_slot;
}

bool ResourceCopyTarget::ResolveRange(CommandListState *state, int *first, unsigned *count)
{
	const double start = range_start->evaluate(state);
	const double end = range_end->evaluate(state);
	const unsigned limit = RangeLimit();
	const bool pool = type == ResourceCopyTargetType::POOL;
	if (start <= end && start >= (pool ? INT_MIN : 0) && end <= INT_MAX) {
		const int first_index = static_cast<int>(start);
		const int last_index = static_cast<int>(end);
		const int64_t length = static_cast<int64_t>(last_index) - first_index + 1;
		if (pool ? length <= limit : static_cast<unsigned>(last_index) < limit) {
			*first = first_index;
			*count = static_cast<unsigned>(length);
			return true;
		}
	}

	LogOverlayW(LOG_WARNING, L"Range [%f:%f] is invalid (limit %u)\n", start, end, limit);
	return false;
}

// Stream output and render targets are driven a whole array at a time:
// D3D11 has no call that reads or writes one slot of either,
// and nothing in HackerContext shadows their state,
// so the device is the only place the current bindings can be read back from.
// SOSetTargets() and OMSetRenderTargets() pass straight through.
//
// A command that drives one slot therefore reads the array,
// swaps its one entry, sets the array again,
// and drops the references the Get call handed it.
//
// The two helpers below hold the reference counting that goes with that,
// rather than each case repeating it.
// Repeating it is how a stream output bind came to over-release a buffer.

// The slot wanted out of an array that was read with a count of slot + 1,
// having dropped the references on the slots below it.
// The one returned still carries the reference the Get call took,
// which the caller passes on.
template <typename T>
static T* take_slot(T **array, unsigned slot)
{
	for (unsigned i = 0; i < slot; i++) {
		if (array[i]) {
			array[i]->Release();
			array[i] = NULL;
		}
	}
	return array[slot];
}

// Drops the references a Get call took on an array of slots,
// keeping the one the caller has since overwritten with an object of its own:
// that slot holds a reference the caller still owns,
// and the Set call has taken its own.
// With no slot to keep, every reference is dropped.
template <typename T>
static void release_slots(T **array, unsigned count, unsigned keep = UINT_MAX)
{
	for (unsigned i = 0; i < count; i++) {
		if (i != keep && array[i])
			array[i]->Release();
	}
}

#pragma region PipelineStageCalls

// D3D11 splits most of the pipeline per shader stage,
// as six near-identical methods where one with a stage argument would have done.
// The u slot reads and binds go through the wrappers below,
// so that a stage is spelled out once instead of in each caller:
// a single slot passes a count of 1,
// and the slot range batches pass the whole range, hence the names.
// Native t and cb slots go through SlotCache. The shim uses these calls directly.
//
// A stage with no slots of that kind is rejected at parse time,
// so reaching one here is a bug and is reported as such.

static void LogUnknownShaderType(wchar_t shader_type)
{
	LogOverlay(LOG_DIRE, "BUG: Unknown shader type: \"%C\"\n", shader_type);
}

static void GetConstantBuffersBatch(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT first, UINT count,
		ID3D11Buffer **buffers, UINT *cb_offsets, UINT *cb_sizes)
{
	switch (shader_type) {
		case L'v': context->VSGetConstantBuffers1(first, count, buffers, cb_offsets, cb_sizes); break;
		case L'h': context->HSGetConstantBuffers1(first, count, buffers, cb_offsets, cb_sizes); break;
		case L'd': context->DSGetConstantBuffers1(first, count, buffers, cb_offsets, cb_sizes); break;
		case L'g': context->GSGetConstantBuffers1(first, count, buffers, cb_offsets, cb_sizes); break;
		case L'p': context->PSGetConstantBuffers1(first, count, buffers, cb_offsets, cb_sizes); break;
		case L'c': context->CSGetConstantBuffers1(first, count, buffers, cb_offsets, cb_sizes); break;
		default: LogUnknownShaderType(shader_type); break;
	}
}

static void SetConstantBuffersBatch(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT first, UINT count,
		ID3D11Buffer *const *buffers)
{
	switch (shader_type) {
		case L'v': context->VSSetConstantBuffers(first, count, buffers); break;
		case L'h': context->HSSetConstantBuffers(first, count, buffers); break;
		case L'd': context->DSSetConstantBuffers(first, count, buffers); break;
		case L'g': context->GSSetConstantBuffers(first, count, buffers); break;
		case L'p': context->PSSetConstantBuffers(first, count, buffers); break;
		case L'c': context->CSSetConstantBuffers(first, count, buffers); break;
		default: LogUnknownShaderType(shader_type); break;
	}
}

// Binds a window of each buffer rather than all of it, in constants of 16 bytes.
// A driver may refuse to support constant buffer offsetting,
// so this is only used where a region was actually asked for.
static void SetConstantBufferRegionsBatch(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT first, UINT count,
		ID3D11Buffer *const *buffers, const UINT *cb_first, const UINT *cb_counts)
{
	switch (shader_type) {
		case L'v': context->VSSetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case L'h': context->HSSetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case L'd': context->DSSetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case L'g': context->GSSetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case L'p': context->PSSetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		case L'c': context->CSSetConstantBuffers1(first, count, buffers, cb_first, cb_counts); break;
		default: LogUnknownShaderType(shader_type); break;
	}
}

static void GetShaderResourcesBatch(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT first, UINT count, ID3D11ShaderResourceView **views)
{
	switch (shader_type) {
		case L'v': context->VSGetShaderResources(first, count, views); break;
		case L'h': context->HSGetShaderResources(first, count, views); break;
		case L'd': context->DSGetShaderResources(first, count, views); break;
		case L'g': context->GSGetShaderResources(first, count, views); break;
		case L'p': context->PSGetShaderResources(first, count, views); break;
		case L'c': context->CSGetShaderResources(first, count, views); break;
		default: LogUnknownShaderType(shader_type); break;
	}
}

static void SetShaderResourcesBatch(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT first, UINT count, ID3D11ShaderResourceView *const *views)
{
	switch (shader_type) {
		case L'v': context->VSSetShaderResources(first, count, views); break;
		case L'h': context->HSSetShaderResources(first, count, views); break;
		case L'd': context->DSSetShaderResources(first, count, views); break;
		case L'g': context->GSSetShaderResources(first, count, views); break;
		case L'p': context->PSSetShaderResources(first, count, views); break;
		case L'c': context->CSSetShaderResources(first, count, views); break;
		default: LogUnknownShaderType(shader_type); break;
	}
}

// Only the pixel and compute stages have UAV slots,
// and the pixel ones are part of the output merger rather than of the stage,
// which is why they come and go with the render targets.
static void GetUnorderedAccessViewsBatch(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT first, UINT count,
		ID3D11UnorderedAccessView **views)
{
	switch (shader_type) {
		case L'c':
			context->CSGetUnorderedAccessViews(first, count, views);
			break;
		case L'p':
			// XXX: Not clear if the start slot is ok like this from the docs?
			// Particularly, what happens if we retrieve a subsequent UAV?
			context->OMGetRenderTargetsAndUnorderedAccessViews(0, NULL, NULL, first, count, views);
			break;
		default:
			LogUnknownShaderType(shader_type);
			break;
	}
}

static void SetUnorderedAccessViewsBatch(CommandListState *state, wchar_t shader_type, UINT first, UINT count,
		ID3D11UnorderedAccessView *const *views, const UINT *initial_counts)
{
	switch (shader_type) {
		case L'c':
			if (state->shim)
				state->shim->SetComputeUavs(first, count, views);
			else
				state->mOrigContext1->CSSetUnorderedAccessViews(first, count, views, initial_counts);
			break;
		case L'p':
			// With NumRTVs = KEEP, D3D11 still unbinds every render target in a slot >= UAVStartSlot,
			// along with anything sharing a subresource with these views
			// (render target, shader resource, stream output target).
			// Binding ps-u2 therefore drops o2 and above.
			state->mOrigContext1->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL,
				NULL, NULL, first, count, views, initial_counts);
			break;
		default:
			LogUnknownShaderType(shader_type);
			break;
	}
}

#pragma endregion PipelineStageCalls

// The resource a view a Get call just handed us is of,
// passing the view's reference on to the caller through *view.
// A view of nothing is released here and reads as no resource at all,
// which is also what an empty slot reads as.
static ID3D11Resource *resource_from_view(ID3D11View *slot_view, ResourceCopyInfo *info)
{
	ID3D11Resource *res = NULL;

	if (!slot_view)
		return NULL;

	slot_view->GetResource(&res);
	if (!res) {
		slot_view->Release();
		return NULL;
	}

	info->view = slot_view;
	return res;
}

// A resource the fork holds itself, rather than one read back from the pipeline:
// the caller is given a reference of its own on both it and its view,
// since it releases what it is handed and these have to outlive that.
static ID3D11Resource *share_resource(ID3D11Resource *res, ID3D11View *held_view, ResourceCopyInfo *info)
{
	if (held_view)
		held_view->AddRef();
	info->view = held_view;

	if (res)
		res->AddRef();
	return res;
}

ID3D11Resource *ResourceCopyTarget::GetResource(CommandListState *state, ResourceCopyInfo *info, ResourceCopyTarget *dst,
		CustomResource *resolved_custom)
{
	HackerDevice *mHackerDevice = state->mHackerDevice;
	ID3D11Device1 *mOrigDevice1 = state->mOrigDevice1;
	ID3D11DeviceContext1 *mOrigContext1 = state->mOrigContext1;
	ID3D11Resource *res = NULL;
	ID3D11Buffer *buf = NULL;
	ID3D11Buffer *so_bufs[D3D11_SO_STREAM_COUNT];
	ID3D11ShaderResourceView *resource_view = NULL;
	ID3D11RenderTargetView *render_view[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
	ID3D11DepthStencilView *depth_view = NULL;
	ID3D11UnorderedAccessView *unordered_view = NULL;
	D3D11_BIND_FLAG bind_flags = (D3D11_BIND_FLAG)0;
	D3D11_RESOURCE_MISC_FLAG misc_flags = (D3D11_RESOURCE_MISC_FLAG)0;

	// Shadows the member for the dynamic slot case (ps-t[$i]):
	unsigned slot = ResolveSlot(state);
	if (slot == UINT_MAX)
		return NULL;

	switch(type) {
	case ResourceCopyTargetType::CONSTANT_BUFFER:
	{
		// Not written by the call for a stage it does not know, which is a bug:
		// keep the unit conversion below from working on garbage.
		info->offset = 0;
		info->size = 0;

		if (state->slot_cache)
			state->slot_cache->GetConstantBuffers(mOrigContext1, shader_type, slot, 1, &buf, &info->offset, &info->size);
		else
			GetConstantBuffersBatch(mOrigContext1, shader_type, slot, 1, &buf, &info->offset, &info->size);

		// Derive data offset in bytes from FirstConstant, where each constant is 16 bytes long (4 * 32-bit components).
		// FirstConstant specifies index of the first constant of CB region that is currently visible to shaders (bound via VSSetConstantBuffers1).
		info->offset *= 16;
		// Derive data size in bytes from NumConstants, where each constant is 16 bytes long (4 * 32-bit components).
		// NumConstants define length of CB region in constants that is currently visible to shaders (bound via VSSetConstantBuffers1).
		info->size *= 16;

		return buf;
	}
	case ResourceCopyTargetType::SHADER_RESOURCE:
		GetCommandListSrvs(state, shader_type, slot, 1, &resource_view);
		return resource_from_view(resource_view, info);

	// TODO: case ResourceCopyTargetType::SAMPLER: // Not an ID3D11Resource, need to think about this one
	// TODO: 	break;

	case ResourceCopyTargetType::VERTEX_BUFFER:
		// TODO: If copying this to a constant buffer, provide some
		// means to get the strides + offsets from within the shader.
		// Perhaps as an IniParam, or in another constant buffer?
		mOrigContext1->IAGetVertexBuffers(slot, 1, &buf, &info->stride, &info->offset);
		return buf;

	case ResourceCopyTargetType::INDEX_BUFFER:
		// TODO: Similar comment as vertex buffers above, provide a
		// means for a shader to get format + offset.
		mOrigContext1->IAGetIndexBuffer(&buf, &info->format, &info->offset);
		info->stride = dxgi_format_size(info->format);
		return buf;

	case ResourceCopyTargetType::STREAM_OUTPUT:
		// D3D11 cannot report the offset a target was bound at.
		// An `so` source reads as offset 0 whatever the game set,
		// and `->Region` on one measures from the start of the buffer:
		mOrigContext1->SOGetTargets(slot + 1, so_bufs);
		return take_slot(so_bufs, slot);

	case ResourceCopyTargetType::RENDER_TARGET:
		mOrigContext1->OMGetRenderTargets(slot + 1, render_view, NULL);
		return resource_from_view(take_slot(render_view, slot), info);

	case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
		mOrigContext1->OMGetRenderTargets(0, NULL, &depth_view);

		// Depth buffers can't be buffers
		return resource_from_view(depth_view, info);

	case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
		GetUnorderedAccessViewsBatch(mOrigContext1, shader_type, slot, 1, &unordered_view);
		return resource_from_view(unordered_view, info);

	case ResourceCopyTargetType::CUSTOM_RESOURCE:
		{
			CustomResource* custom_resource = resolved_custom ? resolved_custom : GetCustomResource(state);

			if (!custom_resource)
				return nullptr;

			const bool video = custom_resource->override_type == CustomResourceType::VIDEO;
			if (!video)
				custom_resource->expire(mOrigDevice1, mOrigContext1);

			if (dst)
				bind_flags = dst->BindFlags(state, &misc_flags);

			std::unique_ptr<VideoStream, decltype(&VideoRelease)> expired(nullptr, VideoRelease), failed(nullptr, VideoRelease);
			auto video_lock = custom_resource->LockVideo();
			if (video) {
				float time = state->frame ? state->frame->time : G->gTime.load(std::memory_order_relaxed);
				unsigned frame_number = state->frame ? state->frame->number : G->frame_no.load(std::memory_order_relaxed);

				if (custom_resource->video_binding_overridden) {
					const bool substantiated = custom_resource->substantiated;
					custom_resource->expire(mOrigDevice1, mOrigContext1);
					custom_resource->substantiated = substantiated;
				} else {
					if (VideoOwnsTexture(custom_resource) && custom_resource->device != mOrigDevice1)
						expired.reset(custom_resource->ResetVideoRuntimeState());
					if (custom_resource->substantiated)
						failed.reset(VideoRefresh(custom_resource, mOrigContext1, time, frame_number));
					else
						failed.reset(VideoSubstantiate(custom_resource, mOrigDevice1, mOrigContext1, bind_flags, time, frame_number));
				}
			} else {
				custom_resource->Substantiate(mOrigDevice1, bind_flags, misc_flags);
			}

			info->stride = custom_resource->stride;
			info->offset = custom_resource->offset;
			info->format = custom_resource->format;
			info->size = custom_resource->buf_size;

			if (custom_resource->is_null) {
				// Optimisation to allow the resource to be set to null
				// without throwing away the cache so we don't
				// endlessly create & destroy temporary resources.
				info->view = NULL;
				return NULL;
			}

			return share_resource(custom_resource->resource, custom_resource->view, info);
		}

	case ResourceCopyTargetType::INI_PARAMS:
		return share_resource(mHackerDevice->mIniTexture, mHackerDevice->mIniResourceView, info);

	case ResourceCopyTargetType::CURSOR_MASK:
		UpdateCursorResources(state);
		return share_resource(state->cursor_mask_tex, state->cursor_mask_view, info);

	case ResourceCopyTargetType::CURSOR_COLOR:
		UpdateCursorResources(state);
		return share_resource(state->cursor_color_tex, state->cursor_color_view, info);

	case ResourceCopyTargetType::THIS_RESOURCE:
		if (state->this_target)
			return state->this_target->GetResource(state, info);

		if (state->resource) {
			if (state->view_resource_pending) {
				state->view->GetResource(state->resource);
				state->view_resource_pending = false;
			}
			return share_resource(*state->resource, state->view, info);
		}

		COMMAND_LIST_LOG(state, "  \"this\"  is not valid in this context\n");
		return NULL;

	case ResourceCopyTargetType::SWAP_CHAIN:
		{
			HackerSwapChain *mHackerSwapChain = mHackerDevice->GetHackerSwapChain();
			if (mHackerSwapChain) {
				if (G->bb_is_upscaling_bb)
					mHackerSwapChain->GetBuffer(0, __uuidof(ID3D11Resource), (void**)&res);
				else
					mHackerSwapChain->GetOrigSwapChain1()->GetBuffer(0, __uuidof(ID3D11Resource), (void**)&res);
			} else if (!(res = Dx12ShimBackBuffer()))
				COMMAND_LIST_LOG(state, "  Unable to get access to swap chain\n");
		}
		return res;

	case ResourceCopyTargetType::REAL_SWAP_CHAIN:
		{
			HackerSwapChain *mHackerSwapChain = mHackerDevice->GetHackerSwapChain();
			if (mHackerSwapChain)
				mHackerSwapChain->GetOrigSwapChain1()->GetBuffer(0, __uuidof(ID3D11Resource), (void**)&res);
			else if (!(res = Dx12ShimBackBuffer()))
				COMMAND_LIST_LOG(state, "  Unable to get access to real swap chain\n");
		}
		return res;

	case ResourceCopyTargetType::FAKE_SWAP_CHAIN:
		{
			HackerSwapChain *mHackerSwapChain = mHackerDevice->GetHackerSwapChain();
			if (mHackerSwapChain)
				mHackerSwapChain->GetBuffer(0, __uuidof(ID3D11Resource), (void**)&res);
			else if (!(res = Dx12ShimBackBuffer()))
				COMMAND_LIST_LOG(state, "  Unable to get access to fake swap chain\n");
		}
		return res;
	}

	return NULL;
}

// Binds one stream output slot, which means rebinding all four:
// the offset the shader starts writing at goes with the buffer.
static void set_stream_output_slot(ID3D11DeviceContext1 *context, unsigned slot, ID3D11Buffer *buf, UINT offset)
{
	ID3D11Buffer *so_bufs[D3D11_SO_STREAM_COUNT];
	UINT so_offsets[D3D11_SO_STREAM_COUNT] = {};

	context->SOGetTargets(D3D11_SO_STREAM_COUNT, so_bufs);
	if (so_bufs[slot])
		so_bufs[slot]->Release();
	so_bufs[slot] = buf;

	// An offset has the shader write into part of the buffer,
	// not from the start of it,
	// so a draw call can re-skin one object out of a shared mesh:
	//   so0 = ref ResourceFoo->Region($start * $stride, $count * $stride)
	//
	// SOGetTargets() does not report where the other slots were bound,
	// so they are rebound at (UINT)-1, which D3D11 reads as "append":
	// the stage carries on after whatever it last wrote,
	// instead of starting over and overwriting what is there.
	std::fill_n(so_offsets, D3D11_SO_STREAM_COUNT, UINT(-1));
	so_offsets[slot] = offset;
	context->SOSetTargets(D3D11_SO_STREAM_COUNT, so_bufs, so_offsets);
	release_slots(so_bufs, D3D11_SO_STREAM_COUNT, slot);
}

// Binds one render target slot.
// D3D11 sets the whole array and the depth target in one call,
// so the rest is read back to be put straight back.
static void set_render_target_slot(ID3D11DeviceContext1 *context, unsigned slot, ID3D11RenderTargetView *rtv)
{
	ID3D11RenderTargetView *render_view[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
	ID3D11DepthStencilView *depth_view = NULL;

	context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, render_view, &depth_view);

	if (render_view[slot])
		render_view[slot]->Release();
	render_view[slot] = rtv;

	context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, render_view, depth_view);

	release_slots(render_view, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, slot);
	if (depth_view)
		depth_view->Release();
}

// The other half of the same call:
// the depth target, with the render targets read back and put straight back.
static void set_depth_target(ID3D11DeviceContext1 *context, ID3D11DepthStencilView *dsv)
{
	ID3D11RenderTargetView *render_view[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
	ID3D11DepthStencilView *depth_view = NULL;

	context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, render_view, &depth_view);

	if (depth_view)
		depth_view->Release();

	context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, render_view, dsv);

	// Only the depth view was replaced, and it is the caller's,
	// so no slot of this array is kept:
	release_slots(render_view, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
}

// A custom resource destination is also the cache a copy keeps its resource in,
// so what is stored here is what the next run binds, metadata included.
void ResourceCopyTarget::StoreInCustomResource(CommandListState *state, const ResourceCopyInfo &binding, const UINT *source_stride)
{
	CustomResource* custom_resource = GetCustomResource(state, true);
	auto video_lock = custom_resource->LockVideo();

	if (custom_resource_undo_log) {
		save_custom_resource_for_undo(custom_resource);
		if (custom_resource_keep_log && presentation_owned_depth) {
			// A later write in this pass can reuse the same slot for another key.
			uint32_t key = pool_dynamic_index_expression
				? custom_resource->pool->GetSlotKey(custom_resource->pool_index) : UINT32_MAX;
			custom_resource_keep_log->push_back({ custom_resource, key });
		}
	}
	custom_resource->vk_buffer_binding = binding.resource && is_shim_device(state->mOrigDevice1)
		? VkScopeRetainBuffer(binding.resource) : nullptr;
	custom_resource->stride = binding.stride;
	if (source_stride)
		custom_resource->source_stride = *source_stride;
	custom_resource->offset = binding.offset;
	custom_resource->format = binding.format;
	custom_resource->buf_size = binding.size;

	if (binding.resource == NULL && binding.view == NULL) {
		custom_resource->hash_reference = nullptr;
		custom_resource->handle_info.reset();
		// Optimisation to allow the resource to be set to null
		// without throwing away the cache so we don't
		// endlessly create & destroy temporary resources.
		custom_resource->is_null = true;
		if (custom_resource->override_type == CustomResourceType::VIDEO)
			custom_resource->video_binding_overridden = true;
		return;
	}
	custom_resource->is_null = false;

	// If we are passed our own resource (might happen if the
	// resource is used directly in the run() function, or if
	// someone assigned a resource to itself), don't needlessly
	// AddRef() and Release(), and definitely don't Release()
	// before AddRef()
	if (custom_resource->view != binding.view) {
		if (custom_resource->view)
			custom_resource->view->Release();
		custom_resource->view = binding.view;
		if (custom_resource->view)
			custom_resource->view->AddRef();
	}

	if (custom_resource->resource != binding.resource) {
		if (custom_resource->resource)
			custom_resource->resource->Release();
		custom_resource->resource = binding.resource;
		custom_resource->device = state->mOrigDevice1;
		if (custom_resource->resource)
			custom_resource->resource->AddRef();
	}
	if (custom_resource->override_type == CustomResourceType::VIDEO)
		custom_resource->video_binding_overridden = !VideoOwnsTexture(custom_resource);
}

void ResourceCopyTarget::SetResource(CommandListState *state, const ResourceCopyInfo &binding, const UINT *source_stride, const ResourceCopyOperation *operation)
{
	ID3D11DeviceContext1 *mOrigContext1 = state->mOrigContext1;

	// Whatever a resolve made earlier in this run says about a slot, it no longer says it after this.
	// Also on the way in, since ResolveSlot() and the custom resource lookup below evaluate expressions of their own,
	// and one of them could resolve a slot or pool that the copy before this has just replaced:
	// (a t or cb slot is the exception, which only drops the resolves of its own slot, below)
	bool cached_slot = type == ResourceCopyTargetType::CONSTANT_BUFFER || type == ResourceCopyTargetType::SHADER_RESOURCE;
	InvalidateResolvedAround invalidate(state, cached_slot ? ResolvedInvalidation::OWN_SLOT : ResolvedInvalidation::ALL);

	ID3D11Buffer *buf = NULL;
	ID3D11ShaderResourceView *resource_view = NULL;
	ID3D11UnorderedAccessView *unordered_view = NULL;
	UINT uav_counter = -1; // TODO: Allow this to be set
	// The vertex buffer and constant buffer region calls take these by address,
	// so they need somewhere of their own to live:
	UINT vb_stride = 0, vb_offset = 0;
	UINT cb_first = 0, cb_count = 0;

	// Shadows the member for the dynamic slot case (ps-t[$i]):
	unsigned slot = ResolveSlot(state);
	if (slot == UINT_MAX) {
		if (G->analyse_frame && DesktopAnalysis::commands)
			DesktopAnalysis::commands->Result("unresolved_slot");
		return;
	}

	if (G->analyse_frame && DesktopAnalysis::commands) {
		const char *result = state->slot_cache || state->mHackerContext->IsDx12ShimContext() ? "staged" : "issued";
		switch (type) {
		case ResourceCopyTargetType::CONSTANT_BUFFER:
		case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
		case ResourceCopyTargetType::SHADER_RESOURCE:
			DesktopAnalysis::commands->Bind(slot_log_name(*this, slot), result);
			break;
		case ResourceCopyTargetType::VERTEX_BUFFER:
			DesktopAnalysis::commands->Bind("vb" + std::to_string(slot), result);
			break;
		case ResourceCopyTargetType::INDEX_BUFFER:
			DesktopAnalysis::commands->Bind("ib", result);
			break;
		case ResourceCopyTargetType::RENDER_TARGET:
			DesktopAnalysis::commands->Bind("o" + std::to_string(slot), result);
			break;
		default:
			break;
		}
	}

	if (cached_slot)
		invalidate_resolved_slots(state, type, shader_type, slot);

	// Binding an output unbinds the t slots that view it, so t writes pending until now must land before it:
	bool output_bind = type == ResourceCopyTargetType::STREAM_OUTPUT
		|| type == ResourceCopyTargetType::RENDER_TARGET
		|| type == ResourceCopyTargetType::DEPTH_STENCIL_TARGET
		|| type == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW;
	if (output_bind)
		flush_slot_cache(state);

	switch(type) {
	case ResourceCopyTargetType::CONSTANT_BUFFER:

		buf = (ID3D11Buffer*)binding.resource;

		if (!binding.size) {
			if (binding.offset > 0)
				LogOverlayW(LOG_DIRE, L"BUG: SetResource called with offset=%d but buf_size=0 for CONSTANT_BUFFER, falling back to plugging the entire buffer\n", binding.offset);
			if (state->slot_cache)
				state->slot_cache->SetConstantBuffers(shader_type, slot, 1, &buf, &cb_first, &cb_count);
			else
				SetConstantBuffersBatch(mOrigContext1, shader_type, slot, 1, &buf);
			return;
		}

		// Derive FirstConstant from data offset in bytes, where each constant is 16 bytes long (4 * 32-bit components).
		// FirstConstant specifies index of the first constant of CB region that is currently visible to shaders (bound via VSSetConstantBuffers1).
		cb_first = binding.offset / 16;
		// Derive NumConstants from data size in bytes, where each constant is 16 bytes long (4 * 32-bit components).
		// NumConstants define length of CB region in constants that is currently visible to shaders (bound via VSSetConstantBuffers1).
		cb_count = binding.size / 16;

		if (state->slot_cache)
			state->slot_cache->SetConstantBuffers(shader_type, slot, 1, &buf, &cb_first, &cb_count);
		else
			SetConstantBufferRegionsBatch(mOrigContext1, shader_type, slot, 1, &buf, &cb_first, &cb_count);
		return;

	case ResourceCopyTargetType::SHADER_RESOURCE:
		resource_view = (ID3D11ShaderResourceView*)binding.view;
		BindCommandListSrvs(state, shader_type, slot, 1, &resource_view);
		break;

	// TODO: case ResourceCopyTargetType::SAMPLER: // Not an ID3D11Resource, need to think about this one
	// TODO: 	break;

	case ResourceCopyTargetType::VERTEX_BUFFER:
		buf = (ID3D11Buffer*)binding.resource;
		vb_stride = binding.stride;
		vb_offset = binding.offset;
		if (state->shim)
			state->shim->SetVertexBuffers(slot, 1, &buf, &vb_stride, &vb_offset);
		else
			mOrigContext1->IASetVertexBuffers(slot, 1, &buf, &vb_stride, &vb_offset);
		if (slot == 1 && operation && binding.resource && state->texture_override && dx12_shim && mOrigContext1 == dx12_shim->shim_context)
			Dx12NoteSkinBinding(false, state->texture_override, operation);
		break;

	case ResourceCopyTargetType::INDEX_BUFFER:
		buf = (ID3D11Buffer*)binding.resource;
		if (state->shim)
			state->shim->SetIndexBuffer(buf, binding.format, binding.offset);
		else
			mOrigContext1->IASetIndexBuffer(buf, binding.format, binding.offset);
		if (operation && binding.resource && state->texture_override && dx12_shim && mOrigContext1 == dx12_shim->shim_context)
			Dx12NoteSkinBinding(true, state->texture_override, operation);
		break;

	case ResourceCopyTargetType::STREAM_OUTPUT:
		set_stream_output_slot(mOrigContext1, slot, (ID3D11Buffer*)binding.resource, binding.offset);
		break;

	case ResourceCopyTargetType::RENDER_TARGET:
		set_render_target_slot(mOrigContext1, slot, (ID3D11RenderTargetView*)binding.view);
		break;

	case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
		set_depth_target(mOrigContext1, (ID3D11DepthStencilView*)binding.view);
		break;

	case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
		// XXX: HERE BE UNTESTED CODE PATHS!
		unordered_view = (ID3D11UnorderedAccessView*)binding.view;
		// XXX: Not clear if this will unbind other UAVs or not?
		// TODO: Allow pUAVInitialCounts to optionally be set
		SetUnorderedAccessViewsBatch(state, shader_type, slot, 1, &unordered_view, &uav_counter);
		break;

	case ResourceCopyTargetType::CUSTOM_RESOURCE:
		StoreInCustomResource(state, binding, source_stride);
		break;

	case ResourceCopyTargetType::THIS_RESOURCE:
		if (state->lod_textures && state->this_target && !state->post &&
		    state->this_target->type == ResourceCopyTargetType::SHADER_RESOURCE &&
		    state->this_target->shader_type == L'p' && !state->this_target->slot_expression &&
		    state->texture_override && state->texture_override->desktop_hash)
			state->lod_textures->record(lod_texture, state->this_target->slot);
		if (state->this_target)
			return state->this_target->SetResource(state, binding, nullptr, operation);

		if (state->resource) {
			state->view_resource_pending = false;
			if (*state->resource)
				(*state->resource)->Release();
			*state->resource = binding.resource;
			break;
		}

		COMMAND_LIST_LOG(state, "  \"this\" target cannot be set outside of a checktextureoverride or indirect draw call context\n");
		break;

	case ResourceCopyTargetType::INI_PARAMS:
	case ResourceCopyTargetType::SWAP_CHAIN:
	case ResourceCopyTargetType::FAKE_SWAP_CHAIN:
	case ResourceCopyTargetType::CPU:
		// Only way we could "set" a resource to the (fake) back buffer is by
		// copying to it. Might implement overwrites later, but no
		// pressing need. To write something to the back buffer, assign
		// it as a render target instead.
		//
		// We can't set values on the CPU directly from here, since the
		// values won't have finished transferring yet. These will be
		// set from elsewhere.
		break;
	}

	if (output_bind && state->slot_cache)
		state->slot_cache->OnOutputsChanged();
}

D3D11_BIND_FLAG ResourceCopyTarget::BindFlags(CommandListState *state, D3D11_RESOURCE_MISC_FLAG *misc_flags)
{
	switch(type) {
		case ResourceCopyTargetType::CONSTANT_BUFFER:
			return D3D11_BIND_CONSTANT_BUFFER;
		case ResourceCopyTargetType::SHADER_RESOURCE:
			return D3D11_BIND_SHADER_RESOURCE;
		case ResourceCopyTargetType::VERTEX_BUFFER:
			return D3D11_BIND_VERTEX_BUFFER;
		case ResourceCopyTargetType::INDEX_BUFFER:
			return D3D11_BIND_INDEX_BUFFER;
		case ResourceCopyTargetType::STREAM_OUTPUT:
			return D3D11_BIND_STREAM_OUTPUT;
		case ResourceCopyTargetType::RENDER_TARGET:
			return D3D11_BIND_RENDER_TARGET;
		case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
			return D3D11_BIND_DEPTH_STENCIL;
		case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
			return D3D11_BIND_UNORDERED_ACCESS;
		case ResourceCopyTargetType::CUSTOM_RESOURCE:
		case ResourceCopyTargetType::POOL:
		{
			// Look the pool's template up instead of resolving an element
			// (passing no state): every element's flags come from the
			// template, since PropagateFlags updates both and
			// InitializeResource copies the template's metadata. This is
			// called from GetResource() to substantiate the *source* of a
			// copy, before unless_null has had a chance to cancel it, and
			// resolving an element postpones its expiration and can lazily
			// create its resource. A statically indexed element is still
			// returned directly.
			CustomResource* custom_resource = GetCustomResource(nullptr);
			if (misc_flags)
				*misc_flags = custom_resource->misc_flags;
			return custom_resource->bind_flags;
		}
		case ResourceCopyTargetType::THIS_RESOURCE:
			if (state) {
				if (state->this_target)
					return state->this_target->BindFlags(state);

				if (state->call_info && state->call_info->indirect_buffer) {
					if (misc_flags)
						*misc_flags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
					// No bind flags required, but a common scenario would be copying
					// from a resource with D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS
					// that will need to be cleared out if we have neither SRV or UAV
					// set, which is handled in RecreateCompatibleBuffer()
					return (D3D11_BIND_FLAG)0;
				}
			}
			// Bind flags are unknown since this cannot be resolved
			// until runtime:
			return (D3D11_BIND_FLAG)0;
		case ResourceCopyTargetType::INI_PARAMS:
		case ResourceCopyTargetType::SWAP_CHAIN:
		case ResourceCopyTargetType::CPU:
			// N/A since swap chain can't be set as a destination
			return (D3D11_BIND_FLAG)0;
	}

	// Shouldn't happen. No return value makes sense, so raise an exception
	throw(std::range_error("Bad 3DMigoto ResourceCopyTarget"));
}

static bool find_native_output_filter_overrides(ResourceCopyTarget &target, CommandListState *state,
		TextureOverrideMatches *matches)
{
	const unsigned slot = target.ResolveSlot(state);
	ID3D11View *output_view = nullptr;
	bool owned = true;
	HackerContext *context = state->mHackerContext;
	if (slot != UINT_MAX && context->InDrawCommandLists(state->call_info)) {
		// Filters on the output views are typically evaluated by several
		// sections for every draw call, which cannot rebind them unseen:
		if (target.type == ResourceCopyTargetType::RENDER_TARGET) {
			if (!context->mDrawOutputRtvsKnown) {
				state->mOrigContext1->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT,
						context->mDrawOutputRtvs, nullptr);
				for (ID3D11RenderTargetView *view : context->mDrawOutputRtvs)
					if (view)
						view->Release();
				context->mDrawOutputRtvsKnown = true;
			}
			output_view = context->mDrawOutputRtvs[slot];
		} else {
			if (!context->mDrawOutputDsvKnown) {
				state->mOrigContext1->OMGetRenderTargets(0, nullptr, &context->mDrawOutputDsv);
				if (context->mDrawOutputDsv)
					context->mDrawOutputDsv->Release();
				context->mDrawOutputDsvKnown = true;
			}
			output_view = context->mDrawOutputDsv;
		}
		owned = false;
	} else if (slot != UINT_MAX) {
		if (target.type == ResourceCopyTargetType::RENDER_TARGET) {
			ID3D11RenderTargetView *targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
			state->mOrigContext1->OMGetRenderTargets(slot + 1, targets, nullptr);
			output_view = take_slot(targets, slot);
		} else {
			ID3D11DepthStencilView *depth_view = nullptr;
			state->mOrigContext1->OMGetRenderTargets(0, nullptr, &depth_view);
			output_view = depth_view;
		}
	}

	// The filter distinguishes a bound target with no matches from an unbound one.
	bool bound = output_view != nullptr;
	if (output_view) {
		if (!TextureOverrideViewKnownMiss(output_view)) {
			ID3D11Resource *resource = nullptr;
			output_view->GetResource(&resource);
			bound = resource != nullptr;
			if (resource) {
				target.MatchTextureOverrides(state, ResourceCopyInfo(resource, nullptr), matches);
				NoteTextureOverrideViewResource(output_view, resource);
				resource->Release();
			}
		}
		if (owned)
			output_view->Release();
	}
	return bound;
}

void ResourceCopyTarget::FindTextureOverrides(CommandListState *state, bool *resource_found, TextureOverrideMatches *matches)
{
	ResolvedResourceRead resolved(*this, state);

	if (resource_found)
		*resource_found = !!resolved->info.resource;

	if (resolved->info.resource)
		MatchTextureOverrides(state, resolved->info, matches);
}

// What `o0 == 1234` compares, and what CheckTextureOverride runs:
// the [TextureOverride] sections matching a resource that has already been resolved.
void ResourceCopyTarget::MatchTextureOverrides(CommandListState *state, const ResourceCopyInfo &info, TextureOverrideMatches *matches)
{
	ID3D11Resource *resource = info.resource;
	// For vertex and index buffers the game may pack multiple meshes into
	// one buffer and bind them at different offsets. In that case the base
	// resource hash alone is not enough – we must use the same region data hash 
	// that IASetVertexBuffers / IASetIndexBuffer computed and stored in 
	// mCurrentVertexBuffers[] /mCurrentIndexBuffer, and that the hunting overlay displays.
	// That way the hash the user copies from the overlay matches the one looked up
	// here, and ini `CheckTextureOverride` triggers [TextureOverride] sections correctly.
	if (G->track_region_hashes)
	{
		// Region hashing is only applicable to vertex/index buffers where offsets define subregions of a shared resource.
		UINT region_offset = 0, region_size = 0;
		switch (this->type) {
			case ResourceCopyTargetType::VERTEX_BUFFER:
				region_offset = GetVertexBufferRegionOffset(info.stride, state->call_info, info.offset);
				region_size = GetVertexBufferRegionSize(info.stride, state->call_info);
				break;

			case ResourceCopyTargetType::INDEX_BUFFER:
				region_offset = GetIndexBufferRegionOffset(info.format, state->call_info, info.offset);
				region_size = GetIndexBufferRegionSize(info.format, state->call_info);
				break;
		}

		// Originally, 3dmigoto has 2 methods of TextureOverride matching:
		// 1. Hash Matching - prefilter by hash, filter by call_info: stored in G->mTextureOverrideMap (hash -> vector<TextureOverride>).
		// 2. Fuzzy Matching - prefilter by match options, filter by call_info: stored in G->mFuzzyTextureOverrides (set<FuzzyMatchResourceDesc, FuzzyMatchResourceDescLess>).
		// Those methods cannot be used for SAME TextureOverride - if hash is defined, fuzzy match options will be ignored by INI parser.
		if (!region_size) 
		{
			// Resource isn't index or vertex buffer, or region size cannot be computed.
			// Fallback to original behavior. 
			// Run Hash Matching and Fuzzy Matching.
			find_texture_overrides_for_resource(resource, matches, state->call_info);
		} 
		else 
		{
			// For region hashes we need another method - prefilter by call_info, filter by hash.
			// This path has higher CPU cost than Hash Matching, but it's still WAY cheaper than to region-hash every IB or VB.

			// Prefilter TextureOverride sections from G->mTextureOverrideMap by call_info.
			TextureOverrideFuzzyMatches* draw_info_matches = get_fuzzy_matches_by_draw_info(state->call_info);

			uint32_t region_hash = 0;

			// Filter prefiltering results by hash.
			if (draw_info_matches) {
				Profiling::State profiling_state;
				if (Profiling::mode == Profiling::Mode::SUMMARY)
					Profiling::start(&profiling_state);

				// Calculate region hash.
				region_hash = GetRegionHash(state->mHackerContext, (ID3D11Buffer*)resource, region_offset, region_size);

				if (Profiling::mode == Profiling::Mode::SUMMARY)
					Profiling::end(&profiling_state, &Profiling::region_tracking_overhead);

				// Run Hash Matching.
				if (region_hash) {
					// By region hash.
					find_texture_overrides_by_hash_from_fuzzy_matches(region_hash, draw_info_matches, matches, state->call_info);
				} else {
					// By full resource hash.
					find_texture_overrides_for_resource_by_hash_from_fuzzy_matches(resource, draw_info_matches, matches, state->call_info);
				}
			}

			// Run Fuzzy Matching. Fuzzy candidates depend on the resource
			// description only, not on the region, so the per resource
			// cache applies here too - but only its fuzzy list, hash matching
			// was done above by region_hash.
			find_fuzzy_texture_overrides_for_resource(resource, matches, state->call_info);
		}
	}
	else
	{
		find_texture_overrides_for_resource(resource, matches, state->call_info);
	}

	//COMMAND_LIST_LOG(state, "  found texture hash = %08llx\n", hash);
}

// The filter_index of the highest priority match for a resource that was bound.
static float matches_filter_index(std::span<TextureOverride *const> matches)
{
	// A resource was bound, but no matching texture override was found:
	if (matches.empty())
		return 0.0f;

	// If there are multiple matches, we want the filter_index with the
	// highest priority, which will be the last in the list that has a
	// filter index. In the future we may also want a namespaced version of
	// this (and checktextureoverride) to limit the check to sections
	// appearing in the same namespace or with a given prefix (but we don't
	// want to do string processing on the namespace here - the candidates
	// should already be narrowed down during ini parsing):
	for (auto rit = matches.rbegin(); rit != matches.rend(); ++rit) {
		if ((*rit)->filter_index != FLT_MAX)
			return (*rit)->filter_index;
	}

	// No match had a filter_index, but there was at least one match:
	return 1.0f;
}

// `o0 == 1234`: the filter_index of the [TextureOverride] matching whatever this target holds.
// Worked out on the first comparison of a run and reused by the rest,
// since the matching costs a handle info lookup, the global lock and a walk of the resource's candidates.
float ResourceCopyTarget::TextureFilterIndex(CommandListState *state)
{
	ResolvedResourceRead resolved(*this, state);
	float filter_index;

	if (resolved->FilterIndex(&filter_index))
		return filter_index;

	// If there is no resource bound we want to return a special value that
	// is distinct from simply not finding a texture override section. For
	// backwards compatibility we use negative zero -0.0, because any
	// existing fixes that test for zero/non-zero to check if a matching
	// [TextureOverride] is present would expect an unbound texture to
	// never have a hash and therefore be equal to 0, and -0.0 *is* equal
	// to +0, so these will continue to work. To explicitly test for an
	// unassigned resource, use this HLSL to reinterpret the values as
	// integers and check the sign bit:
	//
	// if (asint(IniParams[0].x) == asint(-0.0)) { ... }
	//
	filter_index = -0.0f;

	if (resolved->info.resource) {
		TextureOverrideMatches matches;

		MatchTextureOverrides(state, resolved->info, &matches);
		filter_index = matches_filter_index(matches);
	}

	resolved->SetFilterIndex(filter_index);

	return filter_index;
}

float ResourceCopyTarget::GetResourceId(CommandListState* state)
{
	ResolvedResourceRead resolved(*this, state);

	// The skinning ABI maps the compute palette (cs-t2) to vs-t0. Native
	// stream output may only have the vertex palette. Alias identity, not data.
	if (!resolved->info.resource && type == ResourceCopyTargetType::SHADER_RESOURCE &&
	    shader_type == L'c' && slot == 2 && !slot_expression && !G->skin_blend_by_texcoord.empty() &&
	    state->call_info && state->call_info->type == DrawCall::Draw && !state->call_info->FirstVertex &&
	    state->this_target && state->this_target->type == ResourceCopyTargetType::VERTEX_BUFFER &&
	    state->this_target->slot == 2 && !state->mHackerContext->IsDx12ShimContext() && state->texture_override) {
		const auto *match = skin_blend_override(state);
		if (match && state->texture_override->desktop_hash == match->blend) {
			ResourceCopyTarget palette;
			palette.type = ResourceCopyTargetType::SHADER_RESOURCE;
			palette.shader_type = L'v';
			return palette.GetResourceId(state);
		}
	}
	if (!resolved->info.resource)
		return 0.0f;

	// Stream output and vertex bindings can wrap the same game range with different sizes.
	if (state->mHackerContext->IsDx12ShimContext() && !ShimNative() &&
	    ShimResourceOf(resolved->info.resource)->dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
		const auto &identity = static_cast<ShimBuffer*>(resolved->info.resource)->game_identity;
		if (identity.serial)
			return EncodeFloat30(crc32c_hw(0, &identity, sizeof(identity)));
	}

	// Hash 64-bit pointer to mix bits
	uint64_t hash = HashPointer(resolved->info.resource);

	// Encode 64-bit hash as float30 to preserve as much precision as possible at low cost.
	return EncodeFloat30((uint32_t)hash);
}

float ResourceCopyTarget::GetPoolId()
{
	CustomResourcePool* pool = custom_resource_pool;

	if (!pool)
		return 0.0f;

	// Hash 64-bit pointer to mix bits
	uint64_t hash = HashPointer(pool->ResolvePool());

	// Encode 64-bit hash as float30 to preserve as much precision as possible at low cost.
	return EncodeFloat30((uint32_t)hash);
}

namespace ResourcePropertyResult {
	constexpr float UNKNOWN             = -1.0f;
	constexpr float RESOURCE_NOT_FOUND  = -2.0f;
	constexpr float NOT_A_BUFFER        = -3.0f;
	constexpr float NOT_A_TEXTURE       = -4.0f;
}

ResourceDescInfo ResourceDescInfo::Describe(ID3D11Resource *resource)
{
	ResourceDescInfo info;

	resource->GetType(&info.dimension);

	switch (info.dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
		{
			D3D11_BUFFER_DESC desc;
			static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
			info.width = desc.ByteWidth;
			info.stride = desc.StructureByteStride;
			info.bind_flags = desc.BindFlags;
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
		{
			D3D11_TEXTURE1D_DESC desc;
			static_cast<ID3D11Texture1D*>(resource)->GetDesc(&desc);
			info.width = desc.Width;
			info.height = 1;
			info.array_size = desc.ArraySize;
			info.mip_levels = desc.MipLevels;
			info.bind_flags = desc.BindFlags;
			info.format = desc.Format;
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
		{
			D3D11_TEXTURE2D_DESC desc;
			static_cast<ID3D11Texture2D*>(resource)->GetDesc(&desc);
			info.samples = desc.SampleDesc.Count;
			info.width = desc.Width;
			info.height = desc.Height;
			info.array_size = desc.ArraySize;
			info.mip_levels = desc.MipLevels;
			info.bind_flags = desc.BindFlags;
			info.format = desc.Format;
			break;
		}
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
		{
			D3D11_TEXTURE3D_DESC desc;
			static_cast<ID3D11Texture3D*>(resource)->GetDesc(&desc);
			info.depth = desc.Depth;
			info.width = desc.Width;
			info.height = desc.Height;
			info.mip_levels = desc.MipLevels;
			info.bind_flags = desc.BindFlags;
			info.format = desc.Format;
			break;
		}
	}

	return info;
}

// Read on the first ask, and handed to every later property of the same resolve.
const ResourceDescInfo &ResolvedResource::Description()
{
	if (!described) {
		desc = ResourceDescInfo::Describe(info.resource);
		described = true;
	}

	return desc;
}

bool ResolvedResource::FilterIndex(float *filter_index) const
{
	if (!filtered)
		return false;

	*filter_index = filter;
	return true;
}

void ResolvedResource::SetFilterIndex(float filter_index)
{
	filter = filter_index;
	filtered = true;
}

void ResolvedResource::Release()
{
	if (info.resource)
		info.resource->Release();
	if (info.view)
		info.view->Release();

	key = ResolvedResourceKey();
	info = ResourceCopyInfo();
	described = false;
	filtered = false;
}

// A run has a state of its own, so there is never a scope already open on it to share.
// The references the resolves took are dropped when the run ends.
ResolvedResourceScope::ResolvedResourceScope(CommandListState *state) :
	owner(state)
{
	owner->resolved_resources = resolved;
	owner->resolved_capacity = ARRAYSIZE(resolved);
	owner->resolved_count = 0;
}

ResolvedResourceScope::~ResolvedResourceScope()
{
	for (unsigned i = 0; i < owner->resolved_count; i++)
		resolved[i].Release();

	owner->resolved_resources = NULL;
	owner->resolved_capacity = 0;
	owner->resolved_count = 0;
}

// Resolves the target for a property read or a filter index comparison.
// A resolve of the same resource made earlier in this run is handed back instead,
// and a new one is kept for the rest of the run.
// `local` is where a resolve goes when there is no cache to keep it in, and is the caller's to release.
ResolvedResource *ResourceCopyTarget::ResolveForProperty(CommandListState *state, ResolvedResource *local, CustomResource *custom_resource)
{
	ResolvedResource *entry = local;
	bool custom = type == ResourceCopyTargetType::CUSTOM_RESOURCE;

	// Resolved here rather than inside GetResource(),
	// so that a dynamic pool index is evaluated once and its element can go in the key:
	if (custom && !custom_resource)
		custom_resource = GetCustomResource(state);

	// An unassigned pool element has nothing to resolve:
	// handing it to GetResource() would evaluate its index a second time.
	if (custom && !custom_resource)
		return local;

	// A slot given as an expression is left out:
	// resolving it is GetResource()'s job,
	// and asking for it here as well would evaluate that expression, and repeat anything it warns about, a second time.
	// The back buffer is left out because holding a reference on it blocks ResizeBuffers(),
	// which is what forbid_view_cache already says about it.
	if (state && state->resolved_resources && !slot_expression && !forbid_view_cache) {
		ResolvedResourceKey key;
		key.type = type;
		key.shader_type = shader_type;
		key.slot = ResolveSlot(state);
		key.custom_resource = custom_resource;
		key.pool = custom_resource_pool;

		for (unsigned i = 0; i < state->resolved_count; i++) {
			if (state->resolved_resources[i].key == key)
				return &state->resolved_resources[i];
		}

		if (state->resolved_count < state->resolved_capacity) {
			entry = &state->resolved_resources[state->resolved_count++];
			entry->key = key;
		}
	}

	entry->info.resource = GetResource(state, &entry->info, NULL, custom_resource);
	return entry;
}

ResolvedResourceRead::ResolvedResourceRead(ResourceCopyTarget &target, CommandListState *state, CustomResource *custom_resource) :
	resolved(target.ResolveForProperty(state, &local, custom_resource))
{
}

ResolvedResourceRead::~ResolvedResourceRead()
{
	if (resolved == &local)
		local.Release();
}

// A custom resource answers for a property out of its own metadata,
// which lets an ini line read back what it asked for before the resource exists.
// Returns true with no metadata for ordinary targets.
// Returns false for a pool element that is not assigned yet:
// it has no metadata to answer from,
// and must not reach GetResource(), whose CUSTOM_RESOURCE case dereferences it without a null check.
bool ResourceCopyTarget::TryResolvePropertyMetadata(CommandListState *state, CustomResource **custom_resource)
{
	*custom_resource = NULL;

	if (type != ResourceCopyTargetType::CUSTOM_RESOURCE)
		return true;

	*custom_resource = GetCustomResource(state);
	return *custom_resource != NULL;
}

// The bookkeeping every <target>->Property accessor shares:
// resolve the target, read one property off the resource,
// then release what the resolve took unless it is being kept for the rest of the run.
// A target with nothing bound reads as RESOURCE_NOT_FOUND,
// and read() returns UNKNOWN for a resource that cannot answer for the property.
template <typename ReadProperty>
float ResourceCopyTarget::ResourceProperty(CommandListState *state, ReadProperty read, CustomResource *custom_resource)
{
	ResolvedResourceRead resolved(*this, state, custom_resource);

	float ret = ResourcePropertyResult::RESOURCE_NOT_FOUND;
	if (resolved->info.resource)
		ret = read(*resolved);

	return ret;
}

// Where in the buffer the slot's contents start.
// A vertex or index buffer is offset by the draw call as well as by the bind,
// which is what the call_info is for;
// a constant buffer carries only the offset it was bound at.
UINT ResourceCopyTarget::BufferRegionOffset(CommandListState *state, const ResourceCopyInfo &info)
{
	switch (type) {
		case ResourceCopyTargetType::VERTEX_BUFFER:
			return GetVertexBufferRegionOffset(info.stride, state->call_info, info.offset);
		case ResourceCopyTargetType::INDEX_BUFFER:
			return GetIndexBufferRegionOffset(info.format, state->call_info, info.offset);
		case ResourceCopyTargetType::CONSTANT_BUFFER:
			return info.offset;
	}

	return 0;
}

// Every <target>->Property below reads from the resource description rather than from the view,
// so for a texture array or a mip level SRV they report the whole resource,
// not the part the view exposes.

float ResourceCopyTarget::GetResourceStride(CommandListState* state)
{
	// Constant Buffers have fixed stride of 16 bytes (4 x 32-bit values).
	if (type == ResourceCopyTargetType::CONSTANT_BUFFER)
		return 16.0f;

	CustomResource *custom_resource;
	if (!TryResolvePropertyMetadata(state, &custom_resource))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	if (custom_resource) {
		if (custom_resource->override_stride != -1)
			return (float)custom_resource->override_stride;

		if (custom_resource->override_format != (DXGI_FORMAT)-1 &&
			custom_resource->override_format != DXGI_FORMAT_UNKNOWN)
			return (float)dxgi_format_size(custom_resource->override_format);
	}

	return ResourceProperty(state, [](ResolvedResource &resolved) {
		if (resolved.info.stride)
			return (float)resolved.info.stride;

		const ResourceDescInfo &desc = resolved.Description();
		if (!desc.is_buffer())
			return ResourcePropertyResult::NOT_A_BUFFER;

		// A buffer that is not structured has no stride of its own to report:
		return desc.stride ? (float)desc.stride : ResourcePropertyResult::UNKNOWN;
	}, custom_resource);
}

float ResourceCopyTarget::GetResourceFormat(CommandListState* state)
{
	CustomResource *custom_resource;
	if (!TryResolvePropertyMetadata(state, &custom_resource))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	if (custom_resource) {
		if (custom_resource->override_format != (DXGI_FORMAT)-1 &&
			custom_resource->override_format != DXGI_FORMAT_UNKNOWN)
			return (float)custom_resource->override_format;

		auto lock = custom_resource->LockVideo();
		if (custom_resource->format != DXGI_FORMAT_UNKNOWN)
			return (float)custom_resource->format;
	}

	// The slot's own format first, then the view's, then the resource's:
	return ResourceProperty(state, [this](ResolvedResource &resolved) {
		DXGI_FORMAT format = resolved.info.format;

		if (format == DXGI_FORMAT_UNKNOWN && resolved.info.view)
			format = GetViewInfo(type, resolved.info.view).format;

		if (format == DXGI_FORMAT_UNKNOWN)
			format = resolved.Description().format;

		return format == DXGI_FORMAT_UNKNOWN ? ResourcePropertyResult::UNKNOWN : (float)format;
	}, custom_resource);
}

float ResourceCopyTarget::GetResourceWidth(CommandListState* state)
{
	CustomResource *custom_resource;
	if (!TryResolvePropertyMetadata(state, &custom_resource))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	if (custom_resource && custom_resource->override_width != -1)
		return (float)custom_resource->override_width;

	return ResourceProperty(state, [](ResolvedResource &resolved) {
		const ResourceDescInfo &desc = resolved.Description();
		return desc.is_texture() ? (float)desc.width : ResourcePropertyResult::NOT_A_TEXTURE;
	}, custom_resource);
}

float ResourceCopyTarget::GetResourceHeight(CommandListState* state)
{
	CustomResource *custom_resource;
	if (!TryResolvePropertyMetadata(state, &custom_resource))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	if (custom_resource && custom_resource->override_height != -1)
		return (float)custom_resource->override_height;

	return ResourceProperty(state, [](ResolvedResource &resolved) {
		const ResourceDescInfo &desc = resolved.Description();
		return desc.is_texture() ? (float)desc.height : ResourcePropertyResult::NOT_A_TEXTURE;
	}, custom_resource);
}

float ResourceCopyTarget::GetResourceArray(CommandListState* state)
{
	CustomResource *custom_resource;
	if (!TryResolvePropertyMetadata(state, &custom_resource))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	if (custom_resource && custom_resource->override_array != -1)
		return (float)custom_resource->override_array;

	return ResourceProperty(state, [](ResolvedResource &resolved) {
		// A 3D texture has depth where the others have an array,
		// and reads as NOT_A_TEXTURE here rather than reporting one:
		const ResourceDescInfo &desc = resolved.Description();
		return desc.has_array()
			? (float)desc.array_size : ResourcePropertyResult::NOT_A_TEXTURE;
	}, custom_resource);
}

float ResourceCopyTarget::GetResourceMips(CommandListState* state)
{
	CustomResource *custom_resource;
	if (!TryResolvePropertyMetadata(state, &custom_resource))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	if (custom_resource && custom_resource->override_mips != -1)
		return (float)custom_resource->override_mips;

	return ResourceProperty(state, [](ResolvedResource &resolved) {
		const ResourceDescInfo &desc = resolved.Description();
		return desc.is_texture()
			? (float)desc.mip_levels : ResourcePropertyResult::NOT_A_TEXTURE;
	}, custom_resource);
}

float ResourceCopyTarget::GetResourceTextureDistance(CommandListState* state)
{
	auto *target = member_args[0].filter.get();
	auto *filter = target ? target->GetFilter() : nullptr;
	const bool fingerprint = evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_FINGERPRINT_DISTANCE;
	if (!filter || filter->match_distance < 0 || filter->match_fingerprint.has_value() != fingerprint)
		return ResourcePropertyResult::UNKNOWN;

	ResourceCopyInfo info;
	Microsoft::WRL::ComPtr<ID3D11Resource> resource;
	resource.Attach(GetResource(state, &info));
	Microsoft::WRL::ComPtr<ID3D11View> view;
	view.Attach(info.view);
	if (!resource)
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	TextureHashQuery query{resource.Get(), view.Get()};
	if (fingerprint) {
		query.hash.value = TextureFingerprint{};
		query.distance_format = filter->match_format;
	}
	auto *request = &query;
	GetTextureHashes(state->mHackerContext, {&request, 1});
	return query.known ? float(texture_distance(*filter, query.hash)) : ResourcePropertyResult::UNKNOWN;
}

// Returns the D3D11_BIND_FLAGs of a resource.
D3D11_BIND_FLAG ResourceCopyTarget::GetResourceBindFlags(CommandListState *state)
{
	CustomResource *custom_resource;
	if (!TryResolvePropertyMetadata(state, &custom_resource))
		return (D3D11_BIND_FLAG)0;

	if (custom_resource)
		return custom_resource->bind_flags;

	// Not through ResourceProperty(): bind flags are not a float,
	// and a target with nothing bound simply has none, which 0 already says.
	ResolvedResourceRead resolved(*this, state, custom_resource);

	D3D11_BIND_FLAG ret = (D3D11_BIND_FLAG)0;
	if (resolved->info.resource)
		ret = (D3D11_BIND_FLAG)resolved->Description().bind_flags;

	return ret;
}

float ResourceCopyTarget::GetResourceSize(CommandListState* state)
{
	CustomResource *custom_resource;
	if (!TryResolvePropertyMetadata(state, &custom_resource))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	if (custom_resource) {
		auto lock = custom_resource->LockVideo();
		if (custom_resource->buf_size > 0)
			return (float)custom_resource->buf_size;
	}

	return ResourceProperty(state, [](ResolvedResource &resolved) {
		if (resolved.info.size)
			return (float)resolved.info.size;

		const ResourceDescInfo &desc = resolved.Description();
		if (!desc.is_buffer())
			return ResourcePropertyResult::NOT_A_BUFFER;

		return desc.width ? (float)desc.width : ResourcePropertyResult::UNKNOWN;
	}, custom_resource);
}

float ResourceCopyTarget::GetResourceOffset(CommandListState* state)
{
	return ResourceProperty(state, [&](ResolvedResource &resolved) {
		if (!resolved.Description().is_buffer())
			return ResourcePropertyResult::NOT_A_BUFFER;

		switch (type) {
			case ResourceCopyTargetType::VERTEX_BUFFER:
			case ResourceCopyTargetType::INDEX_BUFFER:
			case ResourceCopyTargetType::CONSTANT_BUFFER:
				return (float)BufferRegionOffset(state, resolved.info);
		}

		// Every other buffer slot is bound whole:
		return ResourcePropertyResult::UNKNOWN;
	});
}

float ResourceCopyTarget::GetResourceRegionHash(CommandListState* state)
{
	CustomResource *custom_resource;
	if (!TryResolvePropertyMetadata(state, &custom_resource))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	return ResourceProperty(state, [&](ResolvedResource &resolved) {
		if (!resolved.Description().is_buffer())
			return ResourcePropertyResult::NOT_A_BUFFER;

		UINT region_offset = BufferRegionOffset(state, resolved.info) + (UINT)member_args[0].GetValue(state);
		UINT region_size = (UINT)member_args[1].GetValue(state);

		uint32_t region_hash = GetRegionHash(state->mHackerContext, static_cast<ID3D11Buffer*>(resolved.info.resource),
				region_offset, region_size, custom_resource);

		//LogOverlay(LOG_INFO, "^- hash=%08lx offset=%d (arg0=%d) size=%d (arg1=%d)\n", region_hash, region_offset, (UINT)member_args[0].GetValue(), region_size, (UINT)member_args[1].GetValue());

		return region_hash ? EncodeFloat30(HashUnsigned32(region_hash)) : ResourcePropertyResult::UNKNOWN;
	}, custom_resource);
}

float ResourceCopyTarget::GetResourceConstant(CommandListState* state, bool as_float)
{
	if (type != ResourceCopyTargetType::CONSTANT_BUFFER || !dx12_shim || state->mOrigContext1 != dx12_shim->shim_context)
		return ResourcePropertyResult::UNKNOWN;

	Dx12ShaderStage stage;
	if (!Dx12ShaderStageFromType(shader_type, &stage))
		return ResourcePropertyResult::UNKNOWN;

	const float offset = member_args[0].GetValue(state);
	if (!(offset >= 0.0f && offset < 4294967296.0f))
		return ResourcePropertyResult::UNKNOWN;

	UINT bits;
	if (!dx12_shim->shim_context->ReadGameConstant(stage, ResolveSlot(state), (UINT)offset, &bits, sizeof(bits)))
		return ResourcePropertyResult::UNKNOWN;
	return as_float ? BitCastToFloat(bits) : (float)bits;
}

float ResourceCopyTarget::GetResourceSpatialHash(CommandListState* state)
{
	if (type == ResourceCopyTargetType::CONSTANT_BUFFER && dx12_shim && state->mOrigContext1 == dx12_shim->shim_context &&
	    Dx12InDrawScope() && !VkInDrawScope()) {
		Dx12ShaderStage stage;
		const UINT slot = ResolveSlot(state);
		if (!Dx12ShaderStageFromType(shader_type, &stage) || slot >= SHIM_CBV_SLOTS)
			return ResourcePropertyResult::UNKNOWN;
		auto *context = dx12_shim->shim_context;
		auto *buffer = context->mState->stages[stage].cbs[slot];
		if (!buffer || ShimResourceOf(buffer)->foreign) {
			UINT offsets[3];
			float position[3];
			for (UINT i = 0; i < 3; i++) {
				const float index = member_args[i].GetValue(state);
				if (!(index >= 0 && index < 1073741824.f))
					return ResourcePropertyResult::UNKNOWN;
				offsets[i] = UINT(index);
			}
			if (offsets[1] == offsets[0] + 1 && offsets[2] == offsets[0] + 2) {
				if (!context->ReadGameConstant(stage, slot, offsets[0] * 4, position, sizeof(position)))
					return ResourcePropertyResult::UNKNOWN;
			} else {
				for (UINT i = 0; i < 3; i++)
					if (!context->ReadGameConstant(stage, slot, offsets[i] * 4, &position[i], sizeof(float)))
						return ResourcePropertyResult::UNKNOWN;
			}
			const auto hash = PackCellCoords(position[0], position[1], position[2], member_args[3].GetValue(state));
			return hash ? BitCastToFloat(hash) : ResourcePropertyResult::UNKNOWN;
		}
	}
	CustomResource *custom_resource;
	if (!TryResolvePropertyMetadata(state, &custom_resource))
		return ResourcePropertyResult::RESOURCE_NOT_FOUND;

	return ResourceProperty(state, [&](ResolvedResource &resolved) {
		if (!resolved.Description().is_buffer())
			return ResourcePropertyResult::NOT_A_BUFFER;

		UINT region_offset = BufferRegionOffset(state, resolved.info);
		// The cell coordinates below are in floats, not bytes,
		// so a constant buffer's byte offset has to come down to the same unit:
		if (type == ResourceCopyTargetType::CONSTANT_BUFFER)
			region_offset /= 4;

		UINT offset_x = region_offset + (UINT)member_args[0].GetValue(state);
		UINT offset_y = region_offset + (UINT)member_args[1].GetValue(state);
		UINT offset_z = region_offset + (UINT)member_args[2].GetValue(state);
		float cell_size = member_args[3].GetValue(state);

		uint32_t spatial_hash = GetSpatialHash(state->mHackerContext, static_cast<ID3D11Buffer*>(resolved.info.resource),
				offset_x, offset_y, offset_z, cell_size, custom_resource);

		//LogOverlay(LOG_INFO, "GetResourceSpatialHash hash=%08lx x=%.3f y=%.3f z=%.3f\n", spatial_hash, member_args[0].GetValue(), member_args[1].GetValue(), member_args[2].GetValue());

		return spatial_hash ? BitCastToFloat(spatial_hash) : ResourcePropertyResult::UNKNOWN;
	}, custom_resource);
}

float ResourceCopyTarget::GetPoolElementLastFrame(CommandListState* state)
{
	if (!custom_resource_pool)
		return 0.0f;

	float id = member_args[0].GetValue(state);

	CustomResourcePool* pool = custom_resource_pool->ResolvePool();

	return (float)pool->GetLastUpdateFrame(id, false);
}

#pragma endregion ResourceCopyTarget


#pragma region CompatibleResourceCreation

static bool IsConversionToStructuredBufferRequired(ID3D11View *view, UINT stride,
		UINT offset, DXGI_FORMAT format, D3D11_BIND_FLAG bind_flags)
{
	// If we are copying a vertex buffer into a shader resource we need to
	// convert it into a structured buffer, which requires a flag set when
	// creating the new resource as well as changes in the view.
	//
	// This function tries to detect this situation without explicitly
	// checking that the source was a vertex buffer - that way, similar
	// situations should work as well, such as when using an intermediate
	// resource.

	// If we are copying from a resource that had a view we will use it's
	// description to work out what we need to do (or we will, once I write
	// that code)
	if (view)
		return false;

	// If we know the format there's no need to be structured
	if (format != DXGI_FORMAT_UNKNOWN)
		return false;

	// We need to know the stride to be structured:
	if (stride == 0)
		return false;

	// Structured buffers only make sense for certain views:
	return !!(bind_flags & (D3D11_BIND_SHADER_RESOURCE |
			D3D11_BIND_RENDER_TARGET |
			D3D11_BIND_DEPTH_STENCIL |
			D3D11_BIND_UNORDERED_ACCESS));
}

static ID3D11Buffer *RecreateCompatibleBuffer(
		wstring *ini_line,
		ResourceCopyTarget *src, // May be NULL
		ResourceCopyTarget *dst, // May be NULL
		ID3D11Buffer *src_resource,
		ID3D11Buffer *dst_resource,
		ResourcePool *resource_pool,
		ID3D11View *src_view,
		D3D11_BIND_FLAG bind_flags,
		D3D11_RESOURCE_MISC_FLAG misc_flags,
		CommandListState *state,
		UINT stride,
		UINT offset,
		DXGI_FORMAT format,
		UINT *buf_src_size,
		UINT *buf_dst_size)
{
	D3D11_BUFFER_DESC new_desc;
	ID3D11Buffer *buffer = NULL;

	// Preserve an explicitly requested copy size before the compatibility
	// logic below adjusts the destination size. Zero means use the default size.
	UINT dst_size = *buf_dst_size;

	src_resource->GetDesc(&new_desc);
	new_desc.BindFlags = bind_flags;
	// We reuse the misc flags from the source, which has worked fairly
	// well for the most part with maybe one or two exceptions. We can
	// always clear incompatible flags and allow an override if necessary:
	new_desc.MiscFlags = new_desc.MiscFlags | misc_flags;

	// Raw view misc flag can only be used with SRVs or UAVs
	if (!(new_desc.BindFlags & (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS)))
		new_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;

	if (dst && dst->type == ResourceCopyTargetType::CPU) {
		new_desc.Usage = D3D11_USAGE_STAGING;
		new_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	} else {
		new_desc.Usage = D3D11_USAGE_DEFAULT;
		new_desc.CPUAccessFlags = 0;
	}

	bool src_is_cb = src && src->type == ResourceCopyTargetType::CONSTANT_BUFFER;

	// SetConstantBuffers1 can expose a subrange of a larger backing buffer.
	// Use the visible range as the default destination size, but retain the
	// backing buffer's full size in buf_src_size for source-bound calculations.
	// An explicit copy size is preserved separately in dst_size.
	if (src_is_cb && *buf_src_size) {
		*buf_dst_size = *buf_src_size;
		*buf_src_size = new_desc.ByteWidth;
		new_desc.ByteWidth = *buf_dst_size;
	}

	// Constant-buffer handling above may reduce new_desc.ByteWidth to the
	// currently bound range, while buf_src_size retains the backing-buffer size.
	UINT max_dst_size = new_desc.ByteWidth;
	if (src_is_cb && *buf_src_size)
		max_dst_size = max(max_dst_size, *buf_src_size);

	if (dst_size > 0) {
		// Preserve the requested copy length up to the available buffer extent.
		// Do not truncate it to the visible constant-buffer range.
		dst_size = min(dst_size, max_dst_size);
	} else {
		dst_size = new_desc.ByteWidth;
	}

	if (bind_flags & D3D11_BIND_CONSTANT_BUFFER)
	{
		// Constant buffers have additional limitations. The size must
		// be a multiple of 16, so round up if necessary, and it cannot
		// be larger than 4096 x 4 component x 4 byte constants.
		dst_size = (dst_size + 15) & ~0xf;
		dst_size = min(dst_size, D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16);

		// Constant buffers cannot be structured, so clear that flag
		// and the stride that came with it. D3D11 ignores a stride
		// without the flag, but GetResourceStride() (`->stride`) and
		// FillInMissingInfo() both read it back out of the buffer
		// description, and would report the source's element size for	
		// a buffer that is no longer made of elements:
		new_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		new_desc.StructureByteStride = 0;
	}
	else if (src_is_cb)
	{
		// Optimize away the checks below.
	}
	else if (IsConversionToStructuredBufferRequired(src_view, stride, offset, format, bind_flags))
	{
		new_desc.MiscFlags |= D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		new_desc.StructureByteStride = stride;

		// A structured buffer needs to be a multiple of it's stride,
		// which may not be the case if we're converting a buffer to
		// one. Round it down:
		dst_size = dst_size / stride * stride;
	}
	else if (offset)
	{
		// No source view but we do have an offset - use the region
		// copy to knock out the offset. We can probably assume the
		// original resource met all the size and alignment
		// constraints, so we shouldn't need to resize it.
		if (src_view)
			offset = 0;
	}

	// If the size of the new resource doesn't match the old or
	// there is an offset we will have to perform a region copy
	// instead of a regular copy. A Region() size larger than the source
	// was clamped into dst_size, so the region copy size must be updated
	// too, or it would be larger than the new resource:
	if (offset || dst_size != new_desc.ByteWidth || *buf_dst_size)
	{
		// It might be temping to take the offset into account
		// here and make the buffer only as large as it need to
		// be, but it's possible that the source offset might
		// change much more often than the source buffer (just
		// a guess), which could potentially lead us to
		// constantly recreating the destination buffer.
		*buf_dst_size = dst_size;
		new_desc.ByteWidth = dst_size;
	}

	if (dst && dst->type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
		CustomResource* dst_custom_resource = dst->GetCustomResource(state, true);
		dst_custom_resource->OverrideBufferDesc(&new_desc);
	}

	return GetResourceFromPool<ID3D11Buffer, D3D11_BUFFER_DESC, &ID3D11Device::CreateBuffer>
		(ini_line, src_resource, dst_resource, resource_pool, state, &new_desc);
}

DXGI_FORMAT MakeTypeless(DXGI_FORMAT fmt)
{
	switch(fmt)
	{
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_UINT:
		case DXGI_FORMAT_R32G32B32A32_SINT:
			return DXGI_FORMAT_R32G32B32A32_TYPELESS;

		case DXGI_FORMAT_R32G32B32_FLOAT:
		case DXGI_FORMAT_R32G32B32_UINT:
		case DXGI_FORMAT_R32G32B32_SINT:
			return DXGI_FORMAT_R32G32B32_TYPELESS;

		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_UNORM:
		case DXGI_FORMAT_R16G16B16A16_UINT:
		case DXGI_FORMAT_R16G16B16A16_SNORM:
		case DXGI_FORMAT_R16G16B16A16_SINT:
			return DXGI_FORMAT_R16G16B16A16_TYPELESS;

		case DXGI_FORMAT_R32G32_FLOAT:
		case DXGI_FORMAT_R32G32_UINT:
		case DXGI_FORMAT_R32G32_SINT:
			return DXGI_FORMAT_R32G32_TYPELESS;

		case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
		case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
			return DXGI_FORMAT_R32G8X24_TYPELESS;

		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R10G10B10A2_UINT:
			return DXGI_FORMAT_R10G10B10A2_TYPELESS;

		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_UINT:
		case DXGI_FORMAT_R8G8B8A8_SNORM:
		case DXGI_FORMAT_R8G8B8A8_SINT:
			return DXGI_FORMAT_R8G8B8A8_TYPELESS;

		case DXGI_FORMAT_R16G16_FLOAT:
		case DXGI_FORMAT_R16G16_UNORM:
		case DXGI_FORMAT_R16G16_UINT:
		case DXGI_FORMAT_R16G16_SNORM:
		case DXGI_FORMAT_R16G16_SINT:
			return DXGI_FORMAT_R16G16_TYPELESS;

		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R32_UINT:
		case DXGI_FORMAT_R32_SINT:
			return DXGI_FORMAT_R32_TYPELESS;

		case DXGI_FORMAT_D24_UNORM_S8_UINT:
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
			return DXGI_FORMAT_R24G8_TYPELESS;

		case DXGI_FORMAT_R8G8_UNORM:
		case DXGI_FORMAT_R8G8_UINT:
		case DXGI_FORMAT_R8G8_SNORM:
		case DXGI_FORMAT_R8G8_SINT:
			return DXGI_FORMAT_R8G8_TYPELESS;

		case DXGI_FORMAT_R16_FLOAT:
		case DXGI_FORMAT_D16_UNORM:
		case DXGI_FORMAT_R16_UNORM:
		case DXGI_FORMAT_R16_UINT:
		case DXGI_FORMAT_R16_SNORM:
		case DXGI_FORMAT_R16_SINT:
			return DXGI_FORMAT_R16_TYPELESS;

		case DXGI_FORMAT_R8_UNORM:
		case DXGI_FORMAT_R8_UINT:
		case DXGI_FORMAT_R8_SNORM:
		case DXGI_FORMAT_R8_SINT:
			return DXGI_FORMAT_R8_TYPELESS;

		case DXGI_FORMAT_BC1_UNORM:
		case DXGI_FORMAT_BC1_UNORM_SRGB:
			return DXGI_FORMAT_BC1_TYPELESS;

		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC2_UNORM_SRGB:
			return DXGI_FORMAT_BC2_TYPELESS;

		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC3_UNORM_SRGB:
			return DXGI_FORMAT_BC3_TYPELESS;

		case DXGI_FORMAT_BC4_UNORM:
		case DXGI_FORMAT_BC4_SNORM:
			return DXGI_FORMAT_BC4_TYPELESS;

		case DXGI_FORMAT_BC5_UNORM:
		case DXGI_FORMAT_BC5_SNORM:
			return DXGI_FORMAT_BC5_TYPELESS;

		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			return DXGI_FORMAT_B8G8R8A8_TYPELESS;

		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
			return DXGI_FORMAT_B8G8R8X8_TYPELESS;

		case DXGI_FORMAT_BC6H_UF16:
		case DXGI_FORMAT_BC6H_SF16:
			return DXGI_FORMAT_BC6H_TYPELESS;

		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_BC7_UNORM_SRGB:
			return DXGI_FORMAT_BC7_TYPELESS;

		case DXGI_FORMAT_R11G11B10_FLOAT:
		default:
			return fmt;
	}
}

static DXGI_FORMAT MakeDSVFormat(DXGI_FORMAT fmt)
{
	switch(fmt)
	{
		case DXGI_FORMAT_R32G8X24_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
		case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
			return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;

		case DXGI_FORMAT_R32_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:
			return DXGI_FORMAT_D32_FLOAT;

		case DXGI_FORMAT_R24G8_TYPELESS:
		case DXGI_FORMAT_D24_UNORM_S8_UINT:
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
			return DXGI_FORMAT_D24_UNORM_S8_UINT;

		case DXGI_FORMAT_R16_TYPELESS:
		case DXGI_FORMAT_D16_UNORM:
		case DXGI_FORMAT_R16_UNORM:
			return DXGI_FORMAT_D16_UNORM;

		default:
			return EnsureNotTypeless(fmt);
	}
}

static DXGI_FORMAT MakeNonDSVFormat(DXGI_FORMAT fmt)
{
	// TODO: Add a keyword to return the stencil side of a combined
	// depth/stencil resource instead of the depth side
	switch(fmt)
	{
		case DXGI_FORMAT_R32G8X24_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
		case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
			return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;

		case DXGI_FORMAT_R32_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:
			return DXGI_FORMAT_R32_FLOAT;

		case DXGI_FORMAT_R24G8_TYPELESS:
		case DXGI_FORMAT_D24_UNORM_S8_UINT:
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
			return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;

		case DXGI_FORMAT_R16_TYPELESS:
		case DXGI_FORMAT_D16_UNORM:
		case DXGI_FORMAT_R16_UNORM:
			return DXGI_FORMAT_R16_UNORM;

		default:
			return EnsureNotTypeless(fmt);
	}
}

// MSAA resolving only makes sense for Texture2D types, and the SampleDesc
// entry only exists in those. Use template specialisation so we don't have to
// duplicate the entire RecreateCompatibleTexture() routine for such a small
// difference.
template <typename DescType>
static void Texture2DDescResolveMSAA(DescType *desc) {}
template <>
static void Texture2DDescResolveMSAA(D3D11_TEXTURE2D_DESC *desc)
{
	desc->SampleDesc.Count = 1;
	desc->SampleDesc.Quality = 0;
}

template <typename ResourceType,
	 typename DescType,
	HRESULT (__stdcall ID3D11Device::*CreateTexture)(THIS_
	      const DescType *pDesc,
	      const D3D11_SUBRESOURCE_DATA *pInitialData,
	      ResourceType **ppTexture)
	>
static ResourceType* RecreateCompatibleTexture(
		wstring *ini_line,
		ResourceCopyTarget *dst, // May be NULL
		ResourceType *src_resource,
		ResourceType *dst_resource,
		ResourcePool *resource_pool,
		D3D11_BIND_FLAG bind_flags,
		CommandListState *state,
		ResourceCopyOptions options)
{
	DescType new_desc;

	src_resource->GetDesc(&new_desc);
	new_desc.BindFlags = bind_flags;

	if (dst && dst->type == ResourceCopyTargetType::CPU) {
		new_desc.Usage = D3D11_USAGE_STAGING;
		new_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	} else {
		new_desc.Usage = D3D11_USAGE_DEFAULT;
		new_desc.CPUAccessFlags = 0;
	}

	// New strategy - we make the new resources typeless whenever possible
	// and will fill the type back in in the view instead. This gives us
	// more flexibility with depth/stencil formats which need different
	// types depending on where they are bound in the pipeline. This also
	// helps with certain MSAA resources that may not be possible to create
	// if we change the type to a R*X* format.
	new_desc.Format = MakeTypeless(new_desc.Format);

	// TODO: reverse_blit might need to imply resolve_msaa:
	if (options & ResourceCopyOptions::RESOLVE_MSAA)
		Texture2DDescResolveMSAA(&new_desc);

	// XXX: Any changes needed in new_desc.MiscFlags?
	//
	// D3D11_RESOURCE_MISC_GENERATE_MIPS requires specific bind flags (both
	// shader resource AND render target must be set) and might prevent us
	// from creating the resource otherwise. Since we don't need to
	// generate mip-maps just clear it out:
	new_desc.MiscFlags &= ~D3D11_RESOURCE_MISC_GENERATE_MIPS;

	if (dst && dst->type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
		CustomResource* dst_custom_resource = dst->GetCustomResource(state);
		dst_custom_resource->OverrideTexDesc(&new_desc);
	}

	return GetResourceFromPool<ResourceType, DescType, CreateTexture>
		(ini_line, src_resource, dst_resource, resource_pool, state, &new_desc);
}

static void RecreateCompatibleResource(
		wstring *ini_line,
		ResourceCopyTarget *src, // May be NULL
		ResourceCopyTarget *dst, // May be NULL
		ID3D11Resource *src_resource,
		ID3D11Resource **dst_resource,
		ResourcePool *resource_pool,
		ID3D11View *src_view,
		ID3D11View **dst_view,
		CommandListState *state,
		ResourceCopyOptions options,
		UINT stride,
		UINT offset,
		DXGI_FORMAT format,
		UINT *buf_src_size,
		UINT *buf_dst_size)
{
	D3D11_RESOURCE_DIMENSION src_dimension;
	D3D11_BIND_FLAG bind_flags = (D3D11_BIND_FLAG)0;
	D3D11_RESOURCE_MISC_FLAG misc_flags = (D3D11_RESOURCE_MISC_FLAG)0;
	ID3D11Resource *res = NULL;
	bool restore_create_mode = false;

	if (dst)
		bind_flags = dst->BindFlags(state, &misc_flags);

	LockResourceCreationMode();

	src_resource->GetType(&src_dimension);
	switch (src_dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			res = RecreateCompatibleBuffer(ini_line, src, dst, (ID3D11Buffer*)src_resource, (ID3D11Buffer*)*dst_resource,
				resource_pool, src_view, bind_flags, misc_flags, state, stride, offset, format, buf_src_size, buf_dst_size);
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			res = RecreateCompatibleTexture<ID3D11Texture1D, D3D11_TEXTURE1D_DESC, &ID3D11Device::CreateTexture1D>
				(ini_line, dst, (ID3D11Texture1D*)src_resource, (ID3D11Texture1D*)*dst_resource, resource_pool,
				 bind_flags, state, options);
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			res = RecreateCompatibleTexture<ID3D11Texture2D, D3D11_TEXTURE2D_DESC, &ID3D11Device::CreateTexture2D>
				(ini_line, dst, (ID3D11Texture2D*)src_resource, (ID3D11Texture2D*)*dst_resource, resource_pool,
				 bind_flags, state,options);
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			res = RecreateCompatibleTexture<ID3D11Texture3D, D3D11_TEXTURE3D_DESC, &ID3D11Device::CreateTexture3D>
				(ini_line, dst, (ID3D11Texture3D*)src_resource, (ID3D11Texture3D*)*dst_resource, resource_pool,
				 bind_flags, state, options);
			break;
	}

	UnlockResourceCreationMode();

	if (res) {
		if (*dst_resource)
			(*dst_resource)->Release();
		if (dst_view && *dst_view)
			(*dst_view)->Release();

		*dst_resource = res;
		if (dst_view)
			*dst_view = NULL;
	}
}

template <typename DescType>
static void FillOutBufferDescCommon(DescType *desc, UINT stride,
		UINT offset, DXGI_FORMAT format, UINT buf_src_size)
{
	// The documentation on the buffer part of the description is
	// misleading.
	//
	// There are two unions with two possible parameters each which
	// are documented in MSDN, but DX11 never uses ElementWidth
	// (which is determined by either the format, or buffer's
	// StructureByteStride), only NumElements.
	//
	// My reading of FirstElement/ElementOffset sound like they are
	// the same thing, but one is in bytes and the other is in
	// elements - only the names seem backwards compared to the
	// description in the documentation. Research suggests DX11
	// only uses multiples of the element size (since it's a union,
	// it shouldn't matter which name we use).
	//
	// XXX: At the moment we are relying on the region copy to have
	// knocked out the offset for us. We could alternatively do it
	// here (and the below should work), but we would need to
	// create a new view every time the offset changes.
	//
	// Possible TODO: Handle vertex/index buffers with "first vertex/index"
	// here? These can now be accessed via command list expression and
	// passed through ini params, so a fix can handle them that way, and
	// any change here would need careful consideration as to backwards
	// compatibility.
	if (stride) {
		// For typed buffer views, the view element size is determined by the
		// DXGI format, not by the buffer's original vertex/structure stride.
		// NumElements must therefore be computed using the format size whenever
		// a typed format is specified.
		//
		// Example:
		//   format = R32_FLOAT
		//   buffer stride = 12
		//   buffer size = 1200
		//
		// The view exposes 1200 / 4 = 300 elements, since each view element is
		// one 32-bit float.
		if (format != (DXGI_FORMAT)-1 && format != DXGI_FORMAT_UNKNOWN) {
			stride = dxgi_format_size(format);
		}
		desc->FirstElement = offset / stride;
		desc->NumElements = (buf_src_size - offset) / stride;
	} else {
		desc->FirstElement = 0;
		desc->NumElements = 1;
	}
}

static bool requires_raw_view(ID3D11Buffer *buf, DXGI_FORMAT format)
{
	D3D11_BUFFER_DESC buf_desc;

	buf->GetDesc(&buf_desc);
	if (!(buf_desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS))
		return false;

	// The buffer allows raw views, but that doesn't forbid other access.
	// However, other non-structured access (structured cannot have the
	// above flag) requires us to know the data format, so if we don't know
	// the data type than raw access is the only remaining option:
	switch (format) {
		case DXGI_FORMAT_UNKNOWN:
		case DXGI_FORMAT_R32_TYPELESS:
			return true;
	}

	return false;
}

#pragma region FillOutDesc

static D3D11_SHADER_RESOURCE_VIEW_DESC* FillOutBufferDesc(ID3D11Buffer *buf,
		D3D11_SHADER_RESOURCE_VIEW_DESC *desc, UINT stride,
		UINT offset, UINT buf_src_size, ResourceCopyOptions options)
{
	if (options & ResourceCopyOptions::RAW_VIEW || requires_raw_view(buf, desc->Format)) {
               desc->ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
               desc->BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
	       // Although not specified in MSDN, raw views in SRVs appear to
	       // require the R32_TYPELESS format (MSDN does specify this
	       // requirement for raw UAVs) and fail if any other format is
	       // specified. The only curiosity here is that they are described
	       // as being accessible in 1-4 channels, seeming to imply that
	       // formats like R32G32B32A32_TYPELESS should also work, but they
	       // don't:
	       desc->Format = DXGI_FORMAT_R32_TYPELESS;
	       stride = 4;
	       FillOutBufferDescCommon<D3D11_BUFFEREX_SRV>(&desc->BufferEx, stride, offset, desc->Format, buf_src_size);
	} else {
		desc->ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		FillOutBufferDescCommon<D3D11_BUFFER_SRV>(&desc->Buffer, stride, offset, desc->Format, buf_src_size);
	}
	return desc;
}
static D3D11_RENDER_TARGET_VIEW_DESC* FillOutBufferDesc(ID3D11Buffer *buf,
		D3D11_RENDER_TARGET_VIEW_DESC *desc, UINT stride,
		UINT offset, UINT buf_src_size, ResourceCopyOptions options)
{
	desc->ViewDimension = D3D11_RTV_DIMENSION_BUFFER;

	FillOutBufferDescCommon<D3D11_BUFFER_RTV>(&desc->Buffer, stride, offset, desc->Format, buf_src_size);
	return desc;
}
static D3D11_UNORDERED_ACCESS_VIEW_DESC* FillOutBufferDesc(ID3D11Buffer *buf,
		D3D11_UNORDERED_ACCESS_VIEW_DESC *desc, UINT stride,
		UINT offset, UINT buf_src_size, ResourceCopyOptions options)
{
	desc->ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	desc->Buffer.Flags = 0;

	if (options & ResourceCopyOptions::RAW_VIEW || requires_raw_view(buf, desc->Format)) {
		desc->Buffer.Flags |= D3D11_BUFFER_UAV_FLAG_RAW;
		desc->Format = DXGI_FORMAT_R32_TYPELESS;
		stride = 4;
	}
	// TODO Support buffer UAV flags for append and counter buffers.

	FillOutBufferDescCommon<D3D11_BUFFER_UAV>(&desc->Buffer, stride, offset, desc->Format, buf_src_size);
	return desc;
}
static D3D11_DEPTH_STENCIL_VIEW_DESC* FillOutBufferDesc(ID3D11Buffer *buf,
		D3D11_DEPTH_STENCIL_VIEW_DESC *desc, UINT stride,
		UINT offset, UINT buf_src_size, ResourceCopyOptions options)
{
	// Depth views don't support buffers:
	return NULL;
}


// This is a hell of a lot of duplicated code, mostly thanks to DX using
// different names for the same thing in a slightly different type, and pretty
// much all this is only needed for depth/stencil format conversions. It would
// be nice to refactor this somehow. TODO: For now we are creating a view of
// the entire resource, but it would make sense to use information from the
// source view if available instead.
static D3D11_SHADER_RESOURCE_VIEW_DESC* FillOutTex1DDesc(
		D3D11_SHADER_RESOURCE_VIEW_DESC *view_desc,
		D3D11_TEXTURE1D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	if (resource_desc->ArraySize == 1) {
		view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1D;
		view_desc->Texture1D.MostDetailedMip = 0;
		view_desc->Texture1D.MipLevels = -1;
	} else {
		view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1DARRAY;
		view_desc->Texture1DArray.MostDetailedMip = 0;
		view_desc->Texture1DArray.MipLevels = -1;
		view_desc->Texture1DArray.FirstArraySlice = 0;
		view_desc->Texture1DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}
static D3D11_RENDER_TARGET_VIEW_DESC* FillOutTex1DDesc(
		D3D11_RENDER_TARGET_VIEW_DESC *view_desc,
		D3D11_TEXTURE1D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	if (resource_desc->ArraySize == 1) {
		view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1D;
		view_desc->Texture1D.MipSlice = 0;
	} else {
		view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1DARRAY;
		view_desc->Texture1DArray.MipSlice = 0;
		view_desc->Texture1DArray.FirstArraySlice = 0;
		view_desc->Texture1DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}
static D3D11_DEPTH_STENCIL_VIEW_DESC* FillOutTex1DDesc(
		D3D11_DEPTH_STENCIL_VIEW_DESC *view_desc,
		D3D11_TEXTURE1D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeDSVFormat(format);

	if (resource_desc->ArraySize == 1) {
		view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1D;
		view_desc->Texture1D.MipSlice = 0;
	} else {
		view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE1DARRAY;
		view_desc->Texture1DArray.MipSlice = 0;
		view_desc->Texture1DArray.FirstArraySlice = 0;
		view_desc->Texture1DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}
static D3D11_UNORDERED_ACCESS_VIEW_DESC* FillOutTex1DDesc(
		D3D11_UNORDERED_ACCESS_VIEW_DESC *view_desc,
		D3D11_TEXTURE1D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	if (resource_desc->ArraySize == 1) {
		view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1D;
		view_desc->Texture1D.MipSlice = 0;
	} else {
		view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1DARRAY;
		view_desc->Texture1DArray.MipSlice = 0;
		view_desc->Texture1DArray.FirstArraySlice = 0;
		view_desc->Texture1DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}
static D3D11_SHADER_RESOURCE_VIEW_DESC* FillOutTex2DDesc(
		D3D11_SHADER_RESOURCE_VIEW_DESC *view_desc,
		D3D11_TEXTURE2D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	if (resource_desc->MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE) {
		if (resource_desc->ArraySize == 6) {
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
			view_desc->TextureCube.MostDetailedMip = 0;
			view_desc->TextureCube.MipLevels = -1;
		} else {
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY;
			view_desc->TextureCubeArray.MostDetailedMip = 0;
			view_desc->TextureCubeArray.MipLevels = -1;
			view_desc->TextureCubeArray.First2DArrayFace = 0; // FIXME: Get from original view
			view_desc->TextureCubeArray.NumCubes = resource_desc->ArraySize / 6;
		}
	} else if (resource_desc->SampleDesc.Count == 1) {
		if (resource_desc->ArraySize == 1) {
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			view_desc->Texture2D.MostDetailedMip = 0;
			view_desc->Texture2D.MipLevels = -1;
		} else {
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			view_desc->Texture2DArray.MostDetailedMip = 0;
			view_desc->Texture2DArray.MipLevels = -1;
			view_desc->Texture2DArray.FirstArraySlice = 0;
			view_desc->Texture2DArray.ArraySize = resource_desc->ArraySize;
		}
	} else {
		if (resource_desc->ArraySize == 1) {
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
		} else {
			view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY;
			view_desc->Texture2DMSArray.FirstArraySlice = 0;
			view_desc->Texture2DMSArray.ArraySize = resource_desc->ArraySize;
		}
	}

	return view_desc;
}
static D3D11_RENDER_TARGET_VIEW_DESC* FillOutTex2DDesc(
		D3D11_RENDER_TARGET_VIEW_DESC *view_desc,
		D3D11_TEXTURE2D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	if (resource_desc->SampleDesc.Count == 1) {
		if (resource_desc->ArraySize == 1) {
			view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			view_desc->Texture2D.MipSlice = 0;
		} else {
			view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
			view_desc->Texture2DArray.MipSlice = 0;
			view_desc->Texture2DArray.FirstArraySlice = 0;
			view_desc->Texture2DArray.ArraySize = resource_desc->ArraySize;
		}
	} else {
		if (resource_desc->ArraySize == 1) {
			view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS;
		} else {
			view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY;
			view_desc->Texture2DMSArray.FirstArraySlice = 0;
			view_desc->Texture2DMSArray.ArraySize = resource_desc->ArraySize;
		}
	}

	return view_desc;
}
static D3D11_DEPTH_STENCIL_VIEW_DESC* FillOutTex2DDesc(
		D3D11_DEPTH_STENCIL_VIEW_DESC *view_desc,
		D3D11_TEXTURE2D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeDSVFormat(format);
	view_desc->Flags = 0; // TODO: Fill in from old view, and add keyword to override

	if (resource_desc->SampleDesc.Count == 1) {
		if (resource_desc->ArraySize == 1) {
			view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
			view_desc->Texture2D.MipSlice = 0;
		} else {
			view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
			view_desc->Texture2DArray.MipSlice = 0;
			view_desc->Texture2DArray.FirstArraySlice = 0;
			view_desc->Texture2DArray.ArraySize = resource_desc->ArraySize;
		}
	} else {
		if (resource_desc->ArraySize == 1) {
			view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
		} else {
			view_desc->ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
			view_desc->Texture2DMSArray.FirstArraySlice = 0;
			view_desc->Texture2DMSArray.ArraySize = resource_desc->ArraySize;
		}
	}

	return view_desc;
}
static D3D11_UNORDERED_ACCESS_VIEW_DESC* FillOutTex2DDesc(
		D3D11_UNORDERED_ACCESS_VIEW_DESC *view_desc,
		D3D11_TEXTURE2D_DESC *resource_desc, DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	if (resource_desc->ArraySize == 1) {
		view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		view_desc->Texture2D.MipSlice = 0;
	} else {
		view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		view_desc->Texture2DArray.MipSlice = 0;
		view_desc->Texture2DArray.FirstArraySlice = 0;
		view_desc->Texture2DArray.ArraySize = resource_desc->ArraySize;
	}

	return view_desc;
}
static D3D11_SHADER_RESOURCE_VIEW_DESC* FillOutTex3DDesc(
		D3D11_SHADER_RESOURCE_VIEW_DESC *view_desc,
		DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	view_desc->ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
	view_desc->Texture3D.MostDetailedMip = 0;
	view_desc->Texture3D.MipLevels = -1;

	return view_desc;
}
static D3D11_RENDER_TARGET_VIEW_DESC* FillOutTex3DDesc(
		D3D11_RENDER_TARGET_VIEW_DESC *view_desc,
		DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	view_desc->ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
	view_desc->Texture3D.MipSlice = 0;
	view_desc->Texture3D.FirstWSlice = 0;
	view_desc->Texture3D.WSize = -1;

	return view_desc;
}
static D3D11_DEPTH_STENCIL_VIEW_DESC* FillOutTex3DDesc(
		D3D11_DEPTH_STENCIL_VIEW_DESC *view_desc,
		DXGI_FORMAT format)
{
	// DSV cannot be a Texture3D

	return NULL;
}
static D3D11_UNORDERED_ACCESS_VIEW_DESC* FillOutTex3DDesc(
		D3D11_UNORDERED_ACCESS_VIEW_DESC *view_desc,
		DXGI_FORMAT format)
{
	view_desc->Format = MakeNonDSVFormat(format);

	view_desc->ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
	view_desc->Texture3D.MipSlice = 0;
	view_desc->Texture3D.FirstWSlice = 0;
	view_desc->Texture3D.WSize = -1;

	return view_desc;
}

#pragma endregion FillOutDesc


template <typename ViewType,
	 typename DescType,
	 HRESULT (__stdcall ID3D11Device::*CreateView)(THIS_
			 ID3D11Resource *pResource,
			 const DescType *pDesc,
			 ViewType **ppView)
	>
static ID3D11View* _CreateCompatibleView(ID3D11Resource *resource,
		CommandListState *state, const ResourceCopyInfo &info, ResourceCopyOptions options, HRESULT *create_hr = nullptr)
{
	D3D11_RESOURCE_DIMENSION dimension;
	ID3D11Buffer *buf;
	ID3D11Texture1D *tex1d;
	ID3D11Texture2D *tex2d;
	D3D11_TEXTURE1D_DESC tex1d_desc;
	D3D11_TEXTURE2D_DESC tex2d_desc;
	ViewType *view = NULL;
	DescType view_desc, *pDesc = NULL;
	HRESULT hr;

	resource->GetType(&dimension);
	switch(dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			// In the case of a buffer type resource we must specify the
			// description as DirectX doesn't have enough information from the
			// buffer alone to create a view.

			view_desc.Format = info.format;

			buf = (ID3D11Buffer*)resource;
			pDesc = FillOutBufferDesc(buf, &view_desc, info.stride, info.offset, info.size, options);

			// This should already handle things like:
			// - Copying a vertex buffer to a SRV or constant buffer
			// - Copying an index buffer to a SRV
			// - Copying structured buffers
			// - Copying regular buffers

			// TODO: Support UAV flags like append/consume and SRV BufferEx views
			break;

		// We now also fill out the view description for textures as
		// well. We used to create fully typed resources and leave this
		// up to DX, but there were some situations where that would
		// not work (depth buffers need different types depending on
		// where they are bound, some MSAA resources could not be
		// created), so we now create typeless resources and therefore
		// have to fill out the view description to set the type. We
		// could potentially do this for only the cases where we need
		// (i.e. depth buffer formats), but I want to do this for
		// everything because it's so damn overly complex that typos
		// are ensured so this way it will at least get more exposure
		// and I can find the bugs sooner:
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			tex1d = (ID3D11Texture1D*)resource;
			tex1d->GetDesc(&tex1d_desc);
			pDesc = FillOutTex1DDesc(&view_desc, &tex1d_desc, info.format);
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			tex2d = (ID3D11Texture2D*)resource;
			tex2d->GetDesc(&tex2d_desc);
			pDesc = FillOutTex2DDesc(&view_desc, &tex2d_desc, info.format);
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			pDesc = FillOutTex3DDesc(&view_desc, info.format);
			break;
	}

	{
		Profiling::Spike::Scope spike(Profiling::Spike::MOD_RESOURCE_ON_USE, L"creating a compatible view");
		hr = (state->mOrigDevice1->*CreateView)(resource, pDesc, &view);
	}
	if (create_hr)
		*create_hr = hr;
	if (FAILED(hr)) {
		LogInfo("Resource copy CreateCompatibleView failed: %x\n", hr);
		if (pDesc)
			LogViewDesc(pDesc);
		LogResourceDesc(resource);
		return NULL;
	}

	if (pDesc)
		LogDebugViewDesc(pDesc);

	return view;
}

static ID3D11View* CreateCompatibleView(ResourceCopyTarget *dst, ID3D11Resource *resource,
		CommandListState *state, const ResourceCopyInfo &info, ResourceCopyOptions options, HRESULT *create_hr = nullptr)
{
	switch (dst->type) {
		case ResourceCopyTargetType::SHADER_RESOURCE:
			return _CreateCompatibleView<ID3D11ShaderResourceView,
			       D3D11_SHADER_RESOURCE_VIEW_DESC,
			       &ID3D11Device::CreateShaderResourceView>
				       (resource, state, info, options, create_hr);
		case ResourceCopyTargetType::RENDER_TARGET:
			return _CreateCompatibleView<ID3D11RenderTargetView,
			       D3D11_RENDER_TARGET_VIEW_DESC,
			       &ID3D11Device::CreateRenderTargetView>
				       (resource, state, info, options, create_hr);
		case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
			return _CreateCompatibleView<ID3D11DepthStencilView,
			       D3D11_DEPTH_STENCIL_VIEW_DESC,
			       &ID3D11Device::CreateDepthStencilView>
				       (resource, state, info, options, create_hr);
		case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
			return _CreateCompatibleView<ID3D11UnorderedAccessView,
			       D3D11_UNORDERED_ACCESS_VIEW_DESC,
			       &ID3D11Device::CreateUnorderedAccessView>
				       (resource, state, info, options, create_hr);
		case ResourceCopyTargetType::THIS_RESOURCE:
			if (state->this_target)
				return CreateCompatibleView(state->this_target, resource, state, info, options, create_hr);
			break;
	}
	return NULL;
}

#pragma endregion CompatibleResourceCreation


#pragma region ResourceOperations

static void SetViewportFromResource(CommandListState *state, ID3D11Resource *resource)
{
	D3D11_RESOURCE_DIMENSION dimension;
	ID3D11Texture1D *tex1d;
	ID3D11Texture2D *tex2d;
	ID3D11Texture3D *tex3d;
	D3D11_TEXTURE1D_DESC tex1d_desc;
	D3D11_TEXTURE2D_DESC tex2d_desc;
	D3D11_TEXTURE3D_DESC tex3d_desc;
	D3D11_VIEWPORT viewport = {0, 0, 0, 0, D3D11_MIN_DEPTH, D3D11_MAX_DEPTH};

	// TODO: Could handle mip-maps from a view like the CD3D11_VIEWPORT
	// constructor, but we aren't using them elsewhere so don't care yet.
	resource->GetType(&dimension);
	switch(dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			// TODO: Width = NumElements
			return;
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			tex1d = (ID3D11Texture1D*)resource;
			tex1d->GetDesc(&tex1d_desc);
			viewport.Width = (float)tex1d_desc.Width;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			tex2d = (ID3D11Texture2D*)resource;
			tex2d->GetDesc(&tex2d_desc);
			viewport.Width = (float)tex2d_desc.Width;
			viewport.Height = (float)tex2d_desc.Height;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			tex3d = (ID3D11Texture3D*)resource;
			tex3d->GetDesc(&tex3d_desc);
			viewport.Width = (float)tex3d_desc.Width;
			viewport.Height = (float)tex3d_desc.Height;
	}

	state->mOrigContext1->RSSetViewports(1, &viewport);
}

ResourceStagingOperation::ResourceStagingOperation()
{
	dst.type = ResourceCopyTargetType::CPU;
	options = ResourceCopyOptions::COPY;
	staging = false;
	ini_line = L"  Beginning transfer to CPU...";
}

HRESULT ResourceStagingOperation::map(CommandListState *state, D3D11_MAPPED_SUBRESOURCE *mapping)
{
	if (!cached_resource)
		return E_FAIL;

	return state->mOrigContext1->Map(cached_resource, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, mapping);
}

void ResourceStagingOperation::unmap(CommandListState *state)
{
	if (cached_resource)
		state->mOrigContext1->Unmap(cached_resource, 0);
}

static void ResolveMSAA(ID3D11Resource *dst_resource, ID3D11Resource *src_resource, CommandListState *state)
{
	UINT item, level, index, support;
	D3D11_RESOURCE_DIMENSION dst_dimension;
	ID3D11Texture2D *src, *dst;
	D3D11_TEXTURE2D_DESC desc;
	DXGI_FORMAT fmt;
	HRESULT hr;

	dst_resource->GetType(&dst_dimension);
	if (dst_dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
		return;

	src = (ID3D11Texture2D*)src_resource;
	dst = (ID3D11Texture2D*)dst_resource;

	dst->GetDesc(&desc);
	fmt = EnsureNotTypeless(desc.Format);

	hr = state->mOrigDevice1->CheckFormatSupport( fmt, &support );
	if (FAILED(hr) || !(support & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE)) {
		// TODO: Implement a fallback using a SM5 shader to resolve it
		LogInfo("Resource copy cannot resolve MSAA format %d\n", fmt);
		return;
	}

	for (item = 0; item < desc.ArraySize; item++) {
		for (level = 0; level < desc.MipLevels; level++) {
			index = D3D11CalcSubresource(level, item, max(desc.MipLevels, 1));
			state->mOrigContext1->ResolveSubresource(dst, index, src, index, fmt);
		}
	}
}

static void PublishBufferCopy(ID3D11Resource *destination, ID3D11Resource *source, UINT offset, UINT count)
{
	CriticalSectionGuard(&G->mCriticalSection);
	auto *src = GetBufferHashInfo(source);
	if (src)
		src->hash_frame.store(G->frame_no.load(std::memory_order_relaxed), std::memory_order_relaxed);
	auto *dst = GetBufferHashInfo(destination, true);
	if (!dst)
		return;
	const UINT width = dst->buffer_desc.ByteWidth;
	if (src && src->cached_data && count && count <= width && offset <= src->cached_data_size && count <= src->cached_data_size - offset) {
		auto bytes = src->cached_data;
		size_t first = src->cached_data_offset + offset;
		dst->InitializeDataCache(count, first);
		dst->cached_data = std::move(bytes);
	} else {
		dst->ClearDataCache();
	}
}

static UINT SpecialCopyBufferRegion(ID3D11Resource *dst_resource, ID3D11Resource *src_resource,
		CommandListState *state, UINT *src_offset,
		UINT buf_src_size, UINT buf_dst_size)
{
	// The destination starts at zero even when the source is a window into a larger buffer.
	const UINT first = std::exchange(*src_offset, 0u);
	if (first >= buf_src_size)
		return 0;
	UINT copy_size = min(buf_dst_size, buf_src_size - first);

	// Only structured destinations require whole elements. A constant buffer's
	// inferred stride can be its full size even for a smaller copy.
	D3D11_BUFFER_DESC dst_desc;
	if (state->shim)
		dst_desc = static_cast<ShimBuffer*>(dst_resource)->mDesc;
	else
		static_cast<ID3D11Buffer*>(dst_resource)->GetDesc(&dst_desc);
	if ((dst_desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) && dst_desc.StructureByteStride)
		copy_size -= copy_size % dst_desc.StructureByteStride;
	if (!copy_size)
		return 0;

	if (state->shim) {
		ShimContext::CopyBuffer(static_cast<ShimBuffer*>(dst_resource), 0,
			static_cast<ShimBuffer*>(src_resource), first, copy_size);
	} else {
		const D3D11_BOX src_box = { first, 0, 0, first + copy_size, 1, 1 };
		state->mOrigContext1->CopySubresourceRegion(dst_resource, 0, 0, 0, 0, src_resource, 0, &src_box);
	}
	return copy_size;
}

static UINT get_resource_bind_flags(ID3D11Resource *resource)
{
	D3D11_RESOURCE_DIMENSION dimension;
	ID3D11Buffer *buf = NULL;
	ID3D11Texture1D *tex1d = NULL;
	ID3D11Texture2D *tex2d = NULL;
	ID3D11Texture3D *tex3d = NULL;
	D3D11_BUFFER_DESC buf_desc;
	D3D11_TEXTURE1D_DESC tex1d_desc;
	D3D11_TEXTURE2D_DESC tex2d_desc;
	D3D11_TEXTURE3D_DESC tex3d_desc;

	resource->GetType(&dimension);
	switch (dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			buf = (ID3D11Buffer*)resource;
			buf->GetDesc(&buf_desc);
			return buf_desc.BindFlags;
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			tex1d = (ID3D11Texture1D*)resource;
			tex1d->GetDesc(&tex1d_desc);
			return tex1d_desc.BindFlags;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			tex2d = (ID3D11Texture2D*)resource;
			tex2d->GetDesc(&tex2d_desc);
			return tex2d_desc.BindFlags;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			tex3d = (ID3D11Texture3D*)resource;
			tex3d->GetDesc(&tex3d_desc);
			return tex3d_desc.BindFlags;
	}
	return 0;
}

// info is by value: there was no view to describe the resource with,
// so the gaps are filled in here from the resource itself.
ID3D11View* ClearViewCommand::create_best_view(ID3D11Resource *resource, CommandListState *state, ResourceCopyInfo info)
{
	UINT bind_flags;

	// FIXME: If a buffer can only be accessed via a raw view we may need
	// to handle that case here:
	ResourceCopyOptions options = ResourceCopyOptions::INVALID;

	// We didn't get a view, so we will have to create one, but
	// which type? We will guess based on what the user specified
	// and what bind flags the resource has.

	FillInMissingInfo(target.type, resource, &info);

	// If the user specified "depth" and/or "stencil" they gave us
	// the answer:
	if (clear_depth || clear_stencil) {
		return _CreateCompatibleView<ID3D11DepthStencilView,
		       D3D11_DEPTH_STENCIL_VIEW_DESC,
		       &ID3D11Device::CreateDepthStencilView>
			       (resource, state, info, options);
	}

	// If the user specified "int" or used a hex string then it
	// must be a UAV and we must be doing an int clear on it:
	if (clear_uav_uint) {
		return _CreateCompatibleView<ID3D11UnorderedAccessView,
		       D3D11_UNORDERED_ACCESS_VIEW_DESC,
		       &ID3D11Device::CreateUnorderedAccessView>
			       (resource, state, info, options);
	}

	// Otherwise just make whatever view is compatible with the bind flags.
	// Since views may have multiple bind flags let's prioritise the more
	// esoteric DSV and UAV before RTV on the theory that if they are
	// available then we are more likely to want to use their clear
	// methods.
	bind_flags = get_resource_bind_flags(resource);
	if (bind_flags & D3D11_BIND_DEPTH_STENCIL) {
		return _CreateCompatibleView<ID3D11DepthStencilView,
		       D3D11_DEPTH_STENCIL_VIEW_DESC,
		       &ID3D11Device::CreateDepthStencilView>
			       (resource, state, info, options);
	}
	if (bind_flags & D3D11_BIND_UNORDERED_ACCESS) {
		return _CreateCompatibleView<ID3D11UnorderedAccessView,
		       D3D11_UNORDERED_ACCESS_VIEW_DESC,
		       &ID3D11Device::CreateUnorderedAccessView>
			       (resource, state, info, options);
	}
	if (bind_flags & D3D11_BIND_RENDER_TARGET) {
		return _CreateCompatibleView<ID3D11RenderTargetView,
		       D3D11_RENDER_TARGET_VIEW_DESC,
		       &ID3D11Device::CreateRenderTargetView>
			       (resource, state, info, options);
	}
	// TODO: In DX 11.1 there is a generic clear routine, so SRVs might work?
	return NULL;
}

void ClearViewCommand::clear_unknown_view(ID3D11View *view, CommandListState *state)
{
	ID3D11RenderTargetView *rtv = NULL;
	ID3D11DepthStencilView *dsv = NULL;
	ID3D11UnorderedAccessView *uav = NULL;

	// We have a view, but we don't know what kind of view it is. We could
	// infer that from the target type, but in the future CustomResource
	// targets will return a cached view as well (they already have a view
	// today, but if you follow the logic closely you will realise we don't
	// have any code paths that will decide to use it), so to try to future
	// proof this let's use QueryInterface() to see which interfaces the
	// view supports to tell us what kind it is:
	view->QueryInterface(__uuidof(ID3D11RenderTargetView), (void**)&rtv);
	view->QueryInterface(__uuidof(ID3D11DepthStencilView), (void**)&dsv);
	view->QueryInterface(__uuidof(ID3D11UnorderedAccessView), (void**)&uav);

	if (rtv) {
		COMMAND_LIST_LOG(state, "  clearing RTV\n");
		Profiling::views_cleared++;
		state->mOrigContext1->ClearRenderTargetView(rtv, fval);
	}
	if (dsv) {
		D3D11_CLEAR_FLAG flags = (D3D11_CLEAR_FLAG)0;
		COMMAND_LIST_LOG(state, "  clearing DSV\n");
		Profiling::views_cleared++;

		if (!clear_depth && !clear_stencil)
			flags = (D3D11_CLEAR_FLAG)(D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL);
		else if (clear_depth)
			flags = D3D11_CLEAR_DEPTH;
		else if (clear_stencil)
			flags = D3D11_CLEAR_STENCIL;

		state->mOrigContext1->ClearDepthStencilView(dsv, flags, dsv_depth, dsv_stencil);
	}
	if (uav) {
		// We can clear UAVs with either floats or uints, but which
		// should we use? The API call doesn't let us know if it
		// failed, and floats will only work with specific view
		// formats, so we try to predict if the float clear will pass
		// unless the user specificially told us to use the int clear.
		if (clear_uav_uint || !UAVSupportsFloatClear(uav)) {
			COMMAND_LIST_LOG(state, "  clearing UAV (uint)\n");
			state->mOrigContext1->ClearUnorderedAccessViewUint(uav, uval);
		} else {
			COMMAND_LIST_LOG(state, "  clearing UAV (float)\n");
			state->mOrigContext1->ClearUnorderedAccessViewFloat(uav, fval);
		}
		state->mHackerContext->InvalidateViewWrite(uav);
		Profiling::views_cleared++;
	}

	if (rtv)
		rtv->Release();
	if (dsv)
		dsv->Release();
	if (uav)
		uav->Release();
}

void ClearViewCommand::run(CommandListState *state)
{
	ResourceCopyInfo info;
	ID3D11Resource *resource = NULL;
	ID3D11View *view = NULL;

	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	resource = target.GetResource(state, &info);
	view = info.view;
	if (!resource) {
		COMMAND_LIST_LOG(state, "  No resource to clear\n");
		return;
	}

	if (!view)
		view = create_best_view(resource, state, info);

	if (view && target.type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
		D3D11_RESOURCE_DIMENSION dimension;
		resource->GetType(&dimension);
		CustomResource *custom_resource = dimension == D3D11_RESOURCE_DIMENSION_BUFFER ? target.GetCustomResource(state) : nullptr;
		// A hash_reference is hashed from its buffer's cache, which the clear invalidates
		if (custom_resource && !custom_resource->hash_reference) {
			if (custom_resource_undo_log)
				SaveCustomResourceForUndo(custom_resource);
			CriticalSectionGuard(&G->mCriticalSection);
			custom_resource->handle_info.reset();
		}
	}

	if (view)
		clear_unknown_view(view, state);
	else
		COMMAND_LIST_LOG(state, "  No view and unable to create view to clear resource\n");

	if (resource)
		resource->Release();
	if (view)
		view->Release();
}

#pragma endregion ResourceOperations


#pragma region ResourceCopyOperation

ResourceCopyOperation::ResourceCopyOperation() :
	options(ResourceCopyOptions::INVALID),
	cached_resource(NULL),
	cached_view(NULL)
{
}

ResourceCopyOperation::~ResourceCopyOperation()
{
	if (cached_resource)
		cached_resource->Release();

	if (cached_view)
		cached_view->Release();

	if (failed_view.resource)
		failed_view.resource->Release();
}

// The kind of view CreateCompatibleView makes for the destination
ResourceCopyTargetType ResourceCopyOperation::ViewTargetType(CommandListState *state, const ResourceCopyTarget &target) const
{
	if (target.type == ResourceCopyTargetType::THIS_RESOURCE)
		return state->this_target ? state->this_target->type : ResourceCopyTargetType::INVALID;
	return target.type;
}

bool ResourceCopyOperation::RepeatsFailedView(CommandListState *state, const ResourceCopyTarget &target, ID3D11Resource *resource, UINT stride, UINT offset, DXGI_FORMAT format, UINT size) const
{
	return resource && failed_view.resource == resource
		&& failed_view.type == ViewTargetType(state, target)
		&& failed_view.stride == stride && failed_view.offset == offset
		&& failed_view.format == format && failed_view.size == size
		&& failed_view.options == options;
}

void ResourceCopyOperation::NoteFailedView(CommandListState *state, const ResourceCopyTarget &target, ID3D11Resource *resource, UINT stride, UINT offset, DXGI_FORMAT format, UINT size)
{
	resource->AddRef();
	if (failed_view.resource)
		failed_view.resource->Release();
	failed_view = { resource, ViewTargetType(state, target), stride, offset, size, format, options };
}

static bool ViewMatchesResource(const CommandListState *state, ID3D11View *view, ID3D11Resource *resource)
{
	if (state->shim)
		return ShimViewOf(view)->resource11 == resource;

	ID3D11Resource *tmp_resource = NULL;

	view->GetResource(&tmp_resource);
	if (!tmp_resource)
		return false;
	tmp_resource->Release();

	return (tmp_resource == resource);
}

// Returns the equivelent target type of built in targets with pre-existing
// views, so that we don't go and create a view cache when we already have one
// we could use directly:
static ResourceCopyTargetType EquivTarget(ResourceCopyTargetType type)
{
	switch(type) {
		case ResourceCopyTargetType::INI_PARAMS:
		case ResourceCopyTargetType::CURSOR_MASK:
		case ResourceCopyTargetType::CURSOR_COLOR:
			return ResourceCopyTargetType::SHADER_RESOURCE;
	}
	return type;
}

// The source's own view, if it is a view of dst_resource of the kind the
// destination takes. A custom resource holds a view of any kind; a pipeline
// slot needs one of its own kind, regardless of the target it came from.
//
// Widening the target type comparison this replaces to also accept a custom
// resource on either side would be shorter, but SetResource casts a view
// straight to the destination's type: a shader resource view stored on a
// resource later bound as cs-u0 would reach CSSetUnorderedAccessViews.
//
// SlotRangeCopyOperation::ViewForSlot applies the same rule to ranges and is
// not reused here: it is a member of the range operation, covers only shader
// resource and unordered access views, and returns a reference its caller
// owns, where this borrows the source's.
static ID3D11View* UsableRefView(const ResourceCopyTarget *dst, CommandListState *state,
		ID3D11View *view, ID3D11Resource *resource)
{
	ResourceCopyTargetType type = dst->type;
	const IID *iid;
	ShimView::Kind kind;
	void *typed = NULL;

	if (!view || !ViewMatchesResource(state, view, resource))
		return NULL;

	if (type == ResourceCopyTargetType::THIS_RESOURCE) {
		if (!state->this_target)
			return NULL;
		type = state->this_target->type;
	}

	switch (EquivTarget(type)) {
		case ResourceCopyTargetType::CUSTOM_RESOURCE:
			return view;
		case ResourceCopyTargetType::SHADER_RESOURCE:
			iid = &__uuidof(ID3D11ShaderResourceView);
			kind = ShimView::SRV;
			break;
		case ResourceCopyTargetType::RENDER_TARGET:
			iid = &__uuidof(ID3D11RenderTargetView);
			kind = ShimView::RTV;
			break;
		case ResourceCopyTargetType::DEPTH_STENCIL_TARGET:
			iid = &__uuidof(ID3D11DepthStencilView);
			kind = ShimView::DSV;
			break;
		case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
			iid = &__uuidof(ID3D11UnorderedAccessView);
			kind = ShimView::UAV;
			break;
		default:
			return NULL;
	}

	if (state->shim)
		return ShimViewOf(view)->kind == kind ? view : nullptr;

	if (FAILED(view->QueryInterface(*iid, &typed)))
		return NULL;
	// The destination borrows the source's reference, as it did when this
	// was a target type comparison. SetResource() AddRef()s what it stores:
	((IUnknown*)typed)->Release();
	return view;
}

// The copy pipeline, from one "dst = <copy|ref> src" ini line:
//
//   run()                      resolves the source, dispatches on destination
//    CopyResourceToPool()      a pool destination: once per element
//     CopyResourceToTarget()   all of the below, for one destination
//      PrepareDestination()    where to cache the result, whether to go ahead
//      CopyToCachedResource()  copy: into a resource of our own
//      ReferenceSource()       ref: the source resource itself
//      BindCopyResult()        creates the view the slot needs, then binds
//       SetOrDeferResource()   binds now, or hands the binding to a batch
//
// Two references are in play throughout.
// The source's is held by whoever resolved it;
// the cache's by this operation, or by the custom resource being copied to.
// Nothing in between takes one of its own:
// SetResource() and the batches AddRef() what they are handed.
// The copy pipeline, from one "dst = <copy|ref> src" ini line:
//
//   run()                      resolves the source, dispatches on destination
//    CopyResourceToPool()      a pool destination: once per element
//     CopyResourceToTarget()   all of the below, for one destination
//      PrepareDestination()    where to cache the result, whether to go ahead
//      CopyToCachedResource()  copy: into a resource of our own
//      ReferenceSource()       ref: the source resource itself
//      BindCopyResult()        creates the view the slot needs, then binds
//       SetOrDeferResource()   binds now, or hands the binding to a batch
//
// Two references are in play throughout.
// The source's is held by whoever resolved it;
// the cache's by this operation, or by the custom resource being copied to.
// Nothing in between takes one of its own:
// SetResource() and the batches AddRef() what they are handed.
bool ResourceCopyOperation::CopyResourceToResource(CommandListState* state, const ResourceCopyInfo& src_info, DeferredBinding *deferred)
{
	return CopyResourceToTarget(state, dst, src_info, deferred);
}

bool ResourceCopyOperation::CopyResourceToTarget(CommandListState* state, ResourceCopyTarget& dst_target, ResourceCopyInfo src_info, DeferredBinding *deferred)
{
	// A descriptor can be rebound, but has no contents the shim can copy.
	if (src_info.resource && (options & ResourceCopyOptions::COPY) && is_shim_device(state->mOrigDevice1)
	    && Dx12ShimGameConstants(src_info.resource) == ShimGameConstants::DescriptorOnly)
		src_info = {};
	if (!src_info.resource) {
		COMMAND_LIST_LOG(state, "  Copy source was NULL\n");
		if (!(options & ResourceCopyOptions::UNLESS_NULL)) {
			// Still set destination to NULL - if we are copying a
			// resource we generally expect it to be there, and
			// this will make errors more obvious if we copy
			// something that doesn't exist. This behaviour can be
			// overridden with the unless_null keyword.
			SetOrDeferResource(state, dst_target, ResourceCopyInfo(), deferred);
			return true;
		}
		return false;
	}

	ResourceCopyCache cache;
	if (!PrepareDestination(state, dst_target, &src_info, &cache))
		return false;

	cache.source_dimension = FillInMissingInfo(src.type, src_info.resource, &src_info, &cache.view_byte_count);

	if (G->analyse_frame)
		LogBindFlags(state, dst_target, cache, src_info);

	// What the destination slot ends up bound to.
	// The resource, the view and the size are its own;
	// the rest is taken from the source, once the stage below has refined it:
	ResourceCopyInfo dst_info;
	bool have_destination = true;

	// Region(offset, size) is a byte offset and a byte count.
	// The size is the requested destination copy size,
	// and the copy helper works out the exclusive source end from both:
	cache.source_region = src.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE_REGION
		&& cache.source_dimension == D3D11_RESOURCE_DIMENSION_BUFFER;
	if (cache.source_region) {
		src_info.offset = (UINT)src.member_args[0].GetValue(state);
		dst_info.size = (UINT)src.member_args[1].GetValue(state);
	}

	auto *file = src.StaticCustomResource();
	const bool direct = file && file->file_buffer && file->resource == src_info.resource
		&& options == ResourceCopyOptions::COPY && dst_target.type == ResourceCopyTargetType::SHADER_RESOURCE
		&& !cache.source_region && !src_info.offset && !src_info.view && src_info.format == DXGI_FORMAT_UNKNOWN
		&& src_info.stride == file->stride && src_info.size == file->buf_size;
	if (direct) {
		cache.view = file->file_buffer->view.GetAddressOf();
		file->file_buffer->last_use = GetTickCount64();
	}
	if ((options & ResourceCopyOptions::COPY_MASK) && !direct)
		have_destination = CopyToCachedResource(state, dst_target, &src_info, cache, &dst_info);
	else
		ReferenceSource(state, dst_target, &src_info, cache, &dst_info);

	if (have_destination) {
		dst_info.TakeLayoutFrom(src_info);
		have_destination = BindCopyResult(state, dst_target, src_info, cache, &dst_info, deferred);
	}

	// A cached view holds a reference on its resource until the next run.
	// The back buffer cannot allow that - it would block ResizeBuffers().
	// The no_view_cache option asks for the same by hand:
	if ((options & ResourceCopyOptions::NO_VIEW_CACHE || src.forbid_view_cache) && *cache.view)
	{
		(*cache.view)->Release();
		*cache.view = NULL;
	}
	return have_destination;
}

// Settles where this copy caches what it creates,
// and everything else about the destination that has to be known up front.
// False means the copy must not go ahead at all.
bool ResourceCopyOperation::PrepareDestination(CommandListState* state, ResourceCopyTarget& dst_target, ResourceCopyInfo* src_info, ResourceCopyCache* cache)
{
	if (dst_target.type != ResourceCopyTargetType::CUSTOM_RESOURCE) {
		cache->resource = &cached_resource;
		cache->pool = &resource_pool;
		cache->view = &cached_view;
		return true;
	}

	cache->custom_resource = dst_target.GetCustomResource(state, true);
	cache->pool = &cache->custom_resource->resource_pool;
	cache->video_destination = cache->custom_resource->override_type == CustomResourceType::VIDEO;
	if (cache->video_destination) {
		// The published binding stays readable until the copy is recorded.
		cache->resource = cache->video_resource.GetAddressOf();
		cache->view = cache->video_view.GetAddressOf();
	} else {
		cache->resource = &cache->custom_resource->resource;
		cache->device = &cache->custom_resource->device;
		cache->view = &cache->custom_resource->view;
	}

	if (!WithinCopyBudget(state, cache->custom_resource))
		return false;

	if (custom_resource_undo_log)
		SaveCustomResourceForUndo(cache->custom_resource);
	cache->custom_resource->OverrideOutOfBandInfo(&src_info->format, &src_info->stride);

	cache->source_stride = src_info->stride;
	if (src.type == ResourceCopyTargetType::CUSTOM_RESOURCE) {
		cache->source = src.GetCustomResource(state);
		if (cache->source) {
			auto video_lock = cache->source->LockVideo();
			if (cache->source->source_stride)
				cache->source_stride = cache->source->source_stride;
		}
	}
	if (!cache->video_destination)
		cache->custom_resource->source_stride = cache->source_stride;
	return true;
}

bool ResourceCopyOperation::WithinCopyBudget(CommandListState* state, CustomResource* custom_resource)
{
	if (!custom_resource->max_copies_per_frame)
		return true;

	auto video_lock = custom_resource->LockVideo();
	const unsigned frame_no = limit_frame(state);
	if (custom_resource->frame_no != frame_no) {
		custom_resource->frame_no = frame_no;
		custom_resource->copies_this_frame = 1;
		return true;
	}

	if (custom_resource->copies_this_frame++ < custom_resource->max_copies_per_frame)
		return true;

	COMMAND_LIST_LOG(state, "  max_copies_per_frame exceeded\n");
	Profiling::max_copies_per_frame_exceeded++;
	return false;
}

void ResourceCopyOperation::LogBindFlags(CommandListState* state, ResourceCopyTarget& dst_target, const ResourceCopyCache& cache, const ResourceCopyInfo& src_info)
{
	UINT src_bind_flags = get_resource_bind_flags(src_info.resource);
	// Reuse the already resolved custom resource,
	// to avoid evaluating a dynamic pool index twice:
	D3D11_BIND_FLAG dst_bind_flags = cache.custom_resource ? cache.custom_resource->bind_flags : dst_target.BindFlags(state);

	COMMAND_LIST_LOG(state, "  src bind_flags=0x%03x [%S] dst bind_flags=0x%03x [%S]\n",
		src_bind_flags, lookup_enum_bit_names(CustomResourceBindFlagNames, (CustomResourceBindFlags)src_bind_flags).c_str(),
		dst_bind_flags, lookup_enum_bit_names(CustomResourceBindFlagNames, (CustomResourceBindFlags)dst_bind_flags).c_str());

	if (!(options & ResourceCopyOptions::COPY_MASK) && (dst_bind_flags & ~src_bind_flags))
		COMMAND_LIST_LOG(state, "  WARNING: referenced resource is missing bind flags required by destination, view creation will fail\n");
}

bool ResourceCopyOperation::CopyToCachedResource(CommandListState* state, ResourceCopyTarget& dst_target, ResourceCopyInfo* src_info, const ResourceCopyCache& cache, ResourceCopyInfo* dst_info)
{
	invalidate_resolved_resources(state);
	RecreateCompatibleResource(&ini_line, &src, &dst_target, src_info->resource, cache.resource, cache.pool, src_info->view, cache.view,
		state, options, src_info->stride, src_info->offset, src_info->format, &src_info->size, &dst_info->size);

	const bool shim_buffer = state->shim && cache.source_dimension == D3D11_RESOURCE_DIMENSION_BUFFER;
	if (!*cache.resource || (shim_buffer && ShimResourceOf(*cache.resource)->dimension != D3D11_RESOURCE_DIMENSION_BUFFER)) {
		COMMAND_LIST_LOG(state, "  error creating/updating destination resource\n");
		return false;
	}
	dst_info->resource = *cache.resource;
	if (cache.device)
		*cache.device = state->mOrigDevice1;
	dst_info->view = *cache.view;

	const bool description_or_resolve = (options & ResourceCopyOptions::COPY_DESC) ||
		(options & ResourceCopyOptions::RESOLVE_MSAA);
	if (cache.custom_resource && description_or_resolve) {
		cache.custom_resource->hash_reference = nullptr;
		cache.custom_resource->handle_info.reset();
	}
	const bool native_buffer = cache.custom_resource && cache.source_dimension == D3D11_RESOURCE_DIMENSION_BUFFER &&
		!description_or_resolve &&
		G->cache_resource_data != DataCacheBindFlags::INVALID && !is_shim_device(state->mOrigDevice1);
	if (native_buffer)
		cache.custom_resource->SetHashReference(dst_info->resource, 0, dst_info->size);
	if (options & ResourceCopyOptions::COPY_DESC) {
		// RecreateCompatibleResource has already done the work
		COMMAND_LIST_LOG(state, "  copying resource description\n");
	} else if (options & ResourceCopyOptions::RESOLVE_MSAA) {
		COMMAND_LIST_LOG(state, "  resolving MSAA\n");
		Profiling::msaa_resolutions++;
		ResolveMSAA(dst_info->resource, src_info->resource, state);
	} else if (dst_info->size) {
		COMMAND_LIST_LOG(state, "  performing region copy (src_stride=%d src_offset=%d src_size=%d dst_size=%d)\n", src_info->stride, src_info->offset, src_info->size, dst_info->size);
		Profiling::buffer_region_copies++;
		const UINT first = src_info->offset;
		const UINT copied = SpecialCopyBufferRegion(dst_info->resource, src_info->resource, state, &src_info->offset, src_info->size, dst_info->size);
		if (native_buffer) {
			if (state->mHackerContext->IsImmediateContext())
				PublishBufferCopy(dst_info->resource, src_info->resource, first, copied);
			else
				state->mHackerContext->RecordCommandListBufferWrite(dst_info->resource);
		} else if (G->cache_resource_data != DataCacheBindFlags::INVALID && cache.custom_resource) {
			if (copied)
				cache.custom_resource->SetHandleInfo(src_info->resource, first, copied, cache.source, 0);
			else {
				cache.custom_resource->hash_reference = nullptr;
				cache.custom_resource->handle_info.reset();
			}
		}
		// The destination only holds the copied range, so a view of
		// it must not be sized by the source:
		src_info->size = dst_info->size;
	} else {
		COMMAND_LIST_LOG(state, "  performing full copy (src_stride=%d src_offset=%d src_size=%d)\n", src_info->stride, src_info->offset, src_info->size);
		Profiling::resource_full_copies++;
		if (shim_buffer)
			ShimContext::CopyBuffer(static_cast<ShimBuffer*>(dst_info->resource), 0,
				static_cast<ShimBuffer*>(src_info->resource), 0, UINT64_MAX);
		else
			state->mOrigContext1->CopyResource(dst_info->resource, src_info->resource);
		if (native_buffer) {
			if (state->mHackerContext->IsImmediateContext())
				PublishBufferCopy(dst_info->resource, src_info->resource, 0, src_info->size);
			else
				state->mHackerContext->RecordCommandListBufferWrite(dst_info->resource);
		} else if (G->cache_resource_data != DataCacheBindFlags::INVALID && cache.custom_resource) {
			cache.custom_resource->SetHandleInfo(src_info->resource, 0, dst_info->size, cache.source, 0);
		}
	}
	return true;
}

void ResourceCopyOperation::ReferenceSource(CommandListState* state, ResourceCopyTarget& dst_target, ResourceCopyInfo* src_info, const ResourceCopyCache& cache, ResourceCopyInfo* dst_info)
{
	COMMAND_LIST_LOG(state, "  copying by reference (src_stride=%d src_offset=%d src_size=%d dst_size=%d)\n", src_info->stride, src_info->offset, src_info->size, dst_info->size);
	Profiling::resource_reference_copies++;
	if (cache.custom_resource && G->cache_resource_data != DataCacheBindFlags::INVALID) {
		const UINT size = dst_info->size ? dst_info->size : src_info->size;
		if (cache.source && !cache.source_region &&
				(cache.source->hash_reference || cache.source->GetHandleInfo())) {
			cache.custom_resource->CopyHashStateFrom(*cache.source);
		} else if (cache.source_dimension == D3D11_RESOURCE_DIMENSION_BUFFER && !is_shim_device(state->mOrigDevice1)) {
			const UINT available = !cache.source_region && cache.view_byte_count ? cache.view_byte_count : size;
			cache.custom_resource->SetHashReference(src_info->resource, src_info->offset, available);
		} else {
			cache.custom_resource->SetHandleInfo(src_info->resource, src_info->offset, size, cache.source, src_info->offset);
		}
	}
	dst_info->resource = src_info->resource;

	// A Region() bound to a view slot needs a view of that range. The
	// source's view and the view cache, which is only matched by
	// resource, are of other ranges. Views take the end of the range:
	ResourceCopyTargetType dst_type = dst_target.type;
	if (dst_type == ResourceCopyTargetType::THIS_RESOURCE && state->this_target)
		dst_type = state->this_target->type;
	bool region_view = cache.source_region && dst_info->size
		&& (dst_type == ResourceCopyTargetType::SHADER_RESOURCE
			|| dst_type == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW
			|| dst_type == ResourceCopyTargetType::RENDER_TARGET);
	if (region_view) {
		D3D11_BUFFER_DESC src_desc;
		static_cast<ID3D11Buffer*>(src_info->resource)->GetDesc(&src_desc);
		src_info->size = (UINT)min((UINT64)src_desc.ByteWidth, (UINT64)src_info->offset + dst_info->size);
		if (*cache.view) {
			(*cache.view)->Release();
			*cache.view = NULL;
		}
	} else {
		dst_info->view = UsableRefView(&dst_target, state, src_info->view, dst_info->resource);
	}
	if (!dst_info->view && *cache.view) {
		if (ViewMatchesResource(state, *cache.view, dst_info->resource)) {
			dst_info->view = *cache.view;
		} else {
			LogDebug("Resource copying: Releasing stale view cache\n");
			(*cache.view)->Release();
			*cache.view = NULL;
		}
	}
}

bool ResourceCopyOperation::BindCopyResult(CommandListState* state, ResourceCopyTarget& dst_target, const ResourceCopyInfo& src_info, ResourceCopyCache& cache, ResourceCopyInfo* dst_info, DeferredBinding *deferred)
{
	if (cache.video_destination && !dst_info->view) {
		auto video_lock = cache.custom_resource->LockVideo();
		if (cache.custom_resource->resource == dst_info->resource) {
			cache.video_view = cache.custom_resource->view;
			dst_info->view = cache.video_view.Get();
		}
	}

	if (!dst_info->view) {
		// A resource referenced to a t slot may well have had a view
		// created for it before, by this operation or another, see
		// HackerContext::mShaderResourceViewCache:
		bool recall_view = !(options & ResourceCopyOptions::COPY_MASK)
			&& dst_target.type == ResourceCopyTargetType::SHADER_RESOURCE
			&& !(options & ResourceCopyOptions::NO_VIEW_CACHE)
			&& !src.forbid_view_cache;

		if (recall_view) {
			dst_info->view = state->mHackerContext->RecallShaderResourceView(dst_info->resource,
					dst_info->stride, dst_info->offset, dst_info->format, src_info.size, options);
		}

		if (!dst_info->view && !RepeatsFailedView(state, dst_target, dst_info->resource, dst_info->stride, dst_info->offset, dst_info->format, src_info.size)) {
			HRESULT hr = S_OK;

			ResourceCopyInfo view_info = *dst_info;
			view_info.size = src_info.size;
			dst_info->view = CreateCompatibleView(&dst_target, dst_info->resource, state, view_info, options, &hr);
			if (hr == E_INVALIDARG)
				NoteFailedView(state, dst_target, dst_info->resource, dst_info->stride, dst_info->offset, dst_info->format, src_info.size);

			if (recall_view && dst_info->view) {
				state->mHackerContext->NoteShaderResourceView(dst_info->view, dst_info->resource,
						dst_info->stride, dst_info->offset, dst_info->format, src_info.size, options);
			}
		}
		*cache.view = dst_info->view;
		if (!dst_info->view && dst_target.slot_filter)
			return false;
	}

	// SetResource supports branching to SetConstantBuffers1 when a buffer range is specified.
	// 
	// For `ref` copy to DST ConstantBuffer with `->Region` specified for SRC, we should use SetConstantBuffers1.
	//   `cs-cb0 = ref vs-cb0->Region($offset, $size)`
	// 
	// Here we ensure that SetConstantBuffers1 is never called for non-ref copies to CB.
	if (dst_target.type == ResourceCopyTargetType::CONSTANT_BUFFER
		&& src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE_REGION
		&& !(options & ResourceCopyOptions::COPY_MASK))
	{
		dst_info->offset = 0;
		dst_info->size = 0;
	}

	if (cache.video_destination && !deferred)
		dst_target.SetResource(state, *dst_info, &cache.source_stride);
	else
		SetOrDeferResource(state, dst_target, *dst_info, deferred);
	if ((options & ResourceCopyOptions::SET_VIEWPORT) && dst_info->resource)
		SetViewportFromResource(state, dst_info->resource);
	return true;
}

void ResourceCopyOperation::CopyResourceToPool(
	CommandListState* state, const ResourceCopyInfo& src_info, DeferredBinding *deferred
)
{
	CustomResourcePool* custom_resource_pool = dst.custom_resource_pool;

	// Each element is copied to as if it had been named directly,
	// through a local target rather than `dst` rewritten for the duration:
	// `dst` belongs to the command and is shared by every context running it.
	// A bare target is enough:
	// a custom resource destination is only asked for its type and its element,
	// and caches the resource and view on the element itself,
	// so none of the expressions `dst` owns (and cannot copy) apply.
	ResourceCopyTarget element_target;
	element_target.type = ResourceCopyTargetType::CUSTOM_RESOURCE;

	for (size_t slot_index = 0; slot_index < custom_resource_pool->GetPoolSize(); ++slot_index)
	{
		// Force ring index usage to directly get custom resources from pool slots.
		element_target.SetCustomResource(custom_resource_pool->GetResource((float)slot_index, false, true, true));
		CopyResourceToTarget(state, element_target, src_info, deferred);
	}
}

void ResourceCopyOperation::SetOrDeferResource(CommandListState *state, ResourceCopyTarget &dst_target,
		const ResourceCopyInfo &binding,
		DeferredBinding *deferred)
{
	if (!deferred) {
		dst_target.SetResource(state, binding, nullptr, this);
		return;
	}

	if (binding.resource)
		binding.resource->AddRef();
	if (binding.view)
		binding.view->AddRef();
	deferred->resource = binding.resource;
	deferred->view = binding.view;
	deferred->offset = binding.offset;
	deferred->size = binding.size;
	deferred->assigned = true;
}

void ResourceCopyOperation::RunWithSource(CommandListState *state, ID3D11Resource *src_resource, ID3D11View *src_view)
{
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	// Same as run() for a pipeline slot source, which GetResource() returns
	// without stride/offset/format/size:
	CopyResourceToResource(state, ResourceCopyInfo(src_resource, src_view));
}

void ResourceCopyOperation::run(CommandListState *state)
{
	RunWithBinding(state, nullptr);
}

bool ResourceCopyOperation::optimise(HackerDevice *)
{
	using Type = ResourceCopyTargetType;
	if (src.type != Type::CUSTOM_RESOURCE || options != ResourceCopyOptions::REFERENCE || src.forbid_view_cache
			|| src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE
			|| dst.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE || dst.slot_expression || dst.slot_filter
			|| typeid(*this) != typeid(ResourceCopyOperation))
		return false;
	if (dst.type != Type::SHADER_RESOURCE && dst.type != Type::UNORDERED_ACCESS_VIEW && dst.type != Type::VERTEX_BUFFER
			&& dst.type != Type::INDEX_BUFFER && dst.type != Type::CONSTANT_BUFFER)
		return false;
	const auto *source = src.StaticCustomResource();
	if (!source || source->override_type == CustomResourceType::VIDEO)
		return false;
	// Only the section is fixed. It can acquire a different resource or view between calls.
	fixed_source = source;
	return true;
}

static bool live_resource(const CustomResource &source, CommandListState *state)
{
	return source.substantiated && source.device == state->mOrigDevice1 && !source.is_null && source.resource;
}

static ID3D11View *borrow_reference_view(const ResourceCopyOperation &op, const CustomResource &source, CommandListState *state)
{
	if (!live_resource(source, state))
		return nullptr;
	if (source.view)
		return UsableRefView(&op.dst, state, source.view, source.resource);
	// The operation's cached view can predate a device change.
	return op.cached_view && ViewMatchesResource(state, op.cached_view, source.resource) ? op.cached_view : nullptr;
}

CommandProgram::Value::Value(CommandListExpression &source) : expression(&source)
{
	const auto &steps = source.steps;
	if (steps.empty()) {
		auto *operand = source.evaluatable->as_operand;
		if (operand && operand->type == ParamOverrideType::VALUE)
			right = &operand->val;
		else if (operand && operand->type == ParamOverrideType::VARIABLE)
			right = operand->var_ftarget;
	} else if (steps.size() == 3 && steps[2].kind == ExpressionStep::Kind::BINARY) {
		left = expression_operand(steps[1]);
		if (left) {
			right = expression_operand(steps[0]);
			operation = &steps[2];
		}
	} else if (steps.size() == 2 && steps[1].kind == ExpressionStep::Kind::UNARY) {
		right = expression_operand(steps[0]);
		operation = &steps[1];
	}
}

inline float CommandProgram::Value::evaluate(CommandListState *state, HackerDevice *device) const
{
	if (!right)
		return expression->evaluate(state, device);
	if (!operation)
		return *right;
	return apply_operator(*operation, left ? *left : std::numeric_limits<float>::quiet_NaN(), *right);
}

struct LodSkinBody {
	std::vector<VariableAssignment *> assignments;
	enum class Step { Skip, Weights, Position, IfSkin, EndIf, Draw, Assign };
	std::vector<Step> steps;
	std::vector<std::pair<const CommandListVariable *, uint32_t>> writes;
	ResourceCopyOptions weight_options{}, position_options{};
	std::array<const CommandList *, MAX_COMMAND_LIST_RECURSION + 1> stack;
	bool skip = false, position = false, weights = false, draw = false;
	unsigned commands = 0;
};

static bool lod_skin_body(const CommandList &list, const LodSkin &skin, LodSkinBody &body, bool skinning, unsigned depth)
{
	if (depth > MAX_COMMAND_LIST_RECURSION || list.runtime_populated || list.material_scope())
		return false;
	if (std::find(body.stack.begin(), body.stack.begin() + depth, &list) != body.stack.begin() + depth)
		return false;
	body.stack[depth] = &list;
	using Step = LodSkinBody::Step;
	for (const auto &entry : list.commands) {
		if (++body.commands > 256)
			return false;
		auto *command = entry.get();
		if (auto *copy = dynamic_cast<ResourceCopyOperation *>(command)) {
			const auto &dst = copy->dst;
			if (dst.type != ResourceCopyTargetType::VERTEX_BUFFER || dst.slot_expression || dst.IsRange() ||
			    copy->src.type != ResourceCopyTargetType::CUSTOM_RESOURCE ||
			    copy->src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE ||
			    (copy->options & ResourceCopyOptions::COPY_MASK))
				return false;
			const auto *resource = copy->src.StaticCustomResource();
			if (dst.slot == 2 && resource == skin.weights && !body.weights) {
				body.steps.push_back(Step::Weights);
				body.weight_options = copy->options;
				body.weights = true;
			} else if (skinning && dst.slot == 0 && resource == skin.positions && !body.position) {
				body.steps.push_back(Step::Position);
				body.position_options = copy->options;
				body.position = true;
			} else {
				return false;
			}
		} else if (auto *branch = dynamic_cast<IfCommand *>(command)) {
			auto *op = dynamic_cast<equality_operatorT *>(branch->expression.evaluatable.get());
			if (!op || !op->lhs || !op->rhs || !branch->true_commands_pre ||
			    (branch->false_commands_pre && !branch->false_commands_pre->commands.empty()))
				return false;
			auto *left = op->lhs->as_operand;
			float type;
			body.steps.push_back(Step::IfSkin);
			if (!left || left->type != ParamOverrideType::DRAW_TYPE || !op->rhs->static_evaluate(&type) ||
			    type != 1 || !lod_skin_body(*branch->true_commands_pre, skin, body, true, depth + 1))
				return false;
			body.steps.push_back(Step::EndIf);
		} else if (auto *run = dynamic_cast<RunExplicitCommandList *>(command)) {
			auto &target = *run->command_list_section;
			if (run->run_pre_and_post_together || !target.post_command_list.commands.empty() ||
			    !lod_skin_body(target.command_list, skin, body, skinning, depth + 1))
				return false;
		} else if (auto *draw = dynamic_cast<DrawCommand *>(command)) {
			float vertices, start;
			if (!skinning || body.draw || !body.skip || !body.position || !body.weights ||
			    draw->type != DrawCommandType::DRAW || !draw->args[0].static_evaluate(&vertices) ||
			    vertices != skin.vertices || !draw->args[1].static_evaluate(&start) || start != 0)
				return false;
			body.draw = true;
			body.steps.push_back(Step::Draw);
		} else if (auto *assignment = dynamic_cast<VariableAssignment *>(command)) {
			float value;
			if (!skinning || !assignment->expression.static_evaluate(&value))
				return false;
			body.steps.push_back(Step::Assign);
			body.assignments.push_back(assignment);
			body.writes.emplace_back(assignment->var, std::bit_cast<uint32_t>(value));
		} else if (dynamic_cast<SkipCommand *>(command) && !body.skip) {
			body.skip = true;
			body.steps.push_back(Step::Skip);
		} else {
			return false;
		}
	}
	return true;
}

static bool component_streams(const CommandList &draw, const CommandListVariable &level,
	uint32_t &uv_stride, uint32_t &blend_stride)
{
	for (auto &command : draw.commands) {
		auto *branch = dynamic_cast<IfCommand *>(command.get());
		if (!branch || !branch->false_commands_pre)
			continue;
		for (auto &alternative : branch->false_commands_pre->commands) {
			auto *lower = dynamic_cast<IfCommand *>(alternative.get());
			if (!lower || !lower->true_commands_pre)
				continue;
			auto *op = dynamic_cast<equality_operatorT *>(lower->expression.evaluatable.get());
			auto *left = op && op->lhs ? op->lhs->as_operand : nullptr;
			float value;
			if (!left || left->type != ParamOverrideType::VARIABLE || left->var_ftarget != &level.fval ||
			    !op->rhs || !op->rhs->static_evaluate(&value) || value != 1)
				continue;
			uint32_t strides[3]{};
			for (auto &bind : lower->true_commands_pre->commands) {
				auto *copy = dynamic_cast<ResourceCopyOperation *>(bind.get());
				if (!copy || copy->dst.type != ResourceCopyTargetType::VERTEX_BUFFER || copy->dst.slot_expression ||
				    copy->dst.slot >= 3 || !copy->src.StaticCustomResource())
					continue;
				strides[copy->dst.slot] = copy->src.StaticCustomResource()->override_stride;
			}
			if (strides[0] == 16 && strides[1] == 8 && (strides[2] == 12 || strides[2] == 4)) {
				uv_stride = strides[1];
				blend_stride = strides[2];
				return true;
			}
		}
	}
	return false;
}

void LodProgram::compile_component(TextureOverride &section, CommandListVariable &level)
{
	const auto &commands = section.command_list.commands;
	if (commands.size() != 3 || section.filter_index != FLT_MAX ||
	    !section.iterations.empty() || section.match_first_index.op != FuzzyMatchOp::ALWAYS ||
	    section.match_first_vertex.op != FuzzyMatchOp::ALWAYS || section.match_vertex_count.op != FuzzyMatchOp::ALWAYS ||
	    section.match_instance_count.op != FuzzyMatchOp::ALWAYS || section.match_first_instance.op != FuzzyMatchOp::ALWAYS)
		return;
	auto *detect = dynamic_cast<VariableAssignment *>(commands[0].get());
	auto *assign = dynamic_cast<VariableAssignment *>(commands[1].get());
	auto *branch = dynamic_cast<IfCommand *>(commands[2].get());
	float value;
	if (!detect || !detect->expression.static_evaluate(&value) || value != 1 ||
	    !assign || assign->var != &level || !assign->expression.static_evaluate(&value) || value != 0 ||
	    !branch || !branch->true_commands_pre || (branch->false_commands_pre && !branch->false_commands_pre->commands.empty()))
		return;
	const auto &body = branch->true_commands_pre->commands;
	if (body.empty() || body.size() > 2 || !dynamic_cast<SkipCommand *>(body.front().get()))
		return;
	uint32_t uv_stride = 0, blend_stride = 0;
	if (body.size() == 2) {
		auto *run = dynamic_cast<RunExplicitCommandList *>(body[1].get());
		if (!run || !run->command_list_section || !component_streams(run->command_list_section->command_list,
		    level, uv_stride, blend_stride))
			return;
	}
	auto select = std::make_shared<VariableAssignment>();
	select->var = &level;
	const std::wstring one = L"1";
	if (!select->expression.parse(&one, nullptr, nullptr))
		return;
	select->ini_line = L"[" + section.ini_section + L"] $lod_level = 1";
	auto [it, inserted] = components.try_emplace(*section.desktop_hash);
	if (!inserted)
		return;
	auto &component = it->second;
	component.count = section.match_index_count.val;
	component.uv_stride = uv_stride;
	component.blend_stride = blend_stride;
	auto &mesh = component.replacement;
	mesh.binding = std::make_shared<TextureOverride>();
	auto &variant = *mesh.binding;
	variant.ini_section = section.ini_section;
	variant.desktop_ini_id = section.desktop_ini_id;
	variant.command_list.ini_section = section.command_list.ini_section;
	variant.command_list.commands = {commands[0], std::move(select), commands[2]};
	variant.post_command_list.SetSourceCommandList(&section.post_command_list);
	mesh.parts[0].push_back(&variant);
	common_slots &= 7;
	largest = (std::max)(largest, 2000000u);
}

void LodProgram::link()
{
	std::lock_guard lock(mutex);
	plans.clear();
	by_owner.clear();
	using Inputs = std::tuple<const CustomResource *, const CustomResource *, uint32_t>;
	using Effect = std::tuple<Inputs, ResourceCopyOptions, ResourceCopyOptions,
		decltype(LodSkinBody::steps), decltype(LodSkinBody::writes)>;
	std::map<std::pair<const CommandList *, Inputs>, const LodSkin *> compiled;
	std::map<Effect, uint32_t> actions;
	for (auto &[hash, skin] : skins) {
		const auto &section = *skin.section;
		const auto &pre = section.command_list;
		skin.action = 0;
		by_owner.emplace(skin.owner, &skin);
		if (!pre.program || pre.runtime_populated || pre.material_scope() ||
		    !section.post_command_list.commands.empty() || section.filter_index != FLT_MAX ||
		    !section.iterations.empty() || section.expand_region_copy || section.deny_cpu_read ||
		    section.override_byte_width != -1 || section.override_num_elements != -1)
			continue;
		const auto *target = &pre;
		if (pre.commands.size() == 1) {
			if (auto *call = dynamic_cast<RunExplicitCommandList *>(pre.commands.front().get())) {
				if (call->run_pre_and_post_together || !call->command_list_section->post_command_list.commands.empty())
					continue;
				target = &call->command_list_section->command_list;
			}
		}
		const Inputs inputs{skin.positions, skin.weights, skin.vertices};
		auto [summary, first] = compiled.try_emplace({target, inputs}, &skin);
		if (!first) {
			skin.action = summary->second->action;
			skin.assignments = summary->second->assignments;
			continue;
		}
		LodSkinBody body;
		if (!target->program || !lod_skin_body(*target, skin, body, false, 0) || !body.draw)
			continue;
		Effect effect{inputs, body.weight_options, body.position_options, std::move(body.steps), std::move(body.writes)};
		skin.action = actions.try_emplace(std::move(effect), uint32_t(actions.size() + 1)).first->second;
		skin.assignments = std::move(body.assignments);
	}
	compile_meshes();
	load_components();
	packed_components = !components.empty();
}

void CommandList::Compile()
{
	auto compiled = std::make_shared<CommandProgram>();
	compiled->code.reserve(commands.size());
	compiled->compile(*this);
	if (dx12_shim && direct_shim_commands())
		compiled->specialize();
	compiled->plan_caches();
	program = std::move(compiled);
}

void CommandProgram::specialize()
{
	if (ShimNative())
		vulkan = std::make_unique<VulkanCommands>();
	for (auto &inst : code) {
		if (inst.op != Op::ExecuteWithChanges && inst.op != Op::Bind && inst.op != Op::Execute)
			continue;
		auto *cmd = inst.command;
		if (auto *draw = dynamic_cast<DrawCommand*>(cmd)) {
			unsigned count = 0;
			switch (draw->type) {
			case DrawCommandType::DRAW: count = 2; break;
			case DrawCommandType::DISPATCH:
				if (!vulkan)
					continue;
				[[fallthrough]];
			case DrawCommandType::DRAW_INDEXED: count = 3; break;
			case DrawCommandType::DRAW_INSTANCED: count = 4; break;
			case DrawCommandType::DRAW_INDEXED_INSTANCED: count = 5; break;
			default: continue;
			}
			inst.op = Op::Draw;
			inst.operand = (uint32_t)values.size();
			for (unsigned i = 0; i < count; ++i)
				values.emplace_back(draw->args[i]);
		} else if (!vulkan) {
			continue;
		} else if (auto *run = dynamic_cast<RunCustomShaderCommand*>(cmd); run && run->custom_shader->cs_override
				&& !run->custom_shader->max_executions_per_frame) {
			inst.op = Op::VulkanCompute;
		} else if (typeid(*cmd) == typeid(ResourceCopyOperation) && vulkan->compile_binding(*static_cast<ResourceCopyOperation*>(cmd))) {
			inst.op = Op::VulkanBinding;
			inst.operand = (uint32_t)vulkan->bindings.size() - 1;
		}
	}
	plan_draws();
	if (!vulkan)
		return;
	// Only leaf programs can take a pipeline directly. A nested command may
	// query the current shader or dispatch through the compatibility context.
	vulkan->dispatch_only = std::ranges::all_of(code, [](const Instruction &inst) {
		switch (inst.op) {
		case Op::BranchFalse:
		case Op::Jump:
		case Op::Assign:
		case Op::Parameter:
		case Op::VulkanBinding:
			return true;
		case Op::Draw:
			return static_cast<DrawCommand*>(inst.command)->type == DrawCommandType::DISPATCH;
		default:
			return dynamic_cast<ConstantAssignmentBatch*>(inst.command)
				|| dynamic_cast<ShaderResourceBindBatch*>(inst.command);
		}
	});
}

bool CommandProgram::VulkanCommands::compile_binding(ResourceCopyOperation &copy)
{
	using Type = ResourceCopyTargetType;
	using Mode = ResourceCopyTargetEvaluationMode;
	const auto &dst = copy.dst;
	const auto *source = copy.src.StaticCustomResource();
	const bool clear = copy.src.type == Type::EMPTY;
	Dx12ShaderStage stage;
	if (dst.slot_expression || dst.slot_filter || dst.evaluation_mode != Mode::RESOURCE ||
			!Dx12ShaderStageFromType(dst.shader_type, &stage))
		return false;
	if (!clear && (copy.src.type != Type::CUSTOM_RESOURCE || !source ||
			source->override_type == CustomResourceType::VIDEO || copy.src.forbid_view_cache))
		return false;

	Binding::Kind kind;
	if (!clear && dst.type == Type::CONSTANT_BUFFER && copy.options == ResourceCopyOptions::REFERENCE &&
			copy.src.evaluation_mode == Mode::RESOURCE_REGION) {
		kind = Binding::Region;
	} else if (!clear && dst.type == Type::CONSTANT_BUFFER && copy.options == ResourceCopyOptions::COPY &&
			copy.src.evaluation_mode == Mode::RESOURCE) {
		kind = Binding::Snapshot;
	} else {
		if (!clear && (copy.options != ResourceCopyOptions::REFERENCE || copy.src.evaluation_mode != Mode::RESOURCE))
			return false;
		if (dst.type == Type::SHADER_RESOURCE)
			kind = Binding::Srv;
		else if (dst.type == Type::UNORDERED_ACCESS_VIEW && stage == DX12_STAGE_CS)
			kind = Binding::ComputeUav;
		else if (dst.type == Type::CONSTANT_BUFFER)
			kind = Binding::Constant;
		else
			return false;
	}
	bindings.push_back({source, stage, kind, dst.slot});
	return true;
}

bool CommandProgram::VulkanCommands::Binding::apply(ResourceCopyOperation &copy, CommandListState *state) const
{
	auto *context = state->shim;
	if (kind == Srv || kind == ComputeUav) {
		auto *view = source ? borrow_reference_view(copy, *source, state) : nullptr;
		if (source && !view)
			return false;
		if (kind == Srv) {
			const auto resolved = copy.dst.ResolveSlot(state);
			invalidate_resolved_slots(state, copy.dst.type, copy.dst.shader_type, resolved);
			auto *srv = static_cast<ID3D11ShaderResourceView*>(view);
			context->SetShaderResources(stage, resolved, 1, &srv);
		} else {
			// An output can also remove overlapping inputs in other stages.
			invalidate_resolved_resources(state);
			auto *uav = static_cast<ID3D11UnorderedAccessView*>(view);
			context->SetComputeUavs(slot, 1, &uav);
		}
	} else {
		if (source && (!live_resource(*source, state) ||
				ShimResourceOf(source->resource)->dimension != D3D11_RESOURCE_DIMENSION_BUFFER))
			return false;
		ID3D11Buffer *buffer = source ? static_cast<ID3D11Buffer*>(source->resource) : nullptr;
		UINT first = 0, count = 0;
		if (kind == Snapshot) {
			auto *from = static_cast<ShimBuffer*>(buffer);
			const UINT bytes = from->mDesc.ByteWidth;
			if (source->offset || source->view || bytes % 16 || bytes > D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16)
				return false;
			// Let the resource pool establish the compatible pair. The objects
			// can change on a rebind, including while profiling bypasses this plan.
			auto destination = [&]() -> ShimBuffer* {
				auto *resource = ShimResourceOf(copy.cached_resource);
				return resource && resource->dimension == D3D11_RESOURCE_DIMENSION_BUFFER
					? static_cast<ShimBuffer*>(copy.cached_resource) : nullptr;
			};
			auto *to = destination();
			if (!source_id || source_id != from->id || !to || to->id != destination_id) {
				copy.RunWithBinding(state, nullptr);
				to = destination();
				source_id = to ? from->id : 0;
				destination_id = to ? to->id : 0;
				return true;
			}
			invalidate_resolved_resources(state);
			ShimContext::CopyBuffer(to, 0, from, 0, bytes);
			Profiling::resource_full_copies++;
			buffer = to;
		} else {
			if (kind == Region) {
				const UINT offset = (UINT)copy.src.member_args[0].GetValue(state);
				const UINT size = (UINT)copy.src.member_args[1].GetValue(state);
				first = size ? offset / 16 : 0;
				count = size / 16;
			}
			invalidate_resolved_slots(state, copy.dst.type, copy.dst.shader_type, slot);
		}
		context->SetConstantBuffers(stage, slot, 1, &buffer, &first, &count);
	}
	if (source && kind != Snapshot)
		Profiling::resource_reference_copies++;
	return true;
}

void CommandProgram::compile(CommandList &list, unsigned depth, unsigned nested)
{
	for (const auto &entry : list.commands) {
		auto *cmd = entry.get();
		if (auto *branch = dynamic_cast<IfCommand*>(cmd); branch && depth < MAX_COMMAND_LIST_RECURSION) {
			const auto test = code.size();
			code.push_back({cmd, Op::BranchFalse, (uint32_t)values.size()});
			values.emplace_back(branch->expression);
			compile(*(list.post ? branch->true_commands_post : branch->true_commands_pre), depth + 1, nested);
			auto &alternate = *(list.post ? branch->false_commands_post : branch->false_commands_pre);
			if (alternate.commands.empty()) {
				code[test].target = (uint32_t)code.size();
			} else {
				const auto jump = code.size();
				code.push_back({nullptr, Op::Jump});
				code[test].target = (uint32_t)code.size();
				compile(alternate, depth + 1, nested);
				code[jump].target = (uint32_t)code.size();
			}
			continue;
		}
		if (auto *run = dynamic_cast<RunExplicitCommandList*>(cmd)) {
			auto &section = *run->command_list_section;
			if (!list.post || run->run_pre_and_post_together)
				compile_call(section.command_list, list.post, depth, nested);
			if (list.post || run->run_pre_and_post_together)
				compile_call(section.post_command_list, list.post, depth, nested);
			continue;
		}
		if (auto *link = dynamic_cast<RunLinkedCommandList*>(cmd); link && !link->scoped()) {
			code.push_back({cmd, Op::Link, (uint32_t)calls.size()});
			calls.push_back(link->link);
			continue;
		}
		if (auto *variable = dynamic_cast<VariableAssignment*>(cmd)) {
			code.push_back({cmd, Op::Assign, (uint32_t)values.size()});
			values.emplace_back(variable->expression);
			continue;
		}
		if (auto *param = dynamic_cast<ParamOverride*>(cmd)) {
			code.push_back({cmd, Op::Parameter, (uint32_t)values.size()});
			values.emplace_back(param->expression);
			continue;
		}
		code.push_back({cmd, cmd->leaves_bindings_alone ? Op::Execute :
				cmd->binds_known_slots ? Op::Bind : Op::ExecuteWithChanges});
	}
}

// Count both arms and all nested calls. A cycle exhausts the budget.
// Inlined commands cannot re-enter the interpreter or query a bound shader.
static bool inline_commands(CommandList &list, bool post, unsigned &remaining)
{
	if (list.runtime_populated || list.post != post || list.commands.size() > remaining)
		return false;
	remaining -= (unsigned)list.commands.size();
	for (auto &entry : list.commands) {
		auto *command = entry.get();
		if (auto *branch = dynamic_cast<IfCommand*>(command)) {
			if (!expression_is_stateless(branch->expression.evaluatable.get(), ExpressionInputs::Draw) ||
					!inline_commands(*(post ? branch->true_commands_post : branch->true_commands_pre), post, remaining) ||
					!inline_commands(*(post ? branch->false_commands_post : branch->false_commands_pre), post, remaining))
				return false;
		} else if (auto *run = dynamic_cast<RunExplicitCommandList*>(command)) {
			auto &section = *run->command_list_section;
			if (run->run_pre_and_post_together ||
					!inline_commands(post ? section.post_command_list : section.command_list, post, remaining))
				return false;
		} else if (auto *assignment = dynamic_cast<AssignmentCommand*>(command)) {
			if ((!dynamic_cast<VariableAssignment*>(assignment) && !dynamic_cast<ParamOverride*>(assignment)) ||
					!expression_is_stateless(assignment->expression.evaluatable.get(), ExpressionInputs::Draw))
				return false;
		} else if (!dynamic_cast<ConstantAssignmentBatch*>(command)) {
			return false;
		}
	}
	return true;
}

void CommandProgram::compile_call(CommandList &target, bool post, unsigned depth, unsigned nested)
{
	constexpr unsigned inline_budget = 24;
	unsigned remaining = inline_budget;
	if (nested || (depth + inline_budget < MAX_COMMAND_LIST_RECURSION && inline_commands(target, post, remaining))) {
		inline_depth = max(inline_depth, nested + 1);
		compile(target, depth, nested + 1);
		return;
	}
	code.push_back({nullptr, Op::Call, (uint32_t)calls.size()});
	calls.push_back(&target);
}

// A runtime redirect or ShaderRegex relink can change the destination program.
void CommandProgram::call(CommandList &list, CommandListState *state, bool recursive)
{
	auto *target = list.ResolveCommandList();
	if (target->commands.empty())
		return;
	const bool saved_post = state->post;
	if (recursive)
		state->post = list.post;
	if ((!target->material_scope() || state->pixel_slots) && target->program && target->program->can_run(*target, *state)) {
		state->recursion += recursive;
		target->program->execute(state);
		state->recursion -= recursive;
	} else {
		_RunCommandList(target, state, recursive);
	}
	state->post = saved_post;
}

bool CommandProgram::CachePlan::track(CommandListEvaluatable *node)
{
	auto *operand = node->as_operand;
	if (!operand) {
		auto *op = dynamic_cast<CommandListOperator*>(node);
		return op && is_deterministic_operator(op) && (!op->lhs || track(op->lhs.get())) && track(op->rhs.get());
	}
	if (operand->type == ParamOverrideType::VALUE)
		return true;
	if (operand->type != ParamOverrideType::INI_PARAM &&
			(operand->type != ParamOverrideType::VARIABLE || !expression_is_stateless(operand)))
		return false;

	for (auto &input : inputs) {
		if (!input) {
			input = operand;
			return true;
		}
		if (input->type != operand->type)
			continue;
		if (input->type == ParamOverrideType::VARIABLE ? input->var_ftarget == operand->var_ftarget :
				input->param_idx == operand->param_idx && input->param_component == operand->param_component)
			return true;
	}
	return false;
}

bool CommandProgram::Path::track(CommandListEvaluatable *node, uint32_t &mask, const std::vector<Input> &writes)
{
	auto *operand = node->as_operand;
	if (!operand) {
		auto *op = dynamic_cast<CommandListOperator*>(node);
		return op && is_deterministic_operator(op) && (!op->lhs || track(op->lhs.get(), mask, writes))
			&& track(op->rhs.get(), mask, writes);
	}
	if (operand->type == ParamOverrideType::VALUE)
		return true;
	Input input{};
	if (operand->type == ParamOverrideType::VARIABLE)
		input.variable = operand->var_ftarget;
	else if (operand->type == ParamOverrideType::INI_PARAM)
		input = { nullptr, operand->param_idx, operand->param_component };
	else
		return false;
	if (std::ranges::find(writes, input) != writes.end())
		return false;

	const size_t index = std::ranges::find(inputs, input) - inputs.begin();
	if (index == max_inputs)
		return false;
	if (index == inputs.size())
		inputs.push_back(input);
	mask |= 1u << index;
	return true;
}

// Decisions can be made before the writes only until a condition reads a
// destination written earlier in the region. Each bit names a local PC.
size_t CommandProgram::plan_path(uint32_t start)
{
	Path path;
	std::vector<Path::Input> writes;
	unsigned tests = 0;
	for (size_t pc = start; pc < code.size() && pc - start < 64; ++pc) {
		const auto &inst = code[pc];
		if (inst.batch)
			break;
		uint32_t mask = 0;
		if (inst.op == Op::BranchFalse) {
			const size_t previous = path.inputs.size();
			if (!path.track(values[inst.operand].expression->evaluatable.get(), mask, writes)) {
				path.inputs.resize(previous);
				break;
			}
			++tests;
		} else if (inst.op == Op::Assign || inst.op == Op::Parameter) {
			if (!expression_is_stateless(values[inst.operand].expression->evaluatable.get(), ExpressionInputs::Draw))
				break;
			if (inst.op == Op::Assign)
				writes.push_back({ &static_cast<VariableAssignment*>(inst.command)->var->fval });
			else {
				auto &param = *static_cast<ParamOverride*>(inst.command);
				writes.push_back({ nullptr, param.param_idx, param.param_component });
			}
		} else if (inst.op == Op::Execute) {
			auto *batch = dynamic_cast<ConstantAssignmentBatch*>(inst.command);
			if (!batch)
				break;
			for (auto &item : batch->assignments)
				writes.push_back(item.var ? Path::Input{ &item.var->fval } :
					Path::Input{ nullptr, item.param_idx, item.param_component });
		} else if (inst.op != Op::Jump) {
			break;
		}
		path.dependencies.push_back(mask);
	}
	if (tests < 3 || path.inputs.empty())
		return 1;
	static std::atomic<uint64_t> next_id{1};
	path.id = next_id.fetch_add(1, std::memory_order_relaxed);
	code[start].op = Op::Path;
	code[start].cache = (uint16_t)(paths.size() + 1);
	paths.push_back(std::move(path));
	return paths.back().dependencies.size();
}

static unsigned expression_control()
{
	// Rounding and denormal modes affect arithmetic, sticky exception flags do not.
	return _mm_getcsr() & ~_MM_EXCEPT_MASK;
}

uint32_t CommandProgram::Path::run(const CommandProgram &program, uint32_t start, CommandListState *state) const
{
	struct Route {
		uint64_t id, tests, taken, writes;
		unsigned control, used, next;
		UINT snapshot[max_inputs];
	};
	struct Pair {
		Route routes[2];
		unsigned last;
	};
	static thread_local Pair slots[64]{};
	auto &slot = slots[id % std::size(slots)];
	const unsigned control = expression_control();
	UINT current[max_inputs];
	for (size_t i = 0; i < inputs.size(); ++i)
		current[i] = inputs[i].bits();

	auto changes = [&](const Route &route) {
		if (route.id != id || route.control != control)
			return ~0u;
		return CommandSimd::differences(current, route.snapshot, (unsigned)inputs.size()) & route.used;
	};
	auto &last = slot.routes[slot.last];
	const unsigned changed = changes(last);
	if (changed) {
		slot.last ^= 1;
		auto &route = slot.routes[slot.last];
		if (changes(route)) {
			route.id = id;
			route.control = control;
			route.tests = route.taken = route.writes = route.used = 0;
			std::copy_n(current, inputs.size(), route.snapshot);
			uint32_t pc = start;
			while (pc - start < dependencies.size()) {
				const unsigned index = pc - start;
				const auto &inst = program.code[pc++];
				const uint64_t bit = 1ull << index;
				if (inst.op == Op::Jump) {
					pc = inst.target;
				} else if (inst.op == Op::BranchFalse || inst.op == Op::CachedBranch || inst.op == Op::Path) {
					const auto mask = dependencies[index];
					route.used |= mask;
					route.tests |= bit;
					const bool taken = (last.tests & bit) && !(mask & changed) && last.id == id && last.control == control
						? (last.taken & bit) != 0 : program.values[inst.operand].evaluate(state) != 0;
					if (taken)
						route.taken |= bit;
					else
						pc = inst.target;
				} else {
					route.writes |= bit;
				}
			}
			route.next = pc;
		}
	}
	const auto &route = slot.routes[slot.last];
	for (auto writes = route.writes; writes; writes &= writes - 1) {
		auto &inst = program.code[start + std::countr_zero(writes)];
		if (inst.op == Op::Execute)
			inst.command->run(state);
		else
			program.assign(inst, state);
	}
	return route.next;
}

// Follow only false edges: on a match the complete original body still runs,
// including a fall-through into another independent if.
void CommandProgram::plan_selections()
{
	for (uint32_t start = 0; start < code.size() && selections.size() < UINT16_MAX; ++start) {
		if (code[start].op != Op::BranchFalse || code[start].batch)
			continue;
		Selection selection{};
		uint32_t pc = start;
		unsigned low = UINT_MAX, high = 0, count = 0;
		while (pc < code.size() && count < 256) {
			const auto &inst = code[pc];
			if (inst.op != Op::BranchFalse || inst.batch)
				break;
			const auto &value = values[inst.operand];
			if (!value.operation || value.operation->fast_op != FAST_OP_EQUAL || !value.right)
				break;
			const auto &steps = value.expression->steps;
			if (steps[1].kind != ExpressionStep::Kind::VARIABLE || steps[0].kind != ExpressionStep::Kind::VALUE ||
					(count && value.left != selection.variable))
				break;
			const float key = *value.right;
			if (!(key >= 0 && key <= 65535) || std::bit_cast<UINT>(float((unsigned)key)) != std::bit_cast<UINT>(key))
				break;
			selection.variable = value.left;
			low = min(low, (unsigned)key);
			high = max(high, (unsigned)key);
			pc = inst.target;
			++count;
		}
		if (count < 4 || high - low >= count * 2)
			continue;
		selection.first = low;
		selection.fallback = pc;
		selection.targets.resize(high - low + 1, pc);
		for (uint32_t test = start; test != pc; test = code[test].target) {
			auto &target = selection.targets[(unsigned)*values[code[test].operand].right - low];
			if (target == pc)
				target = test + 1;
		}
		code[start].op = Op::Select;
		code[start].cache = (uint16_t)(selections.size() + 1);
		selections.push_back(std::move(selection));
		start = pc - 1;
	}
}

void CommandProgram::plan_caches()
{
	plan_selections();
	for (uint32_t pc = 0; pc < code.size() && paths.size() < UINT16_MAX;) {
		if (code[pc].op == Op::BranchFalse && !code[pc].batch)
			pc += (uint32_t)plan_path(pc);
		else
			++pc;
	}
	// A new program can reuse the previous program's address after F10 or a ShaderRegex relink.
	static std::atomic<uint64_t> next_id{1};
	for (uint32_t start = 0; start < code.size() && caches.size() < UINT16_MAX; ++start) {
		auto &first = code[start];
		if (first.cache || first.batch || (first.op != Op::BranchFalse && first.op != Op::Assign && first.op != Op::Parameter))
			continue;
		const auto &value = values[first.operand];
		// A load or a single fast operator is cheaper than a lookup on its own.
		const bool simple = value.expression->steps.empty() || (value.operation && value.operation->fast_op != FAST_OP_NONE);
		if (simple && first.op != Op::BranchFalse)
			continue;
		CachePlan plan;
		if (!plan.track(value.expression->evaluatable.get()))
			continue;

		// Follow nested tests or the false edges of an else-if chain. Only tests
		// with this plan's index can be traversed without executing a command.
		const auto index = static_cast<uint16_t>(caches.size() + 1);
		if (first.op == Op::BranchFalse) {
			uint32_t pc = start;
			for (;;) {
				const auto next = pc + 1 < code.size() && code[pc + 1].op == Op::BranchFalse ? pc + 1 : code[pc].target;
				if (next >= code.size())
					break;
				auto &test = code[next];
				if (test.op != Op::BranchFalse || test.cache || test.batch)
					break;
				CachePlan extended = plan;
				if (!extended.track(values[test.operand].expression->evaluatable.get()))
					break;
				plan = extended;
				test.cache = index;
				pc = next;
			}
			// CachePlan accepts only constants, globals and IniParams. If these
			// tests can reach the end, they can run before a draw state exists.
			if (!start && code[pc].target == code.size())
				guarded = true;
			if (simple && pc == start)
				continue;
			first.op = Op::CachedBranch;
		}
		first.cache = index;
		plan.id = next_id.fetch_add(1, std::memory_order_relaxed);
		caches.push_back(plan);
	}
}

CommandProgram::CachePlan::Slot &CommandProgram::CachePlan::lookup(bool &hit) const
{
	// Programs can run on multiple contexts. Keep results thread-local and
	// compare exact bits: INI's === distinguishes signed zeros and NaN payloads.
	static thread_local Slot slots[256]{};
	auto &slot = slots[id % std::size(slots)];
	const unsigned control = expression_control();
	hit = slot.id == id && slot.control == control;
	for (size_t i = 0; i < inputs.size() && inputs[i]; ++i) {
		const auto &input = *inputs[i];
		const float current = input.type == ParamOverrideType::VARIABLE ? *input.var_ftarget :
			G->iniParams[input.param_idx].*input.param_component;
		const auto bits = std::bit_cast<UINT>(current);
		hit &= slot.inputs[i] == bits;
		slot.inputs[i] = bits;
	}
	slot.id = id;
	slot.control = control;
	return slot;
}

float CommandProgram::assignment_value(const Instruction &inst, CommandListState *state) const
{
	if (!inst.cache)
		return values[inst.operand].evaluate(state);
	bool hit;
	auto &slot = caches[inst.cache - 1].lookup(hit);
	if (!hit)
		slot.value = values[inst.operand].evaluate(state);
	return slot.value;
}

uint32_t CommandProgram::branch(uint32_t pc, CommandListState *state, HackerDevice *device) const
{
	const uint16_t index = code[pc].cache;
	if (!index)
		return values[code[pc].operand].evaluate(state, device) ? pc + 1 : code[pc].target;
	bool hit;
	auto &slot = caches[index - 1].lookup(hit);
	if (!hit) {
		do {
			const auto &test = code[pc];
			pc = values[test.operand].evaluate(state, device) ? pc + 1 : test.target;
		} while (pc < code.size() && code[pc].op == Op::BranchFalse && code[pc].cache == index);
		slot.next = pc;
	}
	return slot.next;
}

static bool indexed_draw(DrawCommandType type)
{
	return type == DrawCommandType::DRAW_INDEXED || type == DrawCommandType::DRAW_INDEXED_INSTANCED;
}

bool CommandProgram::DrawBatch::track(CommandListEvaluatable *node)
{
	if (auto *op = dynamic_cast<CommandListOperator*>(node))
		return is_deterministic_operator(op) && (!op->lhs || track(op->lhs.get())) && track(op->rhs.get());

	auto *operand = node->as_operand;
	if (!operand || !expression_is_stateless(operand, ExpressionInputs::Draw))
		return false;
	if (operand->type == ParamOverrideType::VALUE)
		return true;
	// The same instance count and offsets often occur in every draw.
	if (operand->type != ParamOverrideType::VARIABLE && operand->type != ParamOverrideType::INI_PARAM)
		for (auto &input : inputs)
			if (input.operand->type == operand->type)
				return true;
	inputs.push_back({operand});
	return true;
}

void CommandProgram::plan_draws()
{
	if (std::ranges::count(code, Op::Draw, &Instruction::op) < 2)
		return;
	for (uint32_t pc = 0; pc < code.size();) {
		if (code[pc].op != Op::Draw && code[pc].op != Op::BranchFalse) {
			++pc;
			continue;
		}
		const uint32_t start = pc;
		DrawBatch batch;
		unsigned draws = 0;
		for (; pc < code.size(); ++pc) {
			const auto &inst = code[pc];
			if (inst.op == Op::Jump)
				continue;
			if (inst.op != Op::Draw && inst.op != Op::BranchFalse)
				break;
			const auto before = batch.inputs.size();
			if (inst.op == Op::BranchFalse) {
				if (batch.track(values[inst.operand].expression->evaluatable.get()))
					continue;
				batch.inputs.resize(before);
				break;
			}
			const auto &draw = *static_cast<DrawCommand*>(inst.command);
			if (draw.type == DrawCommandType::DISPATCH || (draws && batch.indexed != indexed_draw(draw.type)))
				break;
			if (!std::ranges::all_of(draw.args, [&](const CommandListExpression &arg) {
					return !arg.evaluatable || batch.track(arg.evaluatable.get());
				})) {
				batch.inputs.resize(before);
				break;
			}
			batch.indexed = indexed_draw(draw.type);
			++draws;
		}
		if (draws > 1) {
			batch.end = pc;
			batch.draws.reserve(draws);
			batches.push_back(std::move(batch));
			code[start].batch = (uint32_t)batches.size();
		}
		if (pc == start)
			++pc;
	}
}

ModDraw CommandProgram::arguments(const Instruction &instruction, CommandListState *state) const
{
	const auto type = static_cast<DrawCommand*>(instruction.command)->type;
	const bool instanced = type == DrawCommandType::DRAW_INSTANCED || type == DrawCommandType::DRAW_INDEXED_INSTANCED;
	const Value *arg = values.data() + instruction.operand;
	auto next = [&] { return (INT)(arg++)->evaluate(state); };
	return {(UINT)next(), instanced ? (UINT)next() : 1u, (UINT)next(),
		indexed_draw(type) ? next() : 0, instanced ? (UINT)next() : 0u};
}

void CommandProgram::draw(const Instruction &instruction, CommandListState *state, ShimShader *compute) const
{
	auto &draw = *static_cast<DrawCommand*>(instruction.command);
	if (!vulkan && (!state->shim || !Dx12InDrawScope() || Dx12InSkinDispatch())) {
		draw.run(state);
		return;
	}
	if (!prepare_draw(draw, state))
		return;
	const auto &bindings = *state->shim->mState;
	if (draw.type == DrawCommandType::DISPATCH) {
		const Value *arg = values.data() + instruction.operand;
		const UINT x = (INT)arg[0].evaluate(state);
		const UINT y = (INT)arg[1].evaluate(state);
		const UINT z = (INT)arg[2].evaluate(state);
		VkShimDispatch(bindings, compute ? compute : ShimShaderOf(bindings.stages[DX12_STAGE_CS].shader), x, y, z);
		return;
	}
	const auto args = arguments(instruction, state);
	if (!vulkan)
		Dx12ScopeDraw(indexed_draw(draw.type), args.count, args.instances, args.start, args.base_vertex, args.start_instance);
	else if (VkInDrawScope())
		VkScopeDraw(indexed_draw(draw.type), {&args, 1});
	else
		VkShimDraw(bindings, indexed_draw(draw.type), args.count, args.instances, args.start, args.base_vertex, args.start_instance);
	if (state->resolved_count)
		invalidate_resolved_resources(state);
}

// Only the draw scope under the shim lock uses this cache. The bindings are
// resolved for each invocation, even when the control flow and arguments match.
bool CommandProgram::try_draw_batch(const Instruction &instruction,
		size_t &next, CommandListState *state) const
{
	if (vulkan) {
		if (!VkInDrawScope() || state->shim->mState->stages[DX12_STAGE_VS].shader ||
				state->shim->mState->stages[DX12_STAGE_PS].shader)
			return false;
	} else if (!state->shim || !state->input_layout_overrides.empty() || !Dx12CanBatchDraws()) {
		return false;
	}
	if (MaterialCallbacksPending())
		return false;
	auto &batch = batches[instruction.batch - 1];
	const unsigned control = expression_control();
	bool changed = !batch.next || batch.control != control;
	for (auto &input : batch.inputs) {
		const UINT bits = std::bit_cast<UINT>(input.operand->evaluate(state));
		changed |= input.bits != bits;
		input.bits = bits;
	}
	if (changed) {
		batch.control = control;
		batch.draws.clear();
		uint32_t pc = (uint32_t)next - 1;
		while (pc < batch.end) {
			const auto &inst = code[pc++];
			if (inst.op == Op::Draw) {
				if (batch.draws.empty())
					batch.first = static_cast<DrawCommand*>(inst.command);
				batch.draws.push_back(arguments(inst, state));
			} else if (inst.op == Op::Jump || !values[inst.operand].evaluate(state)) {
				pc = inst.target;
			}
		}
		batch.next = pc;
	}
	if (!batch.draws.empty()) {
		begin_binding_changes(state);
		if (prepare_draw(*batch.first, state)) {
			if (!state->input_layout_overrides.empty() || state->update_params) {
				// A failed layout lookup or parameter upload is retried at the next draw.
				for (auto &args : batch.draws)
					if (&args == batch.draws.data() || prepare_draw(*batch.first, state))
						Dx12ScopeDraw(batch.indexed, args.count, args.instances, args.start, args.base_vertex, args.start_instance);
			} else {
				Profiling::injected_draw_calls += (unsigned)batch.draws.size() - 1;
				if (vulkan)
					VkScopeDraw(batch.indexed, batch.draws);
				else
					Dx12ScopeDrawBatch(batch.indexed, batch.draws);
			}
		}
		forget_command_bindings(state);
	}
	next = batch.next;
	return true;
}

void CommandProgram::VulkanCommands::run_compute(RunCustomShaderCommand &cmd, CommandListState *state)
{
	auto *shader = cmd.custom_shader;
	if (!shader->compute_only || !shader->dxc_added || save_shader_outputs(*shader, state->shim)) {
		run_with_binding_changes(&cmd, state);
		return;
	}
	begin_binding_changes(state);
	auto *body = shader->command_list.ResolveCommandList();
	const bool direct = body->program && body->program->vulkan && body->program->vulkan->dispatch_only && !body->post &&
		shader->post_command_list.ResolveCommandList()->commands.empty() &&
		state->recursion + int(body->program->inline_depth) < MAX_COMMAND_LIST_RECURSION;
	run_compute_shader(*shader, state, direct ? body->program.get() : nullptr);
	forget_command_bindings(state);
}

void CommandProgram::VulkanCommands::bind(const Instruction &instruction, CommandListState *state) const
{
	auto *cmd = instruction.command;
	auto &copy = *static_cast<ResourceCopyOperation*>(cmd);
	if (!copy.binds_known_slots)
		begin_binding_changes(state);
	else if (state->active_check_texture_bindings)
		forget_active_check_texture_bindings(state, cmd);
	if (!bindings[instruction.operand].apply(copy, state))
		copy.RunWithBinding(state, nullptr);
	if (copy.binds_known_slots)
		forget_written_slots(cmd, state);
	else
		forget_command_bindings(state);
}

inline void CommandProgram::assign(const Instruction &instruction, CommandListState *state) const
{
	auto *cmd = instruction.command;
	if (instruction.op == Op::Assign) {
		auto &var = *static_cast<VariableAssignment*>(cmd)->var;
		const float old = var.fval;
		LogVariableWrite(&var.fval);
		var.fval = assignment_value(instruction, state);
		if ((var.flags & VariableFlags::PERSIST) && var.fval != old)
			G->user_config_dirty = true;
	} else {
		auto &param = *static_cast<ParamOverride*>(cmd);
		auto &dest = G->iniParams[param.param_idx].*param.param_component;
		const float old = dest;
		dest = assignment_value(instruction, state);
		state->update_params |= dest != old;
	}
}

void CommandProgram::execute(CommandListState *state, ShimShader *compute) const
{
	for (size_t pc = 0; pc < code.size() && !state->aborted;) {
		const auto &instruction = code[pc++];
		if (instruction.batch && try_draw_batch(instruction, pc, state))
			continue;
		auto *cmd = instruction.command;
		switch (instruction.op) {
		case Op::Select: {
			const auto &selection = selections[instruction.cache - 1];
			const float key = *selection.variable;
			pc = selection.fallback;
			if (key >= 0 && key <= 65535) {
				const unsigned index = (unsigned)key - selection.first;
				if (index < selection.targets.size() && float((unsigned)key) == key)
					pc = selection.targets[index];
			}
			break;
		}
		case Op::CachedBranch:
			pc = branch(static_cast<uint32_t>(pc - 1), state);
			break;
		case Op::BranchFalse:
			if (!values[instruction.operand].evaluate(state))
				pc = instruction.target;
			break;
		case Op::Jump:
			pc = instruction.target;
			break;
		case Op::Call:
		case Op::Link:
			call(*calls[instruction.operand], state, instruction.op == Op::Call);
			break;
		case Op::VulkanCompute:
			VulkanCommands::run_compute(*static_cast<RunCustomShaderCommand*>(cmd), state);
			break;
		case Op::Assign:
		case Op::Parameter:
			assign(instruction, state);
			break;
		case Op::Path:
			pc = paths[instruction.cache - 1].run(*this, (uint32_t)pc - 1, state);
			break;
		case Op::Draw:
			begin_binding_changes(state);
			draw(instruction, state, compute);
			forget_command_bindings(state);
			break;
		case Op::VulkanBinding:
			vulkan->bind(instruction, state);
			break;
		case Op::Bind:
			run_binding(cmd, state);
			break;
		case Op::Execute:
			cmd->run(state);
			break;
		case Op::ExecuteWithChanges:
			run_with_binding_changes(cmd, state);
			break;
		}
	}
}

bool ResourceCopyOperation::TryBindReference(CommandListState *state, DeferredBinding *deferred)
{
	using Type = ResourceCopyTargetType;
	const auto &source = *fixed_source;
	ResourceCopyInfo binding;
	switch (dst.type) {
	case Type::VERTEX_BUFFER:
	case Type::INDEX_BUFFER:
	case Type::CONSTANT_BUFFER: {
		if (!live_resource(source, state) || source.view ||
				(dst.type == Type::VERTEX_BUFFER && !source.stride) ||
				(dst.type == Type::CONSTANT_BUFFER && source.offset) ||
				(dst.type == Type::INDEX_BUFFER && source.format == DXGI_FORMAT_UNKNOWN))
			return false;
		D3D11_RESOURCE_DIMENSION dimension;
		if (state->shim)
			dimension = ShimResourceOf(source.resource)->dimension;
		else
			source.resource->GetType(&dimension);
		if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
			return false;
		binding = ResourceCopyInfo(source.resource, nullptr, source.stride, source.offset, source.format);
		break;
	}
	case Type::SHADER_RESOURCE:
	case Type::UNORDERED_ACCESS_VIEW:
		binding.view = borrow_reference_view(*this, source, state);
		if (!binding.view)
			return false;
		break;
	default:
		return false;
	}

	Profiling::resource_reference_copies++;
	SetOrDeferResource(state, dst, binding, deferred);
	return true;
}

void ResourceCopyOperation::RunWithBinding(CommandListState *state, DeferredBinding *deferred)
{
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_COPY);
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	if (src.type == ResourceCopyTargetType::EMPTY) {
		SetOrDeferResource(state, dst, ResourceCopyInfo(), deferred);
		return;
	}
	if (fixed_source && !G->analyse_frame && gLogVerbosity < LogVerbosity::DEBUG && TryBindReference(state, deferred))
		return;

	std::unique_ptr<SRWLOCK, decltype(&ReleaseSRWLockExclusive)> residency(nullptr, ReleaseSRWLockExclusive);
	if (auto *source = src.StaticCustomResource(); source && source->IsShaderCopySource()) {
		AcquireSRWLockExclusive(&source->file_buffer_mutex);
		residency.reset(&source->file_buffer_mutex);
	}
	ResourceCopyInfo src_info;
	src_info.resource = src.GetResource(state, &src_info, (options & ResourceCopyOptions::REFERENCE) ? &dst : nullptr);
	if (!src_info.resource && G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Result("source_unavailable");
	CopyResolvedSource(state, src_info, deferred);
}

void ResourceCopyOperation::CopyResolvedSource(CommandListState *state, const ResourceCopyInfo &src_info, DeferredBinding *deferred)
{
	// The D3D12 upload buffer proxy follows the current draw. Snapshot its
	// contents for later draws, but keep descriptor-only references intact
	// so the mod can restore the original binding within this draw.
	const ResourceCopyOptions ini_options = options;
	const bool copy_constants = dx12_shim && src_info.resource && (options & ResourceCopyOptions::REFERENCE)
		&& src.type == ResourceCopyTargetType::CONSTANT_BUFFER
		&& (dst.type == ResourceCopyTargetType::CUSTOM_RESOURCE || dst.type == ResourceCopyTargetType::POOL)
		&& Dx12ShimGameConstants(src_info.resource) == ShimGameConstants::Upload;
	if (copy_constants)
		options = (ResourceCopyOptions)(((int)options & ~(int)ResourceCopyOptions::REFERENCE) | (int)ResourceCopyOptions::COPY);

	switch (dst.type)
	{
	case ResourceCopyTargetType::POOL:
		CopyResourceToPool(state, src_info, deferred);
		break;

	default:
		CopyResourceToResource(state, src_info, deferred);
		break;
	}

	if (copy_constants)
		options = ini_options;

	if (src_info.view)
		src_info.view->Release();

	if (src_info.resource)
		src_info.resource->Release();
}

#pragma endregion ResourceCopyOperation


#pragma region ShaderResourceBatches

static void BindCommandListSrvs(CommandListState *state, wchar_t shader_type, UINT first, UINT count,
	ID3D11ShaderResourceView *const *views, const bool *assigned)
{
	Dx12ShaderStage stage;
	if (state->shim && Dx12ShaderStageFromType(shader_type, &stage)) {
		state->shim->SetShaderResources(stage, first, count, views);
		return;
	}
	if (state->slot_cache) {
		state->slot_cache->SetShaderResources(state->mOrigContext1, shader_type, first, count, views);
		if (shader_type == L'p' && material_effects)
			state->mHackerContext->UpdateMaterialBindings(state, first, count, views);
	} else
		SetShaderResourcesBatch(state->mOrigContext1, shader_type, first, count, views);
	for (UINT i = 0; i < count; ++i)
		if (!assigned || assigned[i])
			state->mHackerContext->NoteCommandListSrv(shader_type, first + i, views[i] != nullptr);
}

bool ShaderResourceBindBatch::TryBindReferences(CommandListState *state, unsigned first)
{
	// Validate the whole range before binding. Each view stays owned by its
	// source or operation until SetShaderResources takes the context's reference.
	ID3D11ShaderResourceView *views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
	for (const auto &op : operations) {
		auto *view = borrow_reference_view(*op, *op->fixed_source, state);
		if (!view)
			return false;
		views[op->dst.slot - first_slot] = static_cast<ID3D11ShaderResourceView*>(view);
	}
	Profiling::resource_reference_copies += (unsigned)operations.size();
	BindCommandListSrvs(state, shader_type, first, count, views);
	invalidate_resolved_slots(state, ResourceCopyTargetType::SHADER_RESOURCE, shader_type, first, count);
	return true;
}

void ShaderResourceBindBatch::run(CommandListState *state)
{
	auto *trace = G->analyse_frame ? DesktopAnalysis::commands : nullptr;
	const unsigned first = state->resolve_srv_range(shader_type, first_slot, count);
	// Writing a skipped unless_null slot back would turn an inherited game
	// binding into an explicit override on the shim.
	if (first == UINT_MAX || (prefetch_current_bindings && state->pixel_slots && shader_type == L'p')) {
		for (auto &op : operations) {
			DesktopAnalysis::CommandBatch::Item item(trace, op->ini_line, state->post);
			op->run(state);
		}
		return;
	}
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_BINDINGS);
	if (fixed_references && !G->analyse_frame && !Profiling::Spike::command_detail && gLogVerbosity < LogVerbosity::DEBUG
	    && TryBindReferences(state, first))
		return;
	if (null_only && !G->analyse_frame && gLogVerbosity < LogVerbosity::DEBUG) {
		static ID3D11ShaderResourceView *const null_views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
		BindCommandListSrvs(state, shader_type, first, count, null_views);
		invalidate_resolved_slots(state, ResourceCopyTargetType::SHADER_RESOURCE, shader_type, first, count);
		return;
	}

	bool assigned[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
	ID3D11ShaderResourceView *views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];

	// Only the slots of the batch are looked at:
	memset(views, 0, count * sizeof(views[0]));

	COMMAND_LIST_LOG(state, "batched %lcs-t%u..%u {\n", shader_type, first_slot, first_slot + count - 1);

	if (prefetch_current_bindings)
		GetCommandListSrvs(state, shader_type, first, count, views);

	for (auto &op : operations) {
		DeferredBinding binding;

		DesktopAnalysis::CommandBatch::Item item(trace, op->ini_line, state->post);
		op->RunWithBinding(state, &binding);

		if (!binding.assigned)
			continue; // unless_null with a null source keeps the current binding

		// Only the view is bound to a t slot:
		if (binding.resource)
			binding.resource->Release();

		// Through BatchTarget(), not dst:
		// a folded if/elif/else chain leaves its own dst unset,
		// and the slot it drives is its branches'.
		// Reading dst here would index from slot 0:
		const auto &target = op->BatchTarget(BatchDirection::Bind);
		unsigned i = target.slot - first_slot;
		if (trace)
			trace->Bind(slot_log_name(target, first + i), "staged");
		assigned[i] = true;
		if (views[i])
			views[i]->Release();
		views[i] = (ID3D11ShaderResourceView*)binding.view;
	}

	BindCommandListSrvs(state, shader_type, first, count, views, assigned);
	invalidate_resolved_resources(state);

	for (unsigned i = 0; i < count; i++) {
		if (views[i])
			views[i]->Release();
	}

	COMMAND_LIST_LOG(state, "%s\n", "}");
}

static int srv_stage(wchar_t shader_type)
{
	switch (shader_type) {
		case L'v': return 0;
		case L'h': return 1;
		case L'd': return 2;
		case L'g': return 3;
		case L'p': return 4;
		case L'c': return 5;
	}
	return -1;
}

bool HackerContext::IsCommandListSrv(wchar_t shader_type, UINT slot) const
{
	return (mCommandListSrvSlots[srv_stage(shader_type)][slot >> 6] & (1ull << (slot & 63))) != 0;
}

void HackerContext::NoteCommandListSrv(wchar_t shader_type, UINT slot, bool bound)
{
	int stage = srv_stage(shader_type);
	if (stage < 0 || slot >= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT || dx12_shim)
		return;
	if (bound)
		mCommandListSrvSlots[stage][slot >> 6] |= 1ull << (slot & 63);
	else
		mCommandListSrvSlots[stage][slot >> 6] &= ~(1ull << (slot & 63));
}

// What is in the slot may have changed without the context knowing, so only the
// view there now decides. A buffer view is left alone, and needs no second look
// until a command list binds this slot again.
static bool unbind_texture_over_buffer(ID3D11DeviceContext1 *context, wchar_t shader_type, UINT slot, UINT64 shader_hash)
{
	ID3D11ShaderResourceView *view = NULL;
	GetShaderResourcesBatch(context, shader_type, slot, 1, &view);
	if (!view)
		return false;

	D3D11_SHADER_RESOURCE_VIEW_DESC desc;
	view->GetDesc(&desc);
	view->Release();
	if (desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFER || desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX)
		return false;

	ID3D11ShaderResourceView *no_view = NULL;
	SetShaderResourcesBatch(context, shader_type, slot, 1, &no_view);

	static std::unordered_set<UINT64> reported;
	EnterCriticalSectionPretty(&G->mShaderBindingsLock);
	const bool first = reported.insert(shader_hash * 31 + (UINT64)shader_type * 257 + slot).second;
	LeaveCriticalSection(&G->mShaderBindingsLock);
	if (first)
		LogInfo("Unbound the texture in %lcs-t%u (view dimension %d, format %d): shader %016llx declares that slot as a structured or raw buffer\n",
			shader_type, slot, desc.ViewDimension, desc.Format, shader_hash);
	return true;
}

ID3D11DeviceChild* HackerContext::RunningShader(ID3D11DeviceChild *handle)
{
	const ShaderHandleCacheEntry *entry = LookupShaderHandle(handle);

	return (entry->reload_info && entry->reload_info->replacement) ? entry->reload_info->replacement : handle;
}

bool HackerContext::GuardShaderResources(bool compute)
{
	bool changed = false;
	static const wchar_t shader_types[] = L"vhdgpc";
	ID3D11DeviceChild *const handles[6] = {
		mCurrentVertexShaderHandle.Get(), mCurrentHullShaderHandle.Get(), mCurrentDomainShaderHandle.Get(),
		mCurrentGeometryShaderHandle.Get(), mCurrentPixelShaderHandle.Get(), mCurrentComputeShaderHandle.Get(),
	};

	for (int stage = compute ? 5 : 0; stage < (compute ? 6 : 5); stage++) {
		UINT64 *bound = mCommandListSrvSlots[stage];
		if (!(bound[0] | bound[1]))
			continue;

		const UINT64 *declared = mCustomShaderSrvSlots[stage];
		UINT64 shader_hash = 0;
		if (!declared) {
			if (!handles[stage])
				continue;
			ShaderHandleCacheEntry *entry = const_cast<ShaderHandleCacheEntry*>(LookupShaderHandle(handles[stage]));
			ID3D11DeviceChild *running = RunningShader(handles[stage]);
			if (entry->buffer_srv_slots_shader != running) {
				entry->buffer_srv_slots[0] = entry->buffer_srv_slots[1] = 0;
				EnterCriticalSectionPretty(&G->mShaderBindingsLock);
				auto replaced = G->mReplacementBufferSrvSlots.find(running);
				if (replaced != G->mReplacementBufferSrvSlots.end()) {
					entry->buffer_srv_slots[0] = replaced->second[0];
					entry->buffer_srv_slots[1] = replaced->second[1];
				} else if (entry->hash_found) {
					auto it = G->mShaderBindingsCache.find(entry->hash);
					if (it != G->mShaderBindingsCache.end())
						get_buffer_srv_slots(it->second, entry->buffer_srv_slots);
				}
				LeaveCriticalSection(&G->mShaderBindingsLock);
				entry->buffer_srv_slots_shader = running;
			}
			declared = entry->buffer_srv_slots;
			shader_hash = entry->hash;
		}

		for (int word = 0; word < 2; word++) {
			UINT64 candidates = bound[word] & declared[word];
			bound[word] &= ~candidates;
			while (candidates) {
				unsigned bit = std::countr_zero(candidates);
				candidates &= candidates - 1;
				changed |= unbind_texture_over_buffer(mOrigContext1, shader_types[stage], word * 64 + bit, shader_hash);
			}
		}
	}
	if (changed) {
		mSlotCache.Reset();
		ForgetCheckTextureOverrideResults();
	}
	return changed;
}

void ShaderResourceFetchBatch::run(CommandListState *state)
{
	auto *trace = G->analyse_frame ? DesktopAnalysis::commands : nullptr;
	const unsigned first = state->resolve_srv_range(shader_type, first_slot, count);
	if (first == UINT_MAX) {
		for (auto &op : operations) {
			DesktopAnalysis::CommandBatch::Item item(trace, op->ini_line, state->post);
			op->run(state);
		}
		return;
	}
	ID3D11ShaderResourceView *views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];

	// Only the slots of the batch are looked at:
	memset(views, 0, count * sizeof(views[0]));

	COMMAND_LIST_LOG(state, "batched %lcs-t%u..%u {\n", shader_type, first_slot, first_slot + count - 1);

	GetCommandListSrvs(state, shader_type, first, count, views);

	for (auto &op : operations) {
		// Through BatchTarget(), not src,
		// for the reason the bind batch gives above:
		ID3D11ShaderResourceView *view = views[op->BatchTarget(BatchDirection::Fetch).slot - first_slot];
		ID3D11Resource *resource = NULL;

		if (view)
			view->GetResource(&resource);

		DesktopAnalysis::CommandBatch::Item item(trace, op->ini_line, state->post);
		op->RunWithSource(state, resource, view);

		if (resource)
			resource->Release();
	}

	for (unsigned i = 0; i < count; i++) {
		if (views[i])
			views[i]->Release();
	}

	COMMAND_LIST_LOG(state, "%s\n", "}");
}

// Optimiser support: merge runs of adjacent slot binds / fetches. Copy
// options don't matter: the operation still does its own copy / view
// creation, only the final XXSetShaderResources is deferred to the batch.

static bool is_batchable_bind(const ResourceCopyOperation *op)
{
	if (!op->IsBatchable())
		return false;

	// Sources must not be pipeline slots, otherwise reading them all before
	// binding any would change the meaning of e.g. a slot swap:
	return op->dst.type == ResourceCopyTargetType::SHADER_RESOURCE
		&& op->dst.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE
		&& !op->dst.slot_expression
		&& (op->src.type == ResourceCopyTargetType::CUSTOM_RESOURCE || op->src.type == ResourceCopyTargetType::EMPTY)
		&& op->src.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE;
}

static bool is_batchable_fetch(const ResourceCopyOperation *op)
{
	if (!op->IsBatchable())
		return false;

	return op->src.type == ResourceCopyTargetType::SHADER_RESOURCE
		&& op->src.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE
		&& !op->src.slot_expression
		&& op->dst.type == ResourceCopyTargetType::CUSTOM_RESOURCE
		&& op->dst.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE;
}

const ResourceCopyTarget& ResourceCopyOperation::BatchTarget(BatchDirection direction) const
{
	return direction == BatchDirection::Bind ? dst : src;
}

static bool is_batchable(const ResourceCopyOperation *op, BatchDirection direction)
{
	return direction == BatchDirection::Bind ? is_batchable_bind(op) : is_batchable_fetch(op);
}

// Every branch of a chain has to drive the slot the first branch fixed.
static bool same_batch_target(const ResourceCopyOperation *op, const ResourceCopyOperation *first,
	BatchDirection direction)
{
	const ResourceCopyTarget &target = op->BatchTarget(direction);
	const ResourceCopyTarget &fixed = first->BatchTarget(direction);

	return target.shader_type == fixed.shader_type && target.slot == fixed.slot;
}

// Every branch was checked to drive the same slot,
// so the first one speaks for the chain.
const ResourceCopyTarget& ConditionalSlotCopyOperation::BatchTarget(BatchDirection direction) const
{
	return branches[0].op->BatchTarget(direction);
}

ConditionalSlotBranch* ConditionalSlotCopyOperation::MatchingBranch(CommandListState *state)
{
	auto *trace = G->analyse_frame ? DesktopAnalysis::commands : nullptr;
	for (auto &branch : branches) {
		if (branch.condition) {
			if (trace && &branch != &branches.front())
				trace->Enter(branch.condition->ini_line, state->post);
			bool matched = branch.condition->expression.evaluate(state);
			if (trace)
				trace->Result(matched ? "true" : "false");
			if (!matched)
				continue;
		}
		if (trace && branch.op)
			trace->Enter(branch.op->ini_line, state->post);
		return branch.op ? &branch : nullptr;
	}
	return NULL;
}

void ConditionalSlotCopyOperation::RunWithBinding(CommandListState *state, DeferredBinding *deferred)
{
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_BINDINGS);
	ConditionalSlotBranch *branch = MatchingBranch(state);
	if (!branch) {
		COMMAND_LIST_LOG(state, "%S: no branch taken, keeping the current binding\n", ini_line.c_str());
		return;
	}

	branch->op->RunWithBinding(state, deferred);
}

// Fetch direction:
// ShaderResourceFetchBatch already read the slot,
// and hands its contents to whichever branch matched.
void ConditionalSlotCopyOperation::RunWithSource(CommandListState *state, ID3D11Resource *src_resource, ID3D11View *src_view)
{
	ConditionalSlotBranch *branch = MatchingBranch(state);
	if (branch)
		branch->op->RunWithSource(state, src_resource, src_view);
	else
		COMMAND_LIST_LOG(state, "%S: no branch taken\n", ini_line.c_str());
}

// Whether an expression reads pipeline state (ps-t0, ps-t0->Width, ...).
// Inside a batch the binds of the run are deferred to its end,
// so such a condition would see the bindings from before the run,
// rather than the ones the lines above it just made.
static bool expression_reads_pipeline(CommandListEvaluatable *node)
{
	if (auto operand = dynamic_cast<CommandListOperand *>(node))
		return operand->type == ParamOverrideType::TEXTURE;
	if (auto op = dynamic_cast<CommandListOperator *>(node))
		return (op->lhs && expression_reads_pipeline(op->lhs.get()))
			|| (op->rhs && expression_reads_pipeline(op->rhs.get()));
	return false;
}

// Reading what is in a resource waits for the GPU or depends on the draws of
// the game, which a boundary pass must not
static bool reads_resource_contents(ResourceCopyTargetEvaluationMode mode)
{
	using Mode = ResourceCopyTargetEvaluationMode;
	const unsigned contents = (unsigned)Mode::RESOURCE_UINT | (unsigned)Mode::RESOURCE_FLOAT
		| (unsigned)Mode::RESOURCE_REGION | (unsigned)Mode::RESOURCE_REGION_HASH
		| (unsigned)Mode::RESOURCE_SPATIAL_HASH | (unsigned)Mode::RESOURCE_HAMMING_DISTANCE
		| (unsigned)Mode::RESOURCE_FINGERPRINT_DISTANCE;
	return ((unsigned)mode & contents) != 0;
}

static bool is_frame_state_target(const ResourceCopyTarget &target)
{
	using Target = ResourceCopyTargetType;
	if (target.type != Target::EMPTY && target.type != Target::CUSTOM_RESOURCE
	    && target.type != Target::POOL && target.type != Target::VARIABLE)
		return false;
	if (reads_resource_contents(target.evaluation_mode))
		return false;
	for (const MemberArg &arg : target.member_args) {
		if (arg.resource || arg.filter || (arg.expression && !is_frame_state_expression(arg.expression->evaluatable.get())))
			return false;
	}
	return (!target.pool_dynamic_index_expression || is_frame_state_expression(target.pool_dynamic_index_expression->evaluatable.get()))
		&& !target.slot_expression && !target.range_start && !target.range_end && !target.slot_filter;
}

static bool is_frame_state_expression(const CommandListEvaluatable *node)
{
	if (!node)
		return true;
	if (auto op = dynamic_cast<const CommandListOperator *>(node))
		return is_frame_state_expression(op->lhs.get()) && is_frame_state_expression(op->rhs.get());
	auto operand = dynamic_cast<const CommandListOperand *>(node);
	if (!operand)
		return false;
	switch (operand->type) {
	case ParamOverrideType::RT_WIDTH:
	case ParamOverrideType::RT_HEIGHT:
	case ParamOverrideType::SCISSOR_LEFT:
	case ParamOverrideType::SCISSOR_TOP:
	case ParamOverrideType::SCISSOR_RIGHT:
	case ParamOverrideType::SCISSOR_BOTTOM:
	case ParamOverrideType::SHADER:
	case ParamOverrideType::RESOURCE_FILTER:
		return false;
	case ParamOverrideType::TEXTURE:
		return is_frame_state_target(operand->texture_filter_target);
	default:
		return true;
	}
}

// Judges the command itself only: commands are shared between the pre and
// post lists of a section, and those it calls into are judged on their own
static bool command_is_frame_state(CommandListCommand *command)
{
	if (auto sound = dynamic_cast<ModAudio::SoundCommand *>(command))
		return (!sound->argument || is_frame_state_expression(sound->argument->evaluatable.get())) &&
				(!sound->rate || is_frame_state_expression(sound->rate->evaluatable.get()));
	if (auto capture = dynamic_cast<CaptureMouseCommand *>(command))
		return capture->output != nullptr;
	if (auto branch = dynamic_cast<IfCommand *>(command))
		return is_frame_state_expression(branch->expression.evaluatable.get());
	if (dynamic_cast<RunExplicitCommandList *>(command) || dynamic_cast<RunLinkedCommandList *>(command)
	    || dynamic_cast<ConstantAssignmentBatch *>(command) || dynamic_cast<PresetCommand *>(command)
	    || dynamic_cast<AbortCommand *>(command))
		return true;
	if (auto assignment = dynamic_cast<AssignmentCommand *>(command)) {
		auto pool = dynamic_cast<PoolVariableOperation *>(assignment);
		return is_frame_state_expression(assignment->expression.evaluatable.get()) && (!pool || is_frame_state_target(pool->dst));
	}
	if (auto pool = dynamic_cast<PoolCopyOperation *>(command))
		return pool->src.type == ResourceCopyTargetType::EMPTY && is_frame_state_target(pool->dst);
	if (typeid(*command) == typeid(ResourceCopyOperation)) {
		auto copy = static_cast<ResourceCopyOperation *>(command);
		// Null is assigned whatever the options say, see ResourceCopyOperation::run
		if (copy->src.type == ResourceCopyTargetType::EMPTY)
			return is_frame_state_target(copy->dst);
		return is_frame_state_target(copy->src) && is_frame_state_target(copy->dst)
			&& !(copy->options & ResourceCopyOptions::COPY_MASK) && !(copy->options & ResourceCopyOptions::SET_VIEWPORT);
	}
	return false;
}

static void note_frame_state_commands(CommandList *list)
{
	for (const auto &command : list->commands)
		command->frame_state = command_is_frame_state(command.get());
}

static bool is_frame_state_list(CommandList *list, unsigned depth, std::unordered_map<CommandList*, bool> &checked,
		const CommandListCommand **first_other)
{
	if (!list)
		return true;
	if (depth > MAX_COMMAND_LIST_RECURSION)
		return false;
	list = list->ResolveCommandList();
	if (list->runtime_populated)
		return false;
	auto [entry, inserted] = checked.try_emplace(list, false);
	if (!inserted)
		return entry->second;

	for (const auto &command : list->commands) {
		// WHEEL writes at the boundary but still needs the presentation pass to publish its region.
		if (!command->frame_state || dynamic_cast<CaptureMouseCommand *>(command.get())) {
			if (first_other && !*first_other)
				*first_other = command.get();
			return false;
		}
		if (auto branch = dynamic_cast<IfCommand *>(command.get())) {
			if (!is_frame_state_list((list->post ? branch->true_commands_post : branch->true_commands_pre).get(), depth + 1, checked, first_other)
			    || !is_frame_state_list((list->post ? branch->false_commands_post : branch->false_commands_pre).get(), depth + 1, checked, first_other))
				return false;
		} else if (auto run = dynamic_cast<RunExplicitCommandList *>(command.get())) {
			auto section = run->command_list_section;
			if (!section || !is_frame_state_list(&section->command_list, depth + 1, checked, first_other)
			    || !is_frame_state_list(&section->post_command_list, depth + 1, checked, first_other))
				return false;
		} else if (auto linked = dynamic_cast<RunLinkedCommandList *>(command.get())) {
			if (linked->scoped() || !is_frame_state_list(linked->link, depth + 1, checked, first_other))
				return false;
		}
	}
	checked[list] = true;
	return true;
}

bool CommandListIsFrameStateOnly(CommandList *list, const CommandListCommand **first_other)
{
	std::unordered_map<CommandList*, bool> checked;
	return is_frame_state_list(list, 0, checked, first_other);
}

template<class Visitor>
static void visit_command_lists(CommandList *list, unsigned depth, std::unordered_set<CommandList*> &seen, const Visitor &visit)
{
	if (!list || depth > MAX_COMMAND_LIST_RECURSION)
		return;
	list = list->ResolveCommandList();
	if (!seen.insert(list).second)
		return;
	visit(list);
	for (const auto &command : list->commands) {
		if (auto branch = dynamic_cast<IfCommand *>(command.get())) {
			visit_command_lists(branch->true_commands_pre.get(), depth + 1, seen, visit);
			visit_command_lists(branch->true_commands_post.get(), depth + 1, seen, visit);
			visit_command_lists(branch->false_commands_pre.get(), depth + 1, seen, visit);
			visit_command_lists(branch->false_commands_post.get(), depth + 1, seen, visit);
		} else if (auto run = dynamic_cast<RunExplicitCommandList *>(command.get())) {
			if (run->command_list_section) {
				visit_command_lists(&run->command_list_section->command_list, depth + 1, seen, visit);
				visit_command_lists(&run->command_list_section->post_command_list, depth + 1, seen, visit);
			}
		} else if (auto linked = dynamic_cast<RunLinkedCommandList *>(command.get())) {
			visit_command_lists(linked->link, depth + 1, seen, visit);
		} else if (auto shader = dynamic_cast<RunCustomShaderCommand *>(command.get())) {
			if (shader->custom_shader) {
				visit_command_lists(&shader->custom_shader->command_list, depth + 1, seen, visit);
				visit_command_lists(&shader->custom_shader->post_command_list, depth + 1, seen, visit);
			}
		}
	}
}

// Readers of presentation-only writes must run in the same pass. At the
// frame boundary they would see the previous value, before the writer runs.
static void classify_present_readbacks()
{
	// Dynamic indices can alias any element of the same pool.
	using Input = std::variant<const float*, const CustomResourcePool*>;
	std::vector<Input> pending;
	// Reload resizes the live params after optimisation. Use local identities
	// for the individual components during this traversal.
	std::vector<DirectX::XMFLOAT4> params(G->iniParamsReserved);
	auto publish = [&](CommandListCommand *cmd) {
		if (auto *store = dynamic_cast<StoreCommand*>(cmd)) {
			if (store->var)
				pending.emplace_back(&store->var->fval);
			else
				pending.emplace_back(store->pool_var.custom_resource_pool);
		} else if (auto *assignment = dynamic_cast<VariableAssignment*>(cmd))
			pending.emplace_back(&assignment->var->fval);
		else if (auto *param = dynamic_cast<ParamOverride*>(cmd))
			pending.emplace_back(&(params[param->param_idx].*param->param_component));
		else if (auto *pool = dynamic_cast<PoolVariableOperation*>(cmd))
			pending.emplace_back(pool->dst.custom_resource_pool);
		else if (auto *batch = dynamic_cast<ConstantAssignmentBatch*>(cmd))
			for (auto &item : batch->assignments)
				pending.emplace_back(item.var ? &item.var->fval : &(params[item.param_idx].*item.param_component));
	};
	// A branch can select between constant writes, including in a called list.
	std::unordered_set<CommandList*> conditional;
	auto outputs = [&](CommandList *list) {
		for (auto &cmd : list->commands)
			publish(cmd.get());
	};
	auto propagate = [&](CommandListCommand *cmd) {
		publish(cmd);
		if (auto *branch = dynamic_cast<IfCommand*>(cmd)) {
			visit_command_lists(branch->true_commands_pre.get(), 0, conditional, outputs);
			visit_command_lists(branch->false_commands_pre.get(), 0, conditional, outputs);
			visit_command_lists(branch->true_commands_post.get(), 0, conditional, outputs);
			visit_command_lists(branch->false_commands_post.get(), 0, conditional, outputs);
		} else if (auto *shader = dynamic_cast<RunCustomShaderCommand*>(cmd); shader && shader->custom_shader) {
			visit_command_lists(&shader->custom_shader->command_list, 0, conditional, outputs);
			visit_command_lists(&shader->custom_shader->post_command_list, 0, conditional, outputs);
		}
	};
	std::unordered_set<CommandList*> lists;
	auto find_producers = [&](CommandList *list) {
		for (auto &cmd : list->commands)
			if (!cmd->frame_state)
				propagate(cmd.get());
	};
	visit_command_lists(&G->present_command_list, 0, lists, find_producers);
	visit_command_lists(&G->post_present_command_list, 0, lists, find_producers);
	if (pending.empty())
		return;

	std::unordered_map<Input, std::vector<CommandListCommand*>> readers;
	auto track = [&](this auto &&self, CommandListEvaluatable *node, CommandListCommand *cmd) -> void {
		if (!node)
			return;
		if (auto *op = dynamic_cast<CommandListOperator*>(node)) {
			self(op->lhs.get(), cmd);
			self(op->rhs.get(), cmd);
		} else if (auto *operand = node->as_operand) {
			if (operand->type == ParamOverrideType::VARIABLE)
				readers[operand->var_ftarget].push_back(cmd);
			else if (operand->type == ParamOverrideType::INI_PARAM)
				readers[&(params[operand->param_idx].*operand->param_component)].push_back(cmd);
			else if (operand->type == ParamOverrideType::TEXTURE) {
				auto &target = operand->texture_filter_target;
				if (target.type == ResourceCopyTargetType::VARIABLE)
					readers[target.custom_resource_pool].push_back(cmd);
				if (target.pool_dynamic_index_expression)
					self(target.pool_dynamic_index_expression->evaluatable.get(), cmd);
				for (auto &arg : target.member_args)
					if (arg.expression)
						self(arg.expression->evaluatable.get(), cmd);
			}
		}
	};
	for (auto *list : lists) {
		for (auto &cmd : list->commands) {
			if (auto *assignment = dynamic_cast<AssignmentCommand*>(cmd.get())) {
				track(assignment->expression.evaluatable.get(), assignment);
				if (auto *pool = dynamic_cast<PoolVariableOperation*>(assignment); pool && pool->dst.pool_dynamic_index_expression)
					track(pool->dst.pool_dynamic_index_expression->evaluatable.get(), pool);
			} else if (auto *branch = dynamic_cast<IfCommand*>(cmd.get()))
				track(branch->expression.evaluatable.get(), branch);
			else if (auto *sound = dynamic_cast<ModAudio::SoundCommand*>(cmd.get())) {
				if (sound->argument)
					track(sound->argument->evaluatable.get(), sound);
				if (sound->rate)
					track(sound->rate->evaluatable.get(), sound);
				if (sound->modulation && sound->action != ModAudio::SoundCommand::Action::Stop) {
					track(sound->modulation->volume.evaluatable.get(), sound);
					track(sound->modulation->rate.evaluatable.get(), sound);
				}
			}
		}
	}

	while (!pending.empty()) {
		auto consumers = readers.extract(pending.back());
		pending.pop_back();
		if (consumers.empty())
			continue;
		for (auto *cmd : consumers.mapped()) {
			if (cmd->frame_state) {
				cmd->frame_state = false;
				propagate(cmd);
			}
		}
	}
}

static bool palette_runs(CommandList *list, const CommandListVariable *count, const std::unordered_map<const float*, UINT> &writes,
		PaletteDeclaration &range, PaletteDeclaration::Files &files);

static bool palette_input(CommandListEvaluatable *node, const std::unordered_map<const float*, UINT> &writes,
		const PaletteDeclaration::Guard::Assignments *assignments = nullptr)
{
	if (auto *op = dynamic_cast<CommandListOperator*>(node))
		return is_deterministic_operator(op) && (!op->lhs || palette_input(op->lhs.get(), writes, assignments)) &&
			palette_input(op->rhs.get(), writes, assignments);
	auto *operand = dynamic_cast<CommandListOperand*>(node);
	return operand && (operand->type == ParamOverrideType::VALUE ||
		(operand->type == ParamOverrideType::VARIABLE && expression_is_stateless(operand) &&
			(!writes.contains(operand->var_ftarget) || (assignments && assignments->contains(operand->var_ftarget)))));
}

// This describes an INI declaration. Traversing both sides of a condition
// cannot establish whether the override or the merger actually ran.
bool CommandListPaletteRange(CommandList *list, const PaletteDeclaration::Inputs &inputs,
		PaletteDeclaration &range, PaletteDeclaration::Files &files)
{
	const auto &[offset, count, scale, merger] = inputs;
	std::unordered_set<CommandList*> seen;
	std::unordered_map<const float*, UINT> writes;
	bool found = false, ambiguous = false;
	visit_command_lists(list, 0, seen, [&](CommandList *child) {
		VariableAssignment *previous = nullptr;
		VariableAssignment *factor = nullptr;
		for (const auto &command : child->commands) {
			auto *assignment = dynamic_cast<VariableAssignment*>(command.get());
			if (assignment && assignment->var)
				++writes[&assignment->var->fval];
			if (scale && assignment && assignment->var == scale) {
				factor = assignment;
			} else if (auto *run = dynamic_cast<RunCustomShaderCommand*>(command.get());
					merger && run && run->custom_shader == merger) {
				if (factor)
					range.scales.push_back(factor->expression.evaluatable);
				else
					range.scale_known = false;
			} else if (!assignment && !dynamic_cast<ResourceCopyOperation*>(command.get())) {
				factor = nullptr;
			}
			if (assignment && (assignment->var == offset || assignment->var == count)) {
				if (!previous) {
					previous = assignment;
					continue;
				}
				auto *a = previous, *b = assignment;
				if (a->var == count)
					std::swap(a, b);
				float start, size;
				if (a->var != offset || b->var != count || !a->expression.static_evaluate(&start) ||
						!b->expression.static_evaluate(&size) || !(start >= 0 && start < 16777216 &&
						size >= 1 && size <= 256 && start == UINT(start) && size == UINT(size)) ||
						(found && (range.first != UINT(start) || range.count != UINT(size)))) {
					ambiguous = true;
					return;
				}
				range.first = UINT(start);
				range.count = UINT(size);
				found = true;
				previous = nullptr;
			} else if (previous) {
				ambiguous = true;
				return;
			}
		}
		ambiguous |= previous != nullptr;
	});
	if (!found || ambiguous)
		return false;
	if ((scale || merger) && range.scales.empty())
		range.scale_known = false;
	for (const auto &expression : range.scales)
		if (!palette_input(expression.get(), writes))
			range.scale_known = false;
	if (!palette_runs(list, count, writes, range, files))
		range.runs.clear();
	return true;
}

CustomResource *ResourceCopyOperation::StaticFileReference() const
{
	if (typeid(*this) != typeid(ResourceCopyOperation) || options != ResourceCopyOptions::REFERENCE ||
			src.type != ResourceCopyTargetType::CUSTOM_RESOURCE || src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
		return nullptr;
	auto *file = src.StaticCustomResource();
	if (!file || file->filename.empty() || file->written_by_command_list || file->pool)
		return nullptr;
	return file;
}

std::optional<PaletteDeclaration::Texture> PaletteDeclaration::Texture::FromOverride(
		TextureOverride &override, const CommandListVariable *detected)
{
	if (override.has_draw_context_match || !override.iterations.empty())
		return std::nullopt;
	Texture texture;
	std::vector<Guard> guards;
	auto visit = [&](auto &self, CommandList *list) -> bool {
		if (!list)
			return true;
		if (guards.size() > MAX_COMMAND_LIST_RECURSION)
			return false;
		for (const auto &entry : list->ResolveCommandList()->commands) {
			if (auto *branch = dynamic_cast<IfCommand*>(entry.get())) {
				auto *condition = branch->expression.evaluatable.get();
				// The registered section detects this owner at draw time, after projection.
				if (condition && condition->as_operand && condition->as_operand->type == ParamOverrideType::VARIABLE &&
						condition->as_operand->var_ftarget == &detected->fval) {
					if (!self(self, branch->true_commands_pre.get()))
						return false;
					continue;
				}
				if (!palette_input(condition, {}))
					return false;
				guards.push_back({branch->expression.evaluatable, true});
				if (!self(self, branch->true_commands_pre.get()))
					return false;
				guards.back().nonzero = false;
				if (!self(self, branch->false_commands_pre.get()))
					return false;
				guards.pop_back();
			} else {
				auto *copy = dynamic_cast<ResourceCopyOperation*>(entry.get());
				if (!copy || copy->dst.type != ResourceCopyTargetType::THIS_RESOURCE)
					return false;
				auto *file = copy->StaticFileReference();
				if (!file)
					return false;
				texture.choices.push_back({{file}, guards});
			}
		}
		return true;
	};
	if (!visit(visit, &override.command_list) || texture.choices.empty())
		return std::nullopt;
	return texture;
}

static bool palette_value(CommandListEvaluatable *node, const PaletteDeclaration::Guard::Assignments &assignments, float &value)
{
	if (auto *op = dynamic_cast<CommandListOperator*>(node)) {
		float lhs = std::numeric_limits<float>::quiet_NaN(), rhs;
		if ((op->lhs && !palette_value(op->lhs.get(), assignments, lhs)) || !palette_value(op->rhs.get(), assignments, rhs))
			return false;
		value = op->evaluate(lhs, rhs);
		return true;
	}
	if (auto *operand = node->as_operand; operand && operand->type == ParamOverrideType::VARIABLE) {
		auto it = assignments.find(operand->var_ftarget);
		if (it != assignments.end()) {
			const auto &[condition, yes, no] = it->second;
			float test;
			return condition->static_evaluate(&test, StaticEvaluation::CONFIG_VALUE) &&
				(test ? yes : no)->static_evaluate(&value, StaticEvaluation::CONFIG_VALUE);
		}
	}
	return node->static_evaluate(&value, StaticEvaluation::CONFIG_VALUE);
}

static std::optional<bool> palette_selected(const std::vector<PaletteDeclaration::Guard> &guards,
		const PaletteDeclaration::Registration *registration = nullptr)
{
	for (const auto &guard : guards) {
		// Registration needs the projection even before the mod is enabled.
		const auto *operand = guard.expression->as_operand;
		if (registration && guard.nonzero && operand && operand->type == ParamOverrideType::VARIABLE &&
				operand->var_ftarget == &registration->enabled->fval)
			continue;
		float value;
		if (!(guard.assignments ? palette_value(guard.expression.get(), *guard.assignments, value) :
				guard.expression->static_evaluate(&value, StaticEvaluation::CONFIG_VALUE)))
			return std::nullopt;
		if (bool(value) != guard.nonzero)
			return false;
	}
	return true;
}

std::optional<PaletteDeclaration::Texture::Binding> PaletteDeclaration::Texture::Resolve(UINT run, const FilterValues &filters) const
{
	for (const auto &choice : std::views::reverse(choices)) {
		if (choice.first_run > run)
			continue;
		auto active = palette_selected(choice.guards);
		if (!active)
			return Binding{};
		if (!*active)
			continue;
		bool matched = true;
		for (const auto &filter : choice.filters) {
			auto it = filters.find(filter.slot);
			if (it == filters.end())
				return Binding{};
			if ((it->second == filter.index) != filter.equal) {
				matched = false;
				break;
			}
		}
		if (matched)
			return choice.binding;
	}
	return std::nullopt;
}

// Only a whole-buffer reference can relate a file range to an IA binding.
struct PaletteBindings {
	PaletteDeclaration &range;
	const std::unordered_map<const float*, UINT> &writes;
	std::vector<PaletteDeclaration::Guard> guards;
	std::vector<PaletteDeclaration::Texture::Filter> filters;
	std::unordered_set<const CustomResource*> references;
	std::shared_ptr<PaletteDeclaration::Guard::Assignments> assignments;
	UINT remaining = 4096;
	void CheckTexture(const CheckTextureOverrideCommand &command)
	{
		const auto &target = command.target;
		if (!command.run_pre_and_post_together && target.type == ResourceCopyTargetType::SHADER_RESOURCE &&
				target.shader_type == L'p' && target.slot < 32 && !target.slot_expression && !target.slot_filter &&
				target.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE)
			range.pixel_checks |= 1u << target.slot;
	}
	void Project(CommandListCommand *command, PaletteDeclaration::Files &current, UINT depth, bool known = true);
};

void PaletteBindings::Project(CommandListCommand *command, PaletteDeclaration::Files &current, UINT depth, bool known)
{
	using Type = ResourceCopyTargetType;
	if (!remaining || depth > MAX_COMMAND_LIST_RECURSION) {
		current = {};
		return;
	}
	--remaining;
	auto visit = [&](CommandList *list, PaletteDeclaration::Files &state) {
		if (list)
			for (auto &child : list->ResolveCommandList()->commands) {
				Project(child.get(), state, depth + 1, known);
				if (!remaining)
					break;
			}
	};
	if (auto *run = dynamic_cast<RunExplicitCommandList*>(command)) {
		if (run->run_pre_and_post_together || !run->command_list_section)
			current = {};
		else
			visit(&run->command_list_section->command_list, current);
	} else if (auto *link = dynamic_cast<RunLinkedCommandList*>(command)) {
		if (link->scoped())
			current = {};
		else
			visit(link->link, current);
	} else if (auto *branch = dynamic_cast<IfCommand*>(command)) {
		auto other = current;
		const auto &test = branch->expression.evaluatable;
		if (auto *op = known ? dynamic_cast<equality_operatorT*>(test.get()) : nullptr) {
			auto *left = op->lhs->as_operand;
			float index;
			if (left && left->type == ParamOverrideType::TEXTURE && op->rhs->static_evaluate(&index)) {
				const auto &target = left->texture_filter_target;
				if (target.type == Type::SHADER_RESOURCE && target.shader_type == L'p' && target.slot < 32 &&
						!target.slot_expression && !target.slot_filter && !target.IsRange() &&
						target.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE) {
					range.filter_slots |= 1u << target.slot;
					filters.push_back({target.slot, index, true});
					visit(branch->true_commands_pre.get(), current);
					filters.back().equal = false;
					visit(branch->false_commands_pre.get(), other);
					filters.pop_back();
					if (current != other)
						current = {};
					return;
				}
			}
		}
		known = known && palette_input(test.get(), writes);
		// Both arms of an unconditional selector must define the same variable
		// from stable inputs. Never execute assignments against live INI state.
		if (known && guards.empty() && branch->true_commands_pre && branch->false_commands_pre) {
			const auto &yes = branch->true_commands_pre->ResolveCommandList()->commands;
			const auto &no = branch->false_commands_pre->ResolveCommandList()->commands;
			for (size_t i = 0; i < yes.size() && i < no.size(); ++i) {
				auto *a = dynamic_cast<VariableAssignment*>(yes[i].get());
				auto *b = dynamic_cast<VariableAssignment*>(no[i].get());
				if (!a || !b || !a->var || a->var != b->var)
					continue;
				auto count = writes.find(&a->var->fval);
				if (count == writes.end() || count->second != 2 ||
						!palette_input(a->expression.evaluatable.get(), writes) || !palette_input(b->expression.evaluatable.get(), writes))
					continue;
				if (!assignments)
					assignments = std::make_shared<PaletteDeclaration::Guard::Assignments>();
				assignments->try_emplace(&a->var->fval, test, a->expression.evaluatable, b->expression.evaluatable);
			}
		}
		if (known)
			guards.push_back({test, true});
		visit(branch->true_commands_pre.get(), current);
		if (known)
			guards.back().nonzero = false;
		visit(branch->false_commands_pre.get(), other);
		if (known)
			guards.pop_back();
		if (current == other)
			return;
		// A generated position stream may replace a file-backed rest pose.
		// The private skinning pass consumes the rest pose, not the generated UAV.
		for (auto &[slot, base] : other.streams) {
			auto it = current.streams.find(slot);
			if (it == current.streams.end() || base->override_format != DXGI_FORMAT_R32G32B32_FLOAT ||
					base->override_stride != 12 || base->filename.empty())
				continue;
			auto *output = it->second;
			if (output->override_type != CustomResourceType::BUFFER || !output->filename.empty() ||
					output->override_stride != base->override_stride || !output->written_by_command_list)
				continue;
			it->second = base;
			if (current == other)
				return;
			it->second = output;
		}
		// A WWMI blend override changes the group numbers, but preserves the
		// weights and all other mesh streams. The loader verifies the maps.
		auto *op = dynamic_cast<identical_operatorT*>(branch->expression.evaluatable.get());
		auto *left = op && op->lhs ? op->lhs->as_operand : nullptr;
		auto *right = op && op->rhs ? op->rhs->as_operand : nullptr;
		if (left && right && left->type == ParamOverrideType::TEXTURE && right->type == ParamOverrideType::TEXTURE &&
				left->texture_filter_target.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE &&
				right->texture_filter_target.type == Type::EMPTY && !current.blend_override) {
			auto *target = left->texture_filter_target.StaticCustomResource();
			for (auto &[slot, resource] : other.streams) {
				auto it = current.streams.find(slot);
				if (!target || resource != target || it == current.streams.end() || it->second->override_format != DXGI_FORMAT_R8_UINT)
					continue;
				resource = it->second;
				if (current == other) {
					current.blend_override = target;
					current.remapped = references.contains(target);
					return;
				}
				break;
			}
		}
		current = {};
	} else if (auto *copy = dynamic_cast<ResourceCopyOperation*>(command)) {
		const auto &dst = copy->dst;
		if (dst.type == Type::THIS_RESOURCE) {
			current = {};
			return;
		}
		if (dst.type == Type::SHADER_RESOURCE && dst.shader_type == L'p') {
			if (dst.slot_expression || dst.IsRange())
				range.unsupported_pixels = UINT_MAX;
			else if (dst.slot < 32) {
				if (!known || dst.slot_filter || dst.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE) {
					range.unsupported_pixels |= 1u << dst.slot;
					return;
				}
				const UINT first = UINT(range.runs.size());
				if (first && (range.material_starts.empty() || range.material_starts.back() != first))
					range.material_starts.push_back(first);
				PaletteDeclaration::Texture::Binding binding{copy->StaticFileReference()};
				if (typeid(*copy) == typeid(ResourceCopyOperation)) {
					binding.clear = copy->src.type == Type::EMPTY;
					auto *source = copy->src.StaticCustomResource();
					if (source && !source->pool && source->filename.empty() && source->override_type == CustomResourceType::TEXTURE2D &&
							copy->options == ResourceCopyOptions::REFERENCE && copy->src.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE)
						binding.resource = source;
				}
				range.pixel_bindings[dst.slot].choices.push_back({binding, guards, first, filters});
			}
			return;
		}
		if (dst.type != Type::INDEX_BUFFER && dst.type != Type::VERTEX_BUFFER)
			return;
		if (dst.type == Type::VERTEX_BUFFER && copy->src.type == Type::EMPTY &&
				!dst.IsRange() && !dst.slot_expression && !dst.slot_filter) {
			current.streams.erase(dst.slot);
			return;
		}
		const auto *source = copy->src.StaticCustomResource();
		if (typeid(*copy) != typeid(ResourceCopyOperation) || copy->options != ResourceCopyOptions::REFERENCE ||
				!source || copy->src.type != Type::CUSTOM_RESOURCE || dst.IsRange() || dst.slot_expression || dst.slot_filter ||
				copy->src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE ||
				dst.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE) {
			current = {};
			return;
		}
		if (dst.type == Type::INDEX_BUFFER)
			current.indices = source;
		else
			current.streams[dst.slot] = source;
	} else if (auto *run = dynamic_cast<RunCustomShaderCommand*>(command); run && run->custom_shader) {
		visit(&run->custom_shader->command_list, current);
		visit(&run->custom_shader->post_command_list, current);
	} else if (dynamic_cast<DrawCommand*>(command) || dynamic_cast<SkipCommand*>(command) ||
			dynamic_cast<LayoutElementOperation*>(command)) {
		return;
	} else if (!dynamic_cast<AssignmentCommand*>(command) && !dynamic_cast<ConstantAssignmentBatch*>(command)) {
		// A section-wide check must precede every draw on the selected path.
		if (known && guards.empty() && filters.empty() && range.runs.empty()) {
			if (auto *single = dynamic_cast<CheckTextureOverrideCommand*>(command))
				CheckTexture(*single);
			else if (auto *batch = dynamic_cast<CheckTextureOverrideBatch*>(command))
				for (const auto &item : batch->checks)
					CheckTexture(*item.command);
		}
		current = {};
	}
}

// A merge helper can initialize the count only when it is zero. In that
// case the following nonzero test is true even before the first VM run.
static bool initialized_palette_count(CommandListCommand *previous, CommandListEvaluatable *test, const CommandListVariable *count)
{
	auto *run = dynamic_cast<RunExplicitCommandList*>(previous);
	if (!run || run->run_pre_and_post_together || !run->command_list_section)
		return false;
	auto zero_test = [count](CommandListOperator *op) {
		auto *left = op && op->lhs ? op->lhs->as_operand : nullptr;
		float value;
		return left && left->type == ParamOverrideType::VARIABLE && left->var_ftarget == &count->fval &&
			op->rhs && op->rhs->static_evaluate(&value) && value == 0;
	};
	const auto &commands = run->command_list_section->command_list.ResolveCommandList()->commands;
	auto *branch = commands.empty() ? nullptr : dynamic_cast<IfCommand*>(commands.back().get());
	if (!branch || !branch->true_commands_pre || !zero_test(dynamic_cast<inequality_operatorT*>(test)) ||
			!zero_test(dynamic_cast<equality_operatorT*>(branch->expression.evaluatable.get())) ||
			(branch->false_commands_pre && !branch->false_commands_pre->ResolveCommandList()->commands.empty()))
		return false;
	const auto &body = branch->true_commands_pre->ResolveCommandList()->commands;
	auto *set = body.empty() ? nullptr : dynamic_cast<VariableAssignment*>(body.back().get());
	float value;
	return set && set->var == count && set->expression.static_evaluate(&value) && value != 0;
}

// Project indexed draws on the path through a single handling=skip.
// Activation and the effective bindings still require the actual VM.
static bool palette_runs(CommandList *list, const CommandListVariable *count, const std::unordered_map<const float*, UINT> &writes,
		PaletteDeclaration &range, PaletteDeclaration::Files &files)
{
	PaletteBindings bindings{range, writes};
	auto &guards = bindings.guards;
	auto &references = bindings.references;
	auto &remaining = bindings.remaining;
	PaletteDeclaration::Files current;
	bool skip = false;
	auto visit = [&](auto &self, CommandList *body, bool selected, UINT depth, bool known = true) -> bool {
		if (!body)
			return true;
		if (depth > MAX_COMMAND_LIST_RECURSION)
			return false;
		CommandListCommand *last = nullptr;
		for (const auto &command : body->ResolveCommandList()->commands) {
			auto *previous = std::exchange(last, command.get());
			if (!known && !dynamic_cast<IfCommand*>(command.get())) {
				// A draw-time texture test can leave geometry unconditional.
				auto *copy = dynamic_cast<ResourceCopyOperation*>(command.get());
				if (!copy)
					return false;
				if (auto *target = copy->dst.StaticCustomResource(); target && copy->StaticFileReference()) {
					references.erase(target);
					continue;
				}
				if (copy->dst.type != ResourceCopyTargetType::SHADER_RESOURCE || copy->dst.shader_type != L'p')
					return false;
				bindings.Project(copy, current, depth, false);
				continue;
			}
			if (dynamic_cast<SkipCommand*>(command.get())) {
				if (skip)
					return false;
				skip = selected = true;
			} else if (auto *branch = dynamic_cast<IfCommand*>(command.get())) {
				const bool before = skip;
				auto other = current;
				const bool resolved = !selected || (known && palette_input(branch->expression.evaluatable.get(), writes, bindings.assignments.get()));
				if (!resolved && known) {
					auto pixel_writes = [](CommandList *list) {
						return !list || std::ranges::all_of(list->ResolveCommandList()->commands, [](const auto &entry) {
							auto *copy = dynamic_cast<ResourceCopyOperation*>(entry.get());
							return copy && copy->dst.type == ResourceCopyTargetType::SHADER_RESOURCE && copy->dst.shader_type == L'p';
						});
					};
					if (pixel_writes(branch->true_commands_pre.get()) && pixel_writes(branch->false_commands_pre.get())) {
						bindings.Project(branch, current, depth);
						continue;
					}
				}
				if (selected && resolved)
					guards.push_back({branch->expression.evaluatable, true, bindings.assignments});
				if (!self(self, branch->true_commands_pre.get(), selected, depth + 1, resolved))
					return false;
				const bool true_skip = !before && skip;
				if (selected && resolved) {
					guards.back().nonzero = false;
					std::swap(current, other);
				}
				if (!self(self, branch->false_commands_pre.get(), selected, depth + 1, resolved))
					return false;
				if (selected && resolved) {
					guards.pop_back();
					if (other != current)
						current = {};
				}
				if (!before && skip) {
					const auto &test = branch->expression.evaluatable;
					auto *op = dynamic_cast<not_identical_operatorT*>(test.get());
					auto *left = op && op->lhs ? op->lhs->as_operand : nullptr;
					if (palette_input(test.get(), writes) || (left && left->type == ParamOverrideType::TEXTURE))
						range.skip_guards.push_back({test, true_skip});
					else if (!true_skip || !initialized_palette_count(previous, test.get(), count))
						return false;
					selected = true;
				}
			} else if (auto *draw = dynamic_cast<DrawCommand*>(command.get())) {
				if (!selected || draw->type != DrawCommandType::DRAW_INDEXED || range.runs.size() >= 4096)
					return false;
				INT args[3];
				for (UINT i = 0; i < ARRAYSIZE(args); ++i) {
					float value;
					if (!draw->args[i].evaluatable || !draw->args[i].static_evaluate(&value) ||
							!(value >= -16777216 && value <= 16777216 && value == INT(value)))
						return false;
					args[i] = INT(value);
				}
				if (!args[0])
					continue;
				if (args[0] < 0 || args[0] % 3 || args[1] < 0)
					return false;
				if (!remaining)
					current = {};
				if (range.runs.empty())
					files = current;
				else if (files != current)
					files = {};
				range.runs.push_back({{UINT(args[0]), 1, UINT(args[1]), args[2], 0}, guards});
			} else if (dynamic_cast<AbortCommand*>(command.get())) {
				return false;
			} else if (selected) {
				CommandList *nested = nullptr;
				if (auto *run = dynamic_cast<RunExplicitCommandList*>(command.get());
						run && !run->run_pre_and_post_together && run->command_list_section)
					nested = &run->command_list_section->command_list;
				else if (auto *link = dynamic_cast<RunLinkedCommandList*>(command.get()))
					nested = link->link;
				if (nested) {
					bool draws = false;
					std::unordered_set<CommandList*> seen;
					visit_command_lists(nested, depth + 1, seen, [&](CommandList *child) {
						for (const auto &entry : child->commands) {
							auto *draw = dynamic_cast<DrawCommand*>(entry.get());
							draws |= draw && draw->type != DrawCommandType::DISPATCH;
						}
					});
					if (draws) {
						if (!remaining)
							return false;
						--remaining;
						if (!self(self, nested, true, depth + 1))
							return false;
						continue;
					}
				}
				auto *copy = dynamic_cast<ResourceCopyOperation*>(command.get());
				if (copy && copy->dst.StaticCustomResource()) {
					auto *dst = copy->dst.StaticCustomResource();
					if (guards.empty() && copy->options == ResourceCopyOptions::REFERENCE && copy->src.StaticCustomResource())
						references.insert(dst);
					else
						references.erase(dst);
				}
				bindings.Project(command.get(), current, depth);
				// A skip-only section can restore the game's streams without
				// drawing. Preserve the setup helper's bindings for its guard.
				if (nested && !files.indices && range.runs.empty() && guards.empty() && current.indices && !current.streams.empty())
					files = current;
			}
		}
		return true;
	};
	const bool valid = visit(visit, list, false, 0);
	range.skip_only = valid && skip && range.runs.empty();
	if (range.skip_only && !files.indices)
		files = std::move(current);
	return valid;
}

// Private skinning supplies the merged skeleton. Other conditions around
// handling=skip still belong to the game draw and may prevent the skip.
void CommandListSkinSection(CommandList *enabled, const std::wstring &ini_namespace, PaletteDeclaration &range)
{
	if (!enabled)
		return;
	for (const auto &command : enabled->ResolveCommandList()->commands) {
		if (dynamic_cast<SkipCommand*>(command.get())) {
			range.skip_when_empty = true;
			return;
		}
		auto *branch = dynamic_cast<IfCommand*>(command.get());
		auto *op = branch ? dynamic_cast<not_identical_operatorT*>(branch->expression.evaluatable.get()) : nullptr;
		if (!op || !branch->true_commands_pre || !op->lhs || !op->rhs)
			continue;
		auto *left = op->lhs->as_operand;
		auto *right = op->rhs->as_operand;
		if (!left || !right || left->type != ParamOverrideType::TEXTURE || right->type != ParamOverrideType::TEXTURE ||
				left->texture_filter_target.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE ||
				right->texture_filter_target.type != ResourceCopyTargetType::EMPTY)
			continue;
		const std::wstring section = L"ResourceMergedSkeleton";
		std::wstring key;
		if (!get_namespaced_section_name_lower(&section, &ini_namespace, &key))
			continue;
		auto skeleton = customResources.find(key);
		if (skeleton == customResources.end() || left->texture_filter_target.StaticCustomResource() != &skeleton->second)
			continue;
		const auto &body = branch->true_commands_pre->ResolveCommandList()->commands;
		if (std::ranges::none_of(body, [](const auto &entry) { return dynamic_cast<SkipCommand*>(entry.get()) != nullptr; }))
			continue;
		std::erase_if(range.skip_guards, [&](const auto &guard) { return guard.expression == branch->expression.evaluatable; });
		range.skip_when_empty = true;
		if (range.skip_only && body.size() > 1) {
			std::unordered_set<CommandList*> seen;
			visit_command_lists(branch->true_commands_pre.get(), 0, seen, [&](CommandList *child) {
				for (const auto &entry : child->commands)
					if (auto *draw = dynamic_cast<DrawCommand*>(entry.get()); draw && draw->type != DrawCommandType::DISPATCH)
						range.skip_only = false;
			});
		}
		return;
	}
}

std::optional<ProjectedDraws> PaletteDeclaration::Project() const
{
	if (runs.empty() && !skip_source && !(skip_only && skip_when_empty && index_file))
		return std::nullopt;
	if (palette_selected(skip_guards, registration) != true)
		return std::nullopt;
	const auto &source = skip_source ? *skip_source : *this;
	if (source.index_file)
		source.PrepareMesh();
	ProjectedDraws projection;
	projection.mesh = source.mesh;
	if (scale_known) {
		if (scales.empty())
			projection.mesh_scale = 1.0f;
		for (const auto &expression : scales) {
			float value;
			if (!expression->static_evaluate(&value, StaticEvaluation::CONFIG_VALUE) || !std::isfinite(value) ||
					(projection.mesh_scale && *projection.mesh_scale != value)) {
				projection.mesh_scale.reset();
				break;
			}
			projection.mesh_scale = value;
		}
	}
	if (registration && (detects_object || registration->enabled->fval))
		projection.mod_enabled = bool(registration->enabled->fval);
	if (mesh && mesh->blend_source)
		projection.blend_groups.emplace();
	auto next = material_starts.begin();
	UINT material = 0;
	for (UINT i = 0; i < runs.size(); ++i) {
		if (next != material_starts.end() && *next == i)
			material = *next++;
		const auto &run = runs[i];
		auto active = palette_selected(run.guards);
		if (!active)
			return std::nullopt;
		if (*active) {
			auto draw = run.draw;
			if (mesh)
				draw.count = (std::min)(draw.count, mesh->indices - draw.start);
			projection.draws.push_back(draw);
			if (!material_starts.empty())
				projection.materials.push_back(material);
			if (mesh)
				projection.bounds.push_back(run.bounds);
			if (projection.blend_groups) {
				if (run.blend_groups.none())
					projection.blend_groups.reset();
				else
					*projection.blend_groups |= run.blend_groups;
			}
		}
	}
	projection.hidden = skip_when_empty && projection.mod_enabled == true && projection.draws.empty();
	return projection;
}

void CommandListCollectLocalVariables(CommandList *list, std::vector<float*> &locals)
{
	std::unordered_set<CommandList*> seen;
	visit_command_lists(list, 0, seen, [&](CommandList *child) {
		for (CommandListVariable &variable : child->static_vars)
			locals.push_back(&variable.fval);
	});
}

void CommandListCollectPresentShaders(std::vector<CustomShader*> &shaders)
{
	std::unordered_set<CommandList*> seen;
	auto collect = [&](CommandList *list) {
		for (const auto &command : list->commands) {
			auto run = dynamic_cast<RunCustomShaderCommand*>(command.get());
			if (run && run->custom_shader && !run->custom_shader->dxc_added)
				shaders.push_back(run->custom_shader);
		}
	};
	visit_command_lists(&G->present_command_list, 0, seen, collect);
	visit_command_lists(&G->post_present_command_list, 0, seen, collect);
}

// An if/elif/else chain is registered in both of its section's lists,
// and the optimiser works on one list at a time.
// Only the half that belongs to the list being optimised may be folded into it.
// Otherwise a chain whose assignments are all "pre" would be folded again,
// into the post list, and applied a second time after the draw call.
enum class CommandListPhase {
	Pre,
	Post,
};

static const CommandList::Commands& branch_commands(const std::shared_ptr<CommandList> &pre,
	const std::shared_ptr<CommandList> &post, CommandListPhase phase)
{
	return (phase == CommandListPhase::Pre ? pre : post)->commands;
}

// The one batchable operation a branch runs in this phase,
// or nullptr when the branch is not shaped for folding:
// it runs nothing, or more than one command,
// or a command that is not a batchable copy in this direction.
static std::shared_ptr<ResourceCopyOperation> extract_batchable_branch(const CommandList::Commands &commands,
	BatchDirection direction)
{
	if (commands.size() != 1)
		return nullptr;

	auto op = std::dynamic_pointer_cast<ResourceCopyOperation>(commands[0]);
	if (!op || !is_batchable(op.get(), direction))
		return nullptr;

	return op;
}

// A bind batch writes every slot in its range,
// so a chain that may leave its slot alone has to ask for the current binding,
// exactly as a plain unless_null line does.
// That happens when no branch is taken,
// or when an unless_null branch's source turns out to be null.
static bool chain_may_keep_binding(const std::vector<ConditionalSlotBranch> &branches)
{
	for (auto &branch : branches) {
		if (!branch.op || (branch.op->options & ResourceCopyOptions::UNLESS_NULL))
			return true;
	}

	return false;
}

// Appends one entry per branch of a simple if/elif/else chain.
// Fails unless every reachable branch runs exactly one batchable operation,
// on the slot the first branch fixed.
// The final empty else is allowed, and means "leave the current binding",
// which is the same thing unless_null already does for a batch.
static bool collect_conditional_chain(IfCommand *if_cmd, BatchDirection direction, CommandListPhase phase,
	std::vector<ConditionalSlotBranch> &out)
{
	if (expression_reads_pipeline(if_cmd->expression.evaluatable.get()))
		return false;

	auto op = extract_batchable_branch(branch_commands(if_cmd->true_commands_pre,
			if_cmd->true_commands_post, phase), direction);
	if (!op)
		return false;

	// out[0] always carries an operation,
	// since the empty else below is only appended after a real branch,
	// so it is the one that fixed the slot:
	if (!out.empty() && !same_batch_target(op.get(), out[0].op.get(), direction))
		return false;

	out.push_back({ if_cmd, op });

	const CommandList::Commands &else_commands = branch_commands(if_cmd->false_commands_pre,
			if_cmd->false_commands_post, phase);
	if (else_commands.empty()) {
		out.push_back({ nullptr, nullptr });
		return true;
	}

	if (if_cmd->has_nested_else_if) {
		auto nested_if = else_commands.size() == 1
			? std::dynamic_pointer_cast<IfCommand>(else_commands[0]) : nullptr;

		return nested_if && collect_conditional_chain(nested_if.get(), direction, phase, out);
	}

	auto else_op = extract_batchable_branch(else_commands, direction);
	if (!else_op || !same_batch_target(else_op.get(), out[0].op.get(), direction))
		return false;

	out.push_back({ nullptr, else_op });
	return true;
}

// Folds an if/elif/else chain whose every reachable branch drives one slot,
// into a single operation that can take its place inside a batch.
// Returns nullptr when the chain is not shaped for that.
static std::shared_ptr<ResourceCopyOperation> fold_conditional_slot_chain(const std::shared_ptr<IfCommand> &if_cmd,
	BatchDirection direction, CommandListPhase phase)
{
	auto folded = std::make_shared<ConditionalSlotCopyOperation>();

	if (!collect_conditional_chain(if_cmd.get(), direction, phase, folded->branches))
		return nullptr;

	folded->direction = direction;
	if (chain_may_keep_binding(folded->branches))
		folded->options |= ResourceCopyOptions::UNLESS_NULL;
	folded->ini_line = if_cmd->ini_line;
	folded->source_if = if_cmd;

	return folded;
}

// An operation that ends up outside any batch goes back into the list as it was.
// For a folded if/elif/else chain that is the original IfCommand,
// so it runs and logs exactly as before.
static std::shared_ptr<CommandListCommand> unbatched(const std::shared_ptr<ResourceCopyOperation> &op)
{
	if (auto folded = std::dynamic_pointer_cast<ConditionalSlotCopyOperation>(op))
		return folded->source_if;
	return op;
}

// Wraps the operations of a run that fall within [first, last] into a single
// bind / fetch batch and appends it to out. A range holding a single
// operation is not worth a batch, that operation is appended as is.
static void emit_slot_batch(const std::vector<std::shared_ptr<ResourceCopyOperation>> &run, BatchDirection direction,
	unsigned first, unsigned last, bool prefetch_current_bindings, CommandList::Commands &out)
{
	std::shared_ptr<ShaderResourceBatch> batch;
	if (direction == BatchDirection::Bind)
		batch = std::make_shared<ShaderResourceBindBatch>();
	else
		batch = std::make_shared<ShaderResourceFetchBatch>();

	// Operations keep their ini order within the batch, so a slot assigned
	// twice takes the last value just like it would without batching:
	for (auto &op : run) {
		unsigned slot = op->BatchTarget(direction).slot;
		if (slot >= first && slot <= last)
			batch->operations.push_back(op);
	}

	if (batch->operations.size() < 2) {
		out.push_back(unbatched(batch->operations[0]));
		return;
	}

	batch->shader_type = run[0]->BatchTarget(direction).shader_type;
	batch->first_slot = first;
	batch->count = last - first + 1;
	batch->prefetch_current_bindings = prefetch_current_bindings;
	if (direction == BatchDirection::Bind && !prefetch_current_bindings) {
		auto *bind = static_cast<ShaderResourceBindBatch*>(batch.get());
		bind->null_only = std::ranges::all_of(batch->operations, [](const auto &op) {
			return op->src.type == ResourceCopyTargetType::EMPTY;
		});
		bind->fixed_references = std::ranges::all_of(batch->operations, [](const auto &op) {
			return op->fixed_source != nullptr;
		});
	}
	// Shown in the frame analysis log in place of the individual lines:
	batch->ini_line = batch->operations[0]->ini_line + L" ... +" + std::to_wstring(batch->operations.size() - 1);
	out.push_back(batch);
}

// Splits a run of same-stage, same-direction operations into batches and
// appends them to out.
//
// A single XXSetShaderResources call always writes every slot in its range,
// so a batch normally only covers slots the run actually assigns: the run is
// split wherever the (sorted, unique) slot numbers have a gap, and each
// contiguous range becomes its own batch.
//
// unless_null changes that for binds. A slot whose source turned out to be
// null has to keep its current view, and the only way to know that view is
// to XXGetShaderResources the range up front (prefetch_current_bindings).
// Since the current bindings are read anyway, gaps cost nothing extra: the
// gap slots are simply written back with the view they already had, and the
// whole run becomes one batch spanning from the lowest to the highest slot.
static void emit_slot_batches(const std::vector<std::shared_ptr<ResourceCopyOperation>> &run,
	BatchDirection direction, CommandList::Commands &out)
{
	bool prefetch_current_bindings = false;
	std::vector<unsigned> slots;

	for (auto &op : run) {
		slots.push_back(op->BatchTarget(direction).slot);
		if (direction == BatchDirection::Bind && (op->options & ResourceCopyOptions::UNLESS_NULL))
			prefetch_current_bindings = true;
	}
	std::sort(slots.begin(), slots.end());
	slots.erase(std::unique(slots.begin(), slots.end()), slots.end());

	if (prefetch_current_bindings) {
		emit_slot_batch(run, direction, slots.front(), slots.back(), true, out);
		return;
	}

	unsigned first = slots[0];
	for (size_t i = 1; i < slots.size(); i++) {
		if (slots[i] != slots[i - 1] + 1) {
			emit_slot_batch(run, direction, first, slots[i - 1], false, out);
			first = slots[i];
		}
	}
	emit_slot_batch(run, direction, first, slots.back(), false, out);
}

// Optimiser pass: walks the command list once and replaces every run of two
// or more adjacent batchable operations with bind / fetch batches. A run is
// a maximal sequence of consecutive commands that are all batchable binds
// or all batchable fetches for the same shader stage; any other command
// (including a batchable one for another stage or direction) ends it. The
// order of commands is preserved, batches take the place of their first
// operation.
void merge_shader_resource_batches(CommandList *command_list)
{
	CommandList::Commands out;
	std::vector<std::shared_ptr<ResourceCopyOperation>> run;
	BatchDirection run_direction = BatchDirection::Bind;
	wchar_t run_stage = L'\0';
	CommandListPhase phase = command_list->post ? CommandListPhase::Post : CommandListPhase::Pre;

	// Ends the current run: a lone operation goes through unchanged, two or
	// more are handed to emit_slot_batches.
	auto flush = [&]() {
		if (run.size() == 1)
			out.push_back(unbatched(run[0]));
		else if (run.size() > 1)
			emit_slot_batches(run, run_direction, out);
		run.clear();
	};

	for (auto &command : command_list->commands) {
		auto op = std::dynamic_pointer_cast<ResourceCopyOperation>(command);
		BatchDirection direction = BatchDirection::Bind;

		if (op) {
			if (is_batchable_fetch(op.get()))
				direction = BatchDirection::Fetch;
			else if (!is_batchable_bind(op.get()))
				op = nullptr;
		} else if (auto if_cmd = std::dynamic_pointer_cast<IfCommand>(command)) {
			// A chain that targets one fixed slot is folded in,
			// rather than acting as a hard break:
			for (BatchDirection candidate : { BatchDirection::Bind, BatchDirection::Fetch }) {
				op = fold_conditional_slot_chain(if_cmd, candidate, phase);
				if (op) {
					direction = candidate;
					break;
				}
			}
		}

		if (!op) {
			flush();
			out.push_back(command);
			continue;
		}

		wchar_t stage = op->BatchTarget(direction).shader_type;
		if (!run.empty() && (direction != run_direction || stage != run_stage))
			flush();

		run_direction = direction;
		run_stage = stage;
		run.push_back(op);
	}
	flush();

	// Every batch replaces at least two commands, so a shorter list means
	// something was merged:
	if (out.size() != command_list->commands.size()) {
		LogInfo("Merged %Iu slot operations into batches in [%S]\n", command_list->commands.size() - out.size(), command_list->ini_section.c_str());
		command_list->commands = std::move(out);
	}
}

#pragma endregion ShaderResourceBatches


#pragma region CheckTextureOverrideBatches

struct CheckTextureOverrideBatchBindings {
	const std::vector<CheckTextureOverrideBatch::Fetch> &fetches;
	CheckTextureOverrideBatchBindings *parent = nullptr;
	uint32_t fetched = 0;
	// Only fetched ranges are read or released.
	ID3D11ShaderResourceView *views[CheckTextureOverrideBatch::MAX_BINDINGS];
	ID3D11Buffer *buffers[CheckTextureOverrideBatch::MAX_BINDINGS];
	UINT strides[CheckTextureOverrideBatch::MAX_BINDINGS], offsets[CheckTextureOverrideBatch::MAX_BINDINGS];
	DXGI_FORMAT index_format;
	unsigned held_first[CheckTextureOverrideBatch::MAX_BINDINGS], held_count[CheckTextureOverrideBatch::MAX_BINDINGS];

	explicit CheckTextureOverrideBatchBindings(const std::vector<CheckTextureOverrideBatch::Fetch> &fetches)
		: fetches(fetches)
	{
	}

	void Release(uint32_t slots)
	{
		fetched &= ~slots;
		for (unsigned f = 0; slots; ++f, slots >>= 1) {
			if (!(slots & 1))
				continue;
			if (fetches[f].type == ResourceCopyTargetType::SHADER_RESOURCE)
				release_slots(views + held_first[f], held_count[f]);
			else
				release_slots(buffers + held_first[f], held_count[f]);
		}
	}

	void Forget(const CommandListCommand *command)
	{
		if (!command) {
			Release(fetched);
			return;
		}

		uint32_t slots = 0, remaining = fetched;
		for (unsigned f = 0; remaining; ++f, remaining >>= 1) {
			if (!(remaining & 1))
				continue;
			const auto &fetch = fetches[f];
			if (fetch.type != command->bound_type)
				continue;
			if (fetch.type == ResourceCopyTargetType::SHADER_RESOURCE && fetch.shader_type != command->bound_shader_type)
				continue;
			const unsigned first = fetch.first_slot + (held_first[f] - fetch.first_binding);
			if (fetch.type == ResourceCopyTargetType::INDEX_BUFFER
					|| (first < command->bound_first_slot + command->bound_slot_count
						&& command->bound_first_slot < first + held_count[f]))
				slots |= 1u << f;
		}
		Release(slots);
	}
};

// The active chain contains only enclosing batches that still hold bindings.
static void forget_active_check_texture_bindings(CommandListState *state, const CommandListCommand *command)
{
	for (auto **link = &state->active_check_texture_bindings; *link;) {
		auto *bindings = *link;
		bindings->Forget(command);
		if (bindings->fetched)
			link = &bindings->parent;
		else
			*link = bindings->parent;
	}
}

// Whether the slot holds what the game bound there and that is known to match
// nothing, see HackerContext::mGameSrvs:
static bool game_binding_known_miss(HackerContext *context, ResourceCopyTargetType type, int srv_stage_index, unsigned slot)
{
	if (slot >= HackerContext::GAME_BINDING_SLOTS)
		return false;

	switch (type) {
		case ResourceCopyTargetType::SHADER_RESOURCE: {
			if (srv_stage_index < 0 || !(context->mGameSrvsKnown[srv_stage_index] & (1u << slot)))
				return false;
			ID3D11ShaderResourceView *view = context->mGameSrvs[srv_stage_index][slot];
			return !view || TextureOverrideViewKnownMiss(view);
		}
		case ResourceCopyTargetType::VERTEX_BUFFER: {
			if (!(context->mGameVertexBuffersKnown & (1u << slot)))
				return false;
			ID3D11Buffer *buffer = context->mGameVertexBuffers[slot];
			return !buffer || TextureOverrideResourceKnownMiss(buffer);
		}
		default:
			return false;
	}
}

void CheckTextureOverrideBatch::run(CommandListState *state)
{
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_CHECK_BATCH);
	HackerContext *context = state->mHackerContext;
	ID3D11DeviceContext1 *mOrigContext1 = state->mOrigContext1;
	ShimContext *shim = dx12_shim && mOrigContext1 == dx12_shim->shim_context && !VkInDrawScope()
		? dx12_shim->shim_context : NULL;
	// Material remapping and native skin weights can change which binding a check reads.
	size_t first_check = 0;
	const auto *mesh = context->ReplacementMesh(state->call_info);
	if (!mesh && !G->analyse_frame && gLogVerbosity < LogVerbosity::DEBUG
			&& !state->pixel_slots && !state->binding_scope && (!shim || !Dx12InSkinDispatch()) && !can_infer_skin_blend(state))
		first_check = context->CountCachedTextureMisses(checks, state->call_info);
	if (first_check == checks.size())
		return;
	CheckTextureOverrideBatchBindings bindings(fetches);
	const bool track_regions = G->track_region_hashes;
	bool matched = false;
	// With an empty cache, only repeated slots or nested commands can have a result.
	const bool none_noted = context->CheckTextureOverrideResultCount() == 0;
	// See HackerContext::mGameSrvs. Region hashes are looked up by more than
	// the resource, the D3D12 and Vulkan paths do not bind through the
	// context, and frame analysis logs each lookup:
	const bool use_game_bindings = can_use_game_bindings();

	auto run_matches = [&](CheckTextureOverrideCommand *command, TextureOverrideMatches &matches) {
		if (bindings.fetched) {
			if (shim || VkInDrawScope()) {
				bindings.Release(bindings.fetched);
			} else {
				bindings.parent = state->active_check_texture_bindings;
				state->active_check_texture_bindings = &bindings;
			}
		}

		command->RunMatches(state, matches);
		if (state->active_check_texture_bindings == &bindings)
			state->active_check_texture_bindings = bindings.parent;
		matched = true;
	};

	auto *trace = G->analyse_frame ? DesktopAnalysis::commands : nullptr;
	for (size_t i = first_check; i < checks.size() && !state->aborted; i++) {
		const Check &check = checks[i];
		CheckTextureOverrideCommand *command = check.command.get();
		DesktopAnalysis::CommandBatch::Item item(trace, command->ini_line, state->post);
		if (trace)
			trace->Result("no_match");
		const Fetch &fetch = fetches[check.fetch];
		const unsigned base = fetch.type == ResourceCopyTargetType::SHADER_RESOURCE
			? state->resolve_srv_range(fetch.shader_type, fetch.first_slot, fetch.count) : fetch.first_slot;
		if (shim && state->call_info && !state->post && fetch.type == ResourceCopyTargetType::VERTEX_BUFFER && !command->target.slot)
			Dx12CheckSkinPosition();
		if ((mesh && fetch.type != ResourceCopyTargetType::SHADER_RESOURCE) || state->binding_scope || base == UINT_MAX ||
		    (shim && fetch.type == ResourceCopyTargetType::VERTEX_BUFFER && Dx12SkinCheckNeedsNativeWeights(command->target.slot))) {
			bindings.Release(bindings.fetched);
			command->run(state);
			matched = true;
			continue;
		}
		const unsigned b = check.binding;
		ID3D11Resource *resource = NULL;
		UINT stride = 0, offset = 0;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		TextureOverrideMatches matches;

		const bool infer_blend = fetch.type == ResourceCopyTargetType::VERTEX_BUFFER && can_infer_skin_blend(state, command->target.slot);
		const bool memoise = base == fetch.first_slot && !infer_blend;
		if (memoise && (!none_noted || matched || check.repeated) && command->RecallMatches(state, check.slot, &matches)) {
			if (!matches.empty())
				run_matches(command, matches);
			continue;
		}

		COMMAND_LIST_LOG(state, "%S\n", command->ini_line.c_str());
		if (use_game_bindings && !infer_blend && game_binding_known_miss(context, fetch.type, fetch.srv_stage_index, fetch.first_slot + (b - fetch.first_binding))) {
			context->NoteCheckTextureOverrideResult(check.slot, state->call_info, matches);
			continue;
		}
		const bool borrow_buffer = shim && fetch.type != ResourceCopyTargetType::SHADER_RESOURCE;
		const uint32_t bit = 1u << check.fetch;
		if (!borrow_buffer && !(bindings.fetched & bit)) {
			const unsigned first = matched ? check.refetch_first : fetch.first_binding;
			const UINT count = matched ? check.refetch_count : fetch.count;
			const UINT slot = base + (first - fetch.first_binding);

			switch (fetch.type) {
				case ResourceCopyTargetType::SHADER_RESOURCE:
					GetCommandListSrvs(state, fetch.shader_type, slot, count, &bindings.views[first]);
					break;
				case ResourceCopyTargetType::VERTEX_BUFFER:
					mOrigContext1->IAGetVertexBuffers(slot, count, &bindings.buffers[first],
							track_regions ? &bindings.strides[first] : nullptr, track_regions ? &bindings.offsets[first] : nullptr);
					break;
				default: // INDEX_BUFFER
					mOrigContext1->IAGetIndexBuffer(&bindings.buffers[first],
							track_regions ? &bindings.index_format : nullptr, track_regions ? &bindings.offsets[first] : nullptr);
					break;
			}
			bindings.held_first[check.fetch] = first;
			bindings.held_count[check.fetch] = count;
			bindings.fetched |= bit;
		}

		switch (fetch.type) {
			case ResourceCopyTargetType::SHADER_RESOURCE:
				if (bindings.views[b] && !TextureOverrideViewKnownMiss(bindings.views[b]))
					bindings.views[b]->GetResource(&resource);
				break;
			case ResourceCopyTargetType::VERTEX_BUFFER:
				if (borrow_buffer) {
					resource = shim->BorrowVertexBuffer(command->target.slot, &stride, &offset);
				} else {
					resource = bindings.buffers[b];
					if (track_regions) {
						stride = bindings.strides[b];
						offset = bindings.offsets[b];
					}
				}
				break;
			default: // INDEX_BUFFER
				if (borrow_buffer) {
					resource = shim->BorrowIndexBuffer(&format, &offset);
				} else {
					resource = bindings.buffers[b];
					if (track_regions) {
						format = bindings.index_format;
						offset = bindings.offsets[b];
					}
				}
				break;
		}

		if (resource) {
			command->target.MatchTextureOverrides(state, ResourceCopyInfo(resource, nullptr, stride, offset, format), &matches);
			if (infer_blend && matches.empty())
				match_skin_blend(state, matches, command->target.slot);
			if (fetch.type == ResourceCopyTargetType::SHADER_RESOURCE) {
				NoteTextureOverrideViewResource(bindings.views[b], resource);
				resource->Release();
			}
		}

		if (memoise)
			context->NoteCheckTextureOverrideResult(check.slot, state->call_info, matches);
		if (!matches.empty())
			run_matches(command, matches);
	}
	bindings.Release(bindings.fetched);
}

bool CheckTextureOverrideCommand::optimise(HackerDevice *)
{
	static_slot = is_static_pipeline_slot(target);
	if (static_slot && target.type == ResourceCopyTargetType::SHADER_RESOURCE)
		srv_stage_index = static_cast<int8_t>(srv_stage(target.shader_type));
	return static_slot;
}

// Turns a run of batchable checktextureoverride commands into one batch and
// appends it to out. All t slots of a stage are read with a single call that
// spans from the lowest to the highest slot checked, likewise all vb slots.
// A run where that saves no call (no two lines share a stage / kind), or that
// would have to read more slots than a batch holds, is appended unchanged.
static void emit_check_texture_override_batch(const std::vector<std::shared_ptr<CheckTextureOverrideCommand>> &run, CommandList::Commands &out)
{
	auto batch = std::make_shared<CheckTextureOverrideBatch>();
	std::vector<unsigned> last_slots, uses;
	unsigned bindings = 0;
	bool saves_calls = false;

	for (auto &command : run) {
		const ResourceCopyTarget &target = command->target;
		bool is_srv = target.type == ResourceCopyTargetType::SHADER_RESOURCE;
		// Only t slots belong to a stage, and there is just the one ib:
		wchar_t shader_type = is_srv ? target.shader_type : L'\0';
		unsigned slot = (target.type == ResourceCopyTargetType::INDEX_BUFFER) ? 0 : target.slot;
		size_t f;

		for (f = 0; f < batch->fetches.size(); f++) {
			if (batch->fetches[f].type == target.type && batch->fetches[f].shader_type == shader_type)
				break;
		}
		if (f == batch->fetches.size()) {
			batch->fetches.push_back({target.type, shader_type, command->srv_stage_index, slot, 0, 0});
			last_slots.push_back(slot);
			uses.push_back(0);
		}

		batch->fetches[f].first_slot = min(batch->fetches[f].first_slot, slot);
		last_slots[f] = max(last_slots[f], slot);
		if (++uses[f] > 1)
			saves_calls = true;

		// Binding indices are filled in below, once the ranges are known:
		batch->checks.push_back({command, TextureCheckSlot(target), slot, static_cast<uint8_t>(f), 0, 0, false});
	}

	for (size_t f = 0; f < batch->fetches.size(); f++) {
		batch->fetches[f].count = last_slots[f] - batch->fetches[f].first_slot + 1;
		batch->fetches[f].first_binding = bindings;
		bindings += batch->fetches[f].count;
	}

	if (!saves_calls || bindings > CheckTextureOverrideBatch::MAX_BINDINGS) {
		out.insert(out.end(), run.begin(), run.end());
		return;
	}

	unsigned first_remaining[CheckTextureOverrideBatch::MAX_BINDINGS];
	unsigned last_remaining[CheckTextureOverrideBatch::MAX_BINDINGS];
	for (size_t f = 0; f < batch->fetches.size(); f++) {
		const auto &fetch = batch->fetches[f];
		first_remaining[f] = fetch.first_binding + fetch.count - 1;
		last_remaining[f] = fetch.first_binding;
	}

	// After a match the next fetch only needs slots from that check onward.
	for (auto check = batch->checks.rbegin(); check != batch->checks.rend(); ++check) {
		unsigned f = check->fetch;
		const auto &fetch = batch->fetches[f];
		check->binding = fetch.first_binding + (check->binding - fetch.first_slot);
		first_remaining[f] = min(first_remaining[f], check->binding);
		last_remaining[f] = max(last_remaining[f], check->binding);
		check->refetch_first = static_cast<uint8_t>(first_remaining[f]);
		check->refetch_count = static_cast<uint8_t>(last_remaining[f] - first_remaining[f] + 1);
	}

	uint32_t seen = 0;
	for (auto &check : batch->checks) {
		const uint32_t bit = 1u << check.binding;
		check.repeated = (seen & bit) != 0;
		seen |= bit;
	}

	// Shown by the command profiler in place of the individual lines:
	batch->ini_line = run[0]->ini_line + L" ... +" + std::to_wstring(run.size() - 1);
	out.push_back(batch);
}

// Optimiser pass: replaces every run of two or more adjacent batchable
// checktextureoverride commands with a batch. Any other command ends the
// run, since it may change what the slots hold. The order of commands is
// preserved.
void merge_check_texture_override_batches(CommandList *command_list)
{
	CommandList::Commands out;
	std::vector<std::shared_ptr<CheckTextureOverrideCommand>> run;

	auto flush = [&]() {
		if (run.size() == 1)
			out.push_back(run[0]);
		else if (run.size() > 1)
			emit_check_texture_override_batch(run, out);
		run.clear();
	};

	for (auto &command : command_list->commands) {
		auto check = std::dynamic_pointer_cast<CheckTextureOverrideCommand>(command);

		if (check && check->static_slot && (check->srv_stage_index >= 0 || check->target.type == ResourceCopyTargetType::VERTEX_BUFFER
				|| check->target.type == ResourceCopyTargetType::INDEX_BUFFER)) {
			run.push_back(check);
			continue;
		}

		flush();
		out.push_back(command);
	}
	flush();

	if (out.size() != command_list->commands.size()) {
		LogInfo("Merged checktextureoverride commands into batches in [%S], %Iu commands fewer\n", command_list->ini_section.c_str(), command_list->commands.size() - out.size());
		command_list->commands = std::move(out);
	}
}

#pragma endregion CheckTextureOverrideBatches


#pragma region BoundSlots

// True if all the operation ever does to the pipeline is set its destination
// slot. Null does nothing else at all, and a reference to a custom resource
// only takes calls into the device to resolve (creating the resource and a
// view of it at most). DirectX refusing the binding for a resource that is
// bound as an output still only changes that one slot. Copies are left out:
// they come in too many flavours to vouch for here.
static bool binds_destination_only(const ResourceCopyOperation *op)
{
	// Filter and snapshot operations pick their slots when they run
	if (!op->IsBatchable())
		return false;

	if (op->dst.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE || op->dst.slot_expression)
		return false;

	switch (op->dst.type) {
		case ResourceCopyTargetType::SHADER_RESOURCE:
		case ResourceCopyTargetType::CONSTANT_BUFFER:
		case ResourceCopyTargetType::VERTEX_BUFFER:
		case ResourceCopyTargetType::INDEX_BUFFER:
			break;
		default:
			return false;
	}

	if (op->src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
		return false;

	if (op->src.type == ResourceCopyTargetType::EMPTY)
		return true;

	return op->src.type == ResourceCopyTargetType::CUSTOM_RESOURCE
		&& !(op->options & ResourceCopyOptions::COPY_MASK)
		&& !(op->options & ResourceCopyOptions::SET_VIEWPORT);
}

// Optimiser pass: marks the commands that only bind to slots known up front,
// see CommandListCommand::binds_known_slots. Runs after the batches have been
// merged, as a batch binds the slots of all its operations at once.
void note_bound_slots(CommandList *command_list)
{
	for (auto &command : command_list->commands) {
		if (ResourceCopyOperation *op = dynamic_cast<ResourceCopyOperation*>(command.get())) {
			if (!binds_destination_only(op))
				continue;

			op->bound_type = op->dst.type;
			op->bound_shader_type = op->dst.shader_type;
			op->bound_first_slot = op->dst.slot;
			op->bound_slot_count = 1;
			op->binds_known_slots = true;
		} else if (ShaderResourceBindBatch *batch = dynamic_cast<ShaderResourceBindBatch*>(command.get())) {
			bool known = true;

			for (auto &op : batch->operations)
				known = known && binds_destination_only(op.get());
			if (!known)
				continue;

			// Every slot of the range is written, including those
			// that are only put back as they were:
			batch->bound_type = ResourceCopyTargetType::SHADER_RESOURCE;
			batch->bound_shader_type = batch->shader_type;
			batch->bound_first_slot = batch->first_slot;
			batch->bound_slot_count = batch->count;
			batch->binds_known_slots = true;
		}
	}
}

#pragma endregion BoundSlots


#pragma region ConstantAssignmentBatches

void ConstantAssignmentBatch::run(CommandListState *state)
{
	bool params_changed = false;

	if (G->analyse_frame || gLogDebug) {
		for (auto &command : commands) {
			DesktopAnalysis::CommandBatch::Item item(DesktopAnalysis::commands, command->ini_line, state->post);
			command->run(state);
		}
		return;
	}

	// Same as VariableAssignment::run() and ParamOverride::run():
	for (const Assignment &assignment : assignments) {
		if (assignment.var) {
			float orig = assignment.var->fval;

			LogVariableWrite(&assignment.var->fval);
			assignment.var->fval = assignment.val;

			if ((assignment.var->flags & VariableFlags::PERSIST) && assignment.val != orig)
				G->user_config_dirty = true;
		} else {
			float *dest = &writable_ini_param(assignment.param_idx, assignment.param_component);
			float orig = *dest;

			*dest = assignment.val;

			params_changed |= (assignment.val != orig);
		}
	}

	state->update_params |= params_changed;
}

// Fills in the assignment if the command assigns a value that is the same
// every time it runs, which after the expressions have been optimised means
// that a lone value operand is all that is left of its expression.
static bool is_constant_assignment(CommandListCommand *command, ConstantAssignmentBatch::Assignment *assignment)
{
	AssignmentCommand *assignment_command;

	if (VariableAssignment *variable = dynamic_cast<VariableAssignment*>(command)) {
		assignment_command = variable;
		assignment->var = variable->var;
		assignment->param_idx = 0;
		assignment->param_component = NULL;
	} else if (ParamOverride *param = dynamic_cast<ParamOverride*>(command)) {
		assignment_command = param;
		assignment->var = NULL;
		assignment->param_idx = param->param_idx;
		assignment->param_component = param->param_component;
	} else {
		return false;
	}

	CommandListOperand *operand = dynamic_cast<CommandListOperand*>(assignment_command->expression.evaluatable.get());
	if (!operand || operand->type != ParamOverrideType::VALUE)
		return false;

	assignment->val = operand->val;
	return true;
}

// Optimiser pass: replaces every run of two or more adjacent constant
// assignments with a batch. Any other command ends the run. The order of
// commands is preserved, so a variable assigned twice still ends up with the
// last value.
void merge_constant_assignment_batches(CommandList *command_list)
{
	CommandList::Commands out;
	std::shared_ptr<ConstantAssignmentBatch> batch;

	auto flush = [&]() {
		if (!batch)
			return;

		if (batch->commands.size() == 1) {
			out.push_back(batch->commands[0]);
		} else {
			// Shown by the command profiler in place of the individual lines:
			batch->ini_line = batch->commands[0]->ini_line + L" ... +" + std::to_wstring(batch->commands.size() - 1);
			out.push_back(batch);
		}
		batch.reset();
	};

	for (auto &command : command_list->commands) {
		ConstantAssignmentBatch::Assignment assignment;

		if (!is_constant_assignment(command.get(), &assignment)) {
			flush();
			out.push_back(command);
			continue;
		}

		if (!batch)
			batch = std::make_shared<ConstantAssignmentBatch>();
		batch->assignments.push_back(assignment);
		batch->commands.push_back(std::static_pointer_cast<AssignmentCommand>(command));
	}
	flush();

	if (out.size() != command_list->commands.size()) {
		LogInfo("Merged constant assignments into batches in [%S], %Iu commands fewer\n", command_list->ini_section.c_str(), command_list->commands.size() - out.size());
		command_list->commands = std::move(out);
	}
}

#pragma endregion ConstantAssignmentBatches


#pragma region SlotRangeCopyOperation

// Everything bound to a slot range, in the form the XXGet/XXSet calls take
// it. A range is either cb slots or t/u slots, never both, and there are far
// fewer cb slots than resource slots, so only one of the two arrays is in use:
struct SlotRangeBindings {
	const bool is_cb;
	bool assigned[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
	ID3D11View *views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
	ID3D11Buffer *buffers[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};
	UINT cb_offsets[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};
	UINT cb_sizes[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};

	explicit SlotRangeBindings(bool is_cb) : is_cb(is_cb) {}
	SlotRangeBindings(const SlotRangeBindings&) = delete;
	SlotRangeBindings& operator=(const SlotRangeBindings&) = delete;

	// Every view and buffer in here holds a reference:
	~SlotRangeBindings()
	{
		for (ID3D11View *view : views) {
			if (view)
				view->Release();
		}
		for (ID3D11Buffer *buffer : buffers) {
			if (buffer)
				buffer->Release();
		}
	}

	// Leaves the slot at index unbound:
	void Release(unsigned index)
	{
		assigned[index] = true;
		if (is_cb) {
			if (buffers[index])
				buffers[index]->Release();
			buffers[index] = NULL;
			cb_offsets[index] = cb_sizes[index] = 0;
		} else {
			if (views[index])
				views[index]->Release();
			views[index] = NULL;
		}
	}

	// Binds what a deferred single slot operation produced, taking over the
	// reference this range uses and dropping the other:
	void Take(unsigned index, DeferredBinding &binding)
	{
		Release(index);
		if (is_cb) {
			buffers[index] = (ID3D11Buffer*)binding.resource;
			cb_offsets[index] = binding.offset;
			cb_sizes[index] = binding.size;
			if (binding.view)
				binding.view->Release();
		} else {
			views[index] = binding.view;
			if (binding.resource)
				binding.resource->Release();
		}
	}

	// The slot's contents as a copy from it needs them, matching what
	// GetResource() hands a single slot operation. AddRef'd, may be NULL:
	ID3D11Resource* Resource(unsigned index) const
	{
		ID3D11Resource *resource = NULL;

		if (is_cb) {
			resource = buffers[index];
			if (resource)
				resource->AddRef();
		} else if (views[index]) {
			views[index]->GetResource(&resource);
		}

		return resource;
	}
	ID3D11View* View(unsigned index) const { return is_cb ? NULL : views[index]; }
	UINT Offset(unsigned index) const { return is_cb ? cb_offsets[index] : 0; }
	UINT Size(unsigned index) const { return is_cb ? cb_sizes[index] : 0; }
};

// Whole-range pipeline access for the slot types that support ranges.
// Returned views/buffers are AddRef'd like the single slot GetResource().
static void GetSlotRange(CommandListState *state, ResourceCopyTarget &target, unsigned first, unsigned count, SlotRangeBindings &bindings)
{
	ID3D11DeviceContext1 *context = state->mOrigContext1;

	switch (target.type) {
	case ResourceCopyTargetType::SHADER_RESOURCE:
		GetCommandListSrvs(state, target.shader_type, first, count, (ID3D11ShaderResourceView**)bindings.views);
		break;
	case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
		GetUnorderedAccessViewsBatch(context, target.shader_type, first, count, (ID3D11UnorderedAccessView**)bindings.views);
		break;
	case ResourceCopyTargetType::CONSTANT_BUFFER:
		if (state->slot_cache)
			state->slot_cache->GetConstantBuffers(context, target.shader_type, first, count, bindings.buffers, bindings.cb_offsets, bindings.cb_sizes);
		else
			GetConstantBuffersBatch(context, target.shader_type, first, count, bindings.buffers, bindings.cb_offsets, bindings.cb_sizes);
		// Same unit conversion as GetResource(): constants -> bytes
		for (unsigned i = 0; i < count; i++) {
			bindings.cb_offsets[i] *= 16;
			bindings.cb_sizes[i] *= 16;
		}
		break;
	}
}

static bool SetSlotRange(CommandListState *state, ResourceCopyTarget &target, unsigned first, unsigned count, const SlotRangeBindings &bindings)
{
	ID3D11DeviceContext1 *context = state->mOrigContext1;

	// As in SetResource(): a resolve describes what was bound before this.
	invalidate_resolved_resources(state);

	UINT uav_counters[D3D11_1_UAV_SLOT_COUNT]; // TODO: Allow these to be set
	UINT cb_first[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
	UINT cb_counts[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT];
	bool cb_regions = false;
	std::fill_n(uav_counters, D3D11_1_UAV_SLOT_COUNT, (UINT)-1);

	if (target.type == ResourceCopyTargetType::CONSTANT_BUFFER) {
		// Bytes -> constants of 16 bytes each, and a count of 0 is the whole buffer.
		// As in SetResource(), a window is only sent where one was asked for,
		// since a driver may refuse to support constant buffer offsetting:
		for (unsigned i = 0; i < count; i++) {
			cb_first[i] = bindings.cb_offsets[i] / 16;
			cb_counts[i] = bindings.cb_sizes[i] / 16;
			cb_regions |= bindings.cb_sizes[i] != 0;
		}

		// The runtime drops the whole call if any buffer or window in it is invalid:
		if (state->slot_cache && !SlotCache::CanBindConstantBuffers(count, bindings.buffers, cb_first, cb_counts))
			return false;
	}

	switch (target.type) {
	case ResourceCopyTargetType::SHADER_RESOURCE:
		BindCommandListSrvs(state, target.shader_type, first, count, (ID3D11ShaderResourceView *const *)bindings.views, bindings.assigned);
		break;
	case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW:
		// As in SetResource(): the t writes pending until now must land before the outputs change.
		flush_slot_cache(state);
		SetUnorderedAccessViewsBatch(state, target.shader_type, first, count,
				(ID3D11UnorderedAccessView *const *)bindings.views, uav_counters);
		if (state->slot_cache)
			state->slot_cache->OnOutputsChanged();
		break;
	case ResourceCopyTargetType::CONSTANT_BUFFER:
		if (state->slot_cache) {
			state->slot_cache->SetConstantBuffers(target.shader_type, first, count, bindings.buffers, cb_first, cb_counts);
		} else if (cb_regions) {
			for (unsigned i = 0; i < count; i++) {
				if (!bindings.cb_sizes[i])
					cb_counts[i] = D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT;
			}
			SetConstantBufferRegionsBatch(context, target.shader_type, first, count, bindings.buffers, cb_first, cb_counts);
		} else {
			SetConstantBuffersBatch(context, target.shader_type, first, count, bindings.buffers);
		}
		break;
	default:
		return false;
	}
	return true;
}

static CommandListCommand* parse_slot_range_operation(
	const wchar_t* section, ResourceCopyTarget& dst, ResourceCopyTarget& src, ResourceCopyOptions options, CommandList* command_list, const wstring* ini_namespace
)
{
	bool bind = dst.evaluation_mode == ResourceCopyTargetEvaluationMode::SLOT_RANGE;
	ResourceCopyTarget &slots = bind ? dst : src;
	ResourceCopyTarget &other = bind ? src : dst;

	bool other_is_pool = other.type == ResourceCopyTargetType::POOL;

	if (bind) {
		// ps-t[$a:$b] = ref PoolFoo[$c:$d] | ref ResourceFoo | null
		bool src_ok = other_is_pool
			|| (src.type == ResourceCopyTargetType::CUSTOM_RESOURCE && src.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE)
			|| src.type == ResourceCopyTargetType::EMPTY;
		if (!src_ok) {
			LogOverlayW(LOG_WARNING, L"Slot range destination needs a pool, custom resource or null source\n - [%ls] @ [%ls]\n", section, ini_namespace->c_str());
			return nullptr;
		}
	} else if (!other_is_pool) {
		// PoolFoo[$c:$d] = ref ps-t[$a:$b]
		LogOverlayW(LOG_WARNING, L"Slot range source needs a pool destination\n - [%ls] @ [%ls]\n", section, ini_namespace->c_str());
		return nullptr;
	}

	// Each side states its own bounds, so that a range is visible in the ini
	// line without reading the other side of the assignment:
	if (other_is_pool && other.evaluation_mode != ResourceCopyTargetEvaluationMode::POOL_RANGE) {
		LogOverlayW(LOG_WARNING, L"A pool opposite a slot range needs explicit bounds\n - [%ls] @ [%ls]\n", section, ini_namespace->c_str());
		return nullptr;
	}

	// Same defaults as parse_resource_copy_operation: binding a custom
	// resource is a reference, fetching into one is a full copy.
	if (!(options & ResourceCopyOptions::COPY_TYPE_MASK))
		options |= bind ? ResourceCopyOptions::REFERENCE : ResourceCopyOptions::COPY;

	if (bind && src.type != ResourceCopyTargetType::EMPTY && (options & ResourceCopyOptions::REFERENCE)) {
		// Same parse time bind flag propagation as parse_resource_copy_operation:
		D3D11_RESOURCE_MISC_FLAG misc_flags = (D3D11_RESOURCE_MISC_FLAG)0;
		D3D11_BIND_FLAG bind_flags = dst.BindFlags(NULL, &misc_flags);
		bool ok = src.type == ResourceCopyTargetType::POOL
			? src.custom_resource_pool->PropagateFlags(bind_flags, misc_flags)
			: src.GetCustomResource(nullptr, true)->AddFlags(bind_flags, misc_flags, true);
		if (!ok) {
			LogOverlayW(LOG_WARNING, L"Slot range source has incompatible bind flags\n - [%ls] @ [%ls]\n", section, ini_namespace->c_str());
			return nullptr;
		}
	}

	SlotRangeCopyOperation* operation = new SlotRangeCopyOperation();
	operation->src = std::move(src);
	operation->dst = std::move(dst);
	operation->options = options;
	return operation;
}

SlotRangeCopyOperation::~SlotRangeCopyOperation()
{
	for (ID3D11View *view : cached_views) {
		if (view)
			view->Release();
	}
}

bool SlotRangeCopyOperation::optimise(HackerDevice *device)
{
	bool ret = false;
	for (ResourceCopyTarget *target : { &src, &dst }) {
		if (target->range_start)
			ret = target->range_start->optimise(device) || ret;
		if (target->range_end)
			ret = target->range_end->optimise(device) || ret;
	}
	return ret;
}

// View of the slot's type for resource, AddRef'd. Prefers the source's own
// view when it is already of that type (e.g. the SRV saved from this very
// slot), otherwise creates one and caches it per slot.
ID3D11View* SlotRangeCopyOperation::ViewForSlot(CommandListState *state, unsigned index, ID3D11Resource *resource, ID3D11View *src_view)
{
	if (src_view && ViewMatchesResource(state, src_view, resource)) {
		REFIID iid = dst.type == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW
			? __uuidof(ID3D11UnorderedAccessView) : __uuidof(ID3D11ShaderResourceView);
		void *typed = NULL;
		if (SUCCEEDED(src_view->QueryInterface(iid, &typed)))
			return (ID3D11View*)typed;
	}

	if (cached_views.size() <= index)
		cached_views.resize(index + 1, nullptr);

	if (cached_views[index]) {
		if (ViewMatchesResource(state, cached_views[index], resource)) {
			cached_views[index]->AddRef();
			return cached_views[index];
		}
		cached_views[index]->Release();
		cached_views[index] = NULL;
	}

	// Nothing to describe the resource with:
	// a range binds whole elements, and a buffer one would have come with a view of its own above.
	ID3D11View *view = CreateCompatibleView(&dst, resource, state, ResourceCopyInfo(), options);
	if (view) {
		cached_views[index] = view;
		view->AddRef();
	}
	return view;
}

// Per slot ResourceCopyOperation for anything the plain ref path can't do
// (copy, resolve_msaa, raw, ...). Created on first use; the fixed slot side
// is set up here, the custom resource side is set per run.
ResourceCopyOperation* SlotRangeCopyOperation::SlotOp(unsigned index, unsigned slot)
{
	bool bind = dst.evaluation_mode == ResourceCopyTargetEvaluationMode::SLOT_RANGE;

	if (slot_ops.size() <= index)
		slot_ops.resize(index + 1);

	if (!slot_ops[index]) {
		auto op = std::make_unique<ResourceCopyOperation>();
		ResourceCopyTarget &op_slot = bind ? op->dst : op->src;
		ResourceCopyTarget &op_resource = bind ? op->src : op->dst;
		const ResourceCopyTarget &range = bind ? dst : src;

		op_slot.type = range.type;
		op_slot.shader_type = range.shader_type;
		op_slot.max_slot = range.max_slot;
		op_resource.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
		op->options = options;
		op->ini_line = ini_line;
		slot_ops[index] = std::move(op);
	}

	(bind ? slot_ops[index]->dst : slot_ops[index]->src).slot = slot;
	return slot_ops[index].get();
}

bool SlotRangeCopyOperation::UsesSlotOps() const
{
	static const int plain_ref = (int)ResourceCopyOptions::REFERENCE
		| (int)ResourceCopyOptions::UNLESS_NULL
		| (int)ResourceCopyOptions::NO_VIEW_CACHE;
	return ((int)options & ~plain_ref) && src.type != ResourceCopyTargetType::EMPTY;
}

// Frame analysis log line per slot. Guarded so the name formatting isn't
// paid for on every run:
#define SLOT_RANGE_LOG(state, fmt, ...) \
	do { \
		if (G->analyse_frame) \
			COMMAND_LIST_LOG(state, fmt, __VA_ARGS__); \
	} while (0)

// "copy" or "ref" for the frame analysis log:
static const char* copy_type_name(ResourceCopyOptions options)
{
	return (options & ResourceCopyOptions::COPY_MASK) ? "copy" : "ref";
}

// The pool element paired with the slot at `index` in the range. Range bounds
// are element indices on every pool type, so this bypasses the fifo /
// spatial key lookup (use_ring_index):
static CustomResource* pool_element(CustomResourcePool *pool, int pool_first, unsigned index, bool is_assignment)
{
	// GetResource(id, template_lookup, use_ring_index, is_assignment):
	return pool->GetResource((float)(pool_first + (int)index), false, true, is_assignment);
}

// "ps-t3" for the frame analysis log:
static std::string slot_log_name(const ResourceCopyTarget &target, unsigned slot)
{
	const char *kind = target.type == ResourceCopyTargetType::CONSTANT_BUFFER ? "cb"
		: target.type == ResourceCopyTargetType::UNORDERED_ACCESS_VIEW ? "u" : "t";
	char buf[16];
	_snprintf_s(buf, sizeof(buf), _TRUNCATE, "%cs-%s%u", (char)target.shader_type, kind, slot);
	return buf;
}

// Runs a regular single slot operation for one slot of the range, and takes
// the binding it would have made for SetSlotRange to apply with the rest.
void SlotRangeCopyOperation::BindSlotOp(CommandListState *state, SlotRangeBindings &bindings, unsigned index, unsigned slot, CustomResource *source)
{
	ResourceCopyOperation *op = SlotOp(index, slot);
	ResourceCopyInfo src_info;
	DeferredBinding binding;

	SLOT_RANGE_LOG(state, "  %s = %s %S\n", slot_log_name(dst, slot).c_str(), copy_type_name(options), source ? source->name.c_str() : L"null");

	op->src.SetCustomResource(source);
	// Same as ResourceCopyOperation::run() without the log line; its own
	// lines are nested under the one above:
	src_info.resource = op->src.GetResource(state, &src_info, (options & ResourceCopyOptions::REFERENCE) ? &op->dst : NULL);
	state->extra_indent += 2;
	op->CopyResourceToResource(state, src_info, &binding);
	state->extra_indent -= 2;
	if (src_info.view)
		src_info.view->Release();
	if (src_info.resource)
		src_info.resource->Release();

	// Nothing assigned means unless_null found a null source and the slot
	// keeps whatever it was bound to:
	if (binding.assigned)
		bindings.Take(index, binding);
}

// Binds the source resource itself, through a view of the slot's type where
// the slot takes one.
void SlotRangeCopyOperation::BindSlotRef(CommandListState *state, SlotRangeBindings &bindings, unsigned index, unsigned slot, CustomResource *source)
{
	ID3D11Resource *resource = NULL;
	ID3D11View *src_view = NULL;

	if (source) {
		ResourceCopyTarget element;
		element.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
		element.SetCustomResource(source);
		ResourceCopyInfo element_info;
		resource = element.GetResource(state, &element_info, &dst);
		src_view = element_info.view;
	}

	if (!resource) {
		if (src.type == ResourceCopyTargetType::EMPTY)
			SLOT_RANGE_LOG(state, "  %s = null\n", slot_log_name(dst, slot).c_str());
		else
			SLOT_RANGE_LOG(state, "  %s = %s %S: source is NULL%s\n", slot_log_name(dst, slot).c_str(), copy_type_name(options),
				source ? source->name.c_str() : L"null", (options & ResourceCopyOptions::UNLESS_NULL) ? ", keeping current binding" : "");
		if (!(options & ResourceCopyOptions::UNLESS_NULL))
			bindings.Release(index);
		return;
	}

	SLOT_RANGE_LOG(state, "  %s = ref %S\n", slot_log_name(dst, slot).c_str(), source->name.c_str());

	// Same accounting as a single-slot "ref" copy (CopyResourceToResource):
	Profiling::resource_reference_copies++;

	bindings.Release(index);
	if (bindings.is_cb) {
		bindings.buffers[index] = (ID3D11Buffer*)resource; // takes the GetResource() reference
	} else {
		bindings.views[index] = ViewForSlot(state, index, resource, src_view);
		resource->Release();
	}

	if (src_view)
		src_view->Release();
}

void SlotRangeCopyOperation::RunBind(CommandListState *state, unsigned first, unsigned count, int pool_first)
{
	SlotRangeBindings bindings(dst.type == ResourceCopyTargetType::CONSTANT_BUFFER);
	bool use_slot_ops = UsesSlotOps();

	// Slots kept by unless_null are rebound exactly as fetched, including a
	// cb region the game bound with XXSetConstantBuffers1:
	if (options & ResourceCopyOptions::UNLESS_NULL)
		GetSlotRange(state, dst, first, count, bindings);

	// A single custom resource (ResourceFoo or PoolFoo[$i]) goes to every slot:
	CustomResource *single_source = NULL;
	if (src.type == ResourceCopyTargetType::CUSTOM_RESOURCE)
		single_source = src.GetCustomResource(state);

	for (unsigned i = 0; i < count; i++) {
		CustomResource *source = src.type == ResourceCopyTargetType::POOL
			? pool_element(src.custom_resource_pool, pool_first, i, false) : single_source;

		if (use_slot_ops)
			BindSlotOp(state, bindings, i, first + i, source);
		else
			BindSlotRef(state, bindings, i, first + i, source);
	}

	const bool bound = SetSlotRange(state, dst, first, count, bindings);
	if (bound && G->analyse_frame && DesktopAnalysis::commands) {
		const char *result = state->slot_cache || state->mHackerContext->IsDx12ShimContext() ? "staged" : "issued";
		for (unsigned i = 0; i < count; ++i) {
			if (!bindings.assigned[i])
				continue;
			DesktopAnalysis::CommandBatch::Item item(DesktopAnalysis::commands, ini_line, state->post);
			DesktopAnalysis::commands->Bind(slot_log_name(dst, first + i), result);
		}
	}

	if (options & ResourceCopyOptions::NO_VIEW_CACHE) {
		for (ID3D11View *&view : cached_views) {
			if (view) view->Release();
			view = NULL;
		}
	}
}

// Hands one slot's contents to a regular single slot operation, which is what
// ResourceCopyOperation::run() does for a slot source.
void SlotRangeCopyOperation::FetchSlotOp(CommandListState *state, const SlotRangeBindings &bindings, unsigned index, unsigned slot, CustomResource *element, ID3D11Resource *resource)
{
	ResourceCopyOperation *op = SlotOp(index, slot);

	SLOT_RANGE_LOG(state, "  %S = %s %s\n", element->name.c_str(), copy_type_name(options), slot_log_name(src, slot).c_str());

	ResourceCopyInfo src_info(resource, bindings.View(index));
	src_info.offset = bindings.Offset(index);
	src_info.size = bindings.Size(index);

	op->dst.SetCustomResource(element);
	// Its own lines are nested under the one above:
	state->extra_indent += 2;
	op->CopyResourceToResource(state, src_info);
	state->extra_indent -= 2;
}

// Stores one slot's contents in the pool element,
// as "PoolFoo[n] = ref <slot>" would.
void SlotRangeCopyOperation::FetchSlotRef(CommandListState *state, const SlotRangeBindings &bindings, unsigned index, unsigned slot, CustomResource *element, ID3D11Resource *resource)
{
	ResourceCopyTarget target;

	SLOT_RANGE_LOG(state, "  %S = ref %s%s\n", element->name.c_str(), slot_log_name(src, slot).c_str(), resource ? "" : ": source is NULL");

	// Same accounting as a single-slot "ref" copy (CopyResourceToResource):
	if (resource)
		Profiling::resource_reference_copies++;

	target.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
	target.SetCustomResource(element);
	ID3D11View *view = bindings.View(index);
	UINT view_offset = bindings.Offset(index);
	UINT view_size = bindings.Size(index);
	if (resource) {
		const ViewInfo info = GetViewInfo(src.type, view);
		if (info.is_buffer_view) {
			UINT stride = dxgi_format_size(info.format);
			if (!stride) {
				D3D11_BUFFER_DESC desc;
				static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
				stride = desc.StructureByteStride;
			}
			view_offset = info.first_element * stride;
			view_size = info.num_elements * stride;
		}
		if (G->cache_resource_data != DataCacheBindFlags::INVALID) {
			if (custom_resource_undo_log)
				SaveCustomResourceForUndo(element);
			if (is_shim_device(state->mOrigDevice1))
				element->SetHandleInfo(resource, view_offset, view_size, nullptr, view_offset);
			else
				element->SetHashReference(resource, view_offset, view_size);
		}
	}
	target.SetResource(state, ResourceCopyInfo(resource, view, 0, view_offset, DXGI_FORMAT_UNKNOWN, bindings.Size(index)));
}

void SlotRangeCopyOperation::RunFetch(CommandListState *state, unsigned first, unsigned count, int pool_first)
{
	SlotRangeBindings bindings(src.type == ResourceCopyTargetType::CONSTANT_BUFFER);
	bool use_slot_ops = UsesSlotOps();

	GetSlotRange(state, src, first, count, bindings);

	for (unsigned i = 0; i < count; i++) {
		ID3D11Resource *resource = bindings.Resource(i);

		// unless_null must leave the element exactly as it was, so bail
		// before resolving it: the lookup below is an assignment, which
		// postpones the element's expiration and can lazily create its
		// resource even though nothing is written to it.
		if (!resource && (options & ResourceCopyOptions::UNLESS_NULL)) {
			SLOT_RANGE_LOG(state, "  %S[%d] = %s %s: source is NULL, keeping current resource\n",
				dst.custom_resource_pool->name.c_str(), pool_first + (int)i, copy_type_name(options), slot_log_name(src, first + i).c_str());
			continue;
		}

		CustomResource *element = pool_element(dst.custom_resource_pool, pool_first, i, true);

		if (use_slot_ops)
			FetchSlotOp(state, bindings, i, first + i, element, resource);
		else
			FetchSlotRef(state, bindings, i, first + i, element, resource);

		if (resource)
			resource->Release();
	}
}

void SlotRangeCopyOperation::run(CommandListState *state)
{
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_BINDINGS);
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	bool bind = dst.evaluation_mode == ResourceCopyTargetEvaluationMode::SLOT_RANGE;
	ResourceCopyTarget &slots = bind ? dst : src;
	ResourceCopyTarget &other = bind ? src : dst;
	bool has_pool = other.type == ResourceCopyTargetType::POOL;
	int slot_first = 0, pool_first = 0;
	unsigned count = 0, pool_count = 0;

	if (!slots.ResolveRange(state, &slot_first, &count))
		return;

	if (has_pool) {
		if (!other.ResolveRange(state, &pool_first, &pool_count))
			return;
		if (pool_count != count) {
			LogOverlayW(LOG_WARNING, L"Slot range and pool range sizes differ (%u vs %u)\n - [%ls]\n", count, pool_count, ini_line.c_str());
			return;
		}
	}

	unsigned first = (unsigned)slot_first;

	if (bind)
		RunBind(state, first, count, pool_first);
	else
		RunFetch(state, first, count, pool_first);
}

#pragma endregion SlotRangeCopyOperation

bool PoolRangeCopyOperation::optimise(HackerDevice *device)
{
	bool optimised = false;
	for (ResourceCopyTarget *target : { &src, &dst }) {
		optimised |= target->range_start->optimise(device);
		optimised |= target->range_end->optimise(device);
	}
	return optimised;
}

void PoolRangeCopyOperation::run(CommandListState *state)
{
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_COPY);
	COMMAND_LIST_LOG(state, "%S\n", ini_line.c_str());

	int src_first = 0, dst_first = 0;
	unsigned count = 0, dst_count = 0;
	if (!src.ResolveRange(state, &src_first, &count) || !dst.ResolveRange(state, &dst_first, &dst_count))
		return;
	if (count != dst_count) {
		LogOverlayW(LOG_WARNING, L"Pool range sizes differ (%u vs %u)\n - [%ls]\n", dst_count, count, ini_line.c_str());
		return;
	}

	CustomResourcePool *src_pool = src.custom_resource_pool->ResolvePool();
	CustomResourcePool *dst_pool = dst.custom_resource_pool->ResolvePool();
	const auto src_size = static_cast<unsigned>(src_pool->GetPoolSize());
	const auto dst_size = static_cast<unsigned>(dst_pool->GetPoolSize());
	const auto wrap_index = [](int index, unsigned size) {
		const int64_t remainder = static_cast<int64_t>(index) % size;
		return static_cast<unsigned>(remainder < 0 ? remainder + size : remainder);
	};
	const unsigned src_start = wrap_index(src_first, src_size);
	const unsigned dst_start = wrap_index(dst_first, dst_size);

	bool backwards = false;
	if (src_pool == dst_pool) {
		const unsigned distance = (dst_start + src_size - src_start) % src_size;
		if (distance == 0)
			return;
		backwards = distance < count;
		// If the ranges overlap on both sides of the ring, either direction would overwrite a source element.
		if (backwards && src_size - distance < count) {
			LogOverlayW(LOG_WARNING, L"Pool range wraps onto itself, skipping the copy\n - [%ls]\n", ini_line.c_str());
			return;
		}
	}

	ResourceCopyOperation element_copy;
	element_copy.options = options;
	element_copy.src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
	element_copy.dst.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
	for (unsigned i = 0; i < count; ++i) {
		const unsigned index = backwards ? count - 1 - i : i;
		const unsigned src_index = (src_start + index) % src_size;
		const unsigned dst_index = (dst_start + index) % dst_size;
		element_copy.src.SetCustomResource(pool_element(src_pool, 0, src_index, false));
		element_copy.dst.SetCustomResource(dst_pool->resource_template);

		ResourceCopyInfo source;
		Microsoft::WRL::ComPtr<ID3D11View> view;
		Microsoft::WRL::ComPtr<ID3D11Resource> resource;
		resource.Attach(element_copy.src.GetResource(state, &source,
			(options & ResourceCopyOptions::REFERENCE) ? &element_copy.dst : nullptr));
		view.Attach(source.view);
		source.resource = resource.Get();

		// Resolving a destination for assignment can refresh its expiration and change its element type.
		if (!resource && (options & ResourceCopyOptions::UNLESS_NULL))
			continue;

		COMMAND_LIST_LOG(state, "  %S[%u] = %s %S[%u]\n", dst_pool->name.c_str(), dst_index,
			copy_type_name(options), src_pool->name.c_str(), src_index);
		element_copy.dst.SetCustomResource(pool_element(dst_pool, 0, dst_index, true));
		element_copy.CopyResourceToResource(state, source);
	}
}

