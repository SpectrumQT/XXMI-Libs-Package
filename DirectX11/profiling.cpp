#include "profiling.h"
#include "ShaderCache.h"
#include "ShaderStats.h"
#include "RenderTrace.h"
#include "globals.h"
#include "dx12/Bridge.h"
#include "WaitTiming.h"
#include "desktop/Profile.h"
#include "desktop/Channel.h"
#include <mutex>

#include <algorithm>
#include <atomic>
#include <unordered_map>
#include <variant>

void ShaderStats::report(unsigned frame)
{
	RenderTrace::flush_draws();
	if (auto start = RenderTrace::now())
		RenderTrace::record(start, "Shader.MemoryHits", frame, RenderTrace::regex_hits.exchange(0, std::memory_order_relaxed));
	if (!enabled.load(std::memory_order_relaxed) || (frame > 4 && frame % 300))
		return;
	LARGE_INTEGER frequency;
	QueryPerformanceFrequency(&frequency);
	LogInfo("Shader cache at frame %u: memory hits %llu, disk hits %llu, pending draws %llu\n",
		frame, memory_hits.count.load(), disk_hits.count.load(), pending_draws.count.load());
	LogInfo("  Shader selection: game draws %llu, mod batches %llu, classifications %llu, rejections %llu, probes %llu, callbacks %llu, callback plans %llu, selections %llu, variants %llu\n",
		game_draws.count.load(), mod_batches.count.load(), classifications.count.load(), rejections.count.load(),
		patch_probes.count.load(), callback_evaluations.count.load(), callback_plans.count.load(),
		selections.count.load(), variants.count.load());
	LogInfo("  Shader cache misses: unavailable %llu, invalid file %llu, DXBC assembly mismatch %llu\n",
		unavailable.count.load(), invalid_files.count.load(), assembly_mismatch.count.load());
	LogInfo("  Shader cache bytes: retained %llu, peak %llu, queued peak %llu, merged %llu, dropped %llu, evicted %llu\n",
		ShaderCache::retained_bytes.load(), ShaderCache::peak_retained.load(), ShaderCache::peak_queued.load(),
		ShaderCache::merged.load(), ShaderCache::dropped.load(), ShaderCache::evicted.load());
	auto log = [&](const char *name, const Metric &metric) {
		if (auto count = metric.count.load())
			LogInfo("  Shader %s: %llu (%.3f ms)\n", name, count, metric.ticks.load() * 1000.0 / frequency.QuadPart);
	};
	LogInfo("  Shader recovery: failed %llu, retried %llu, recovered %llu, layout full %llu, missing source %llu, evidence %016llx\n",
		failures.count.load(), retries.count.load(), recovered.count.load(), layout_full.count.load(), missing_sources.count.load(), evidence_revision.load());
	LogInfo("  Shader source bytes: live %llu, pinned %llu, peak %llu\n", source_bytes.load(), pinned_source_bytes.load(), peak_source_bytes.load());
	log("access analysis", access_analysis);
	log("read", reads);
	log("write", writes);
	log("preprocess", preprocess);
	log("include read", includes);
	Metric compile;
	for (auto *part : {&fxc, &dxil, &spirv, &spirv_probe, &signature_fit}) {
		compile.count += part->count.load();
		compile.ticks += part->ticks.load();
	}
	log("compile", compile);
	log("candidate evaluation", inference);
	if (inference.count.load())
		LogInfo("  Shader candidates: unique %llu, ranked %llu, ambiguous %llu, insufficient evidence %llu, no match %llu, invalid %llu, emission failed %llu\n",
			unique_matches.count.load(), ranked_matches.count.load(), ambiguous_matches.count.load(), weak_matches.count.load(),
			no_matches.count.load(), invalid_matches.count.load(), emission_failures.count.load());
	log("FXC", fxc);
	log("DXIL", dxil);
	log("SPIR-V", spirv);
	log("SPIR-V probe", spirv_probe);
	log("signature fit compile", signature_fit);
	log("foreground DXC source read", dxc_source_read);
	log("signature fit lock wait", fit_wait);
	log("regex JIT", jit);
	log("DXIL first use at link", dxil_link);
	log("DXIL first use at draw", dxil_draw);
	log("DXIL first use on worker", dxil_prepare);
	log("DXIL concurrent wait", dxil_wait);
	LogInfo("  Shader pipeline prepared hits %llu, queue full %llu, worker submission failures %llu\n",
		pipeline_hits.count.load(), queue_full.count.load(), submit_failed.count.load());
	log("first use", first_use);
	log("preparation", prepare);
	log("pipeline preparation", pipeline_prepare);
	if (auto count = prepared_hits.count.load())
		LogInfo("  Shader prepared hits: %llu\n", count);
	log("assemble", assembly);
	log("patch", patch);
	log("validate", validate);
	log("disassemble", disassemble);
	log("reflect", reflect);
	log("driver", driver);
	log("queue wait", queue_wait);
	log("draw wait", draw_wait);
}

void Profiling::Overhead::clear()
{
	cpu.QuadPart = 0;
	count = 0;
	hits = 0;
}

namespace Profiling {
	Mode mode;
	Overhead present_overhead;
	Overhead overlay_overhead;
	Overhead draw_overhead;
	Overhead map_overhead;
	Overhead hash_tracking_overhead;
	Overhead region_tracking_overhead;
	Overhead stat_overhead;
	Overhead shaderregex_overhead;
	Overhead cursor_overhead;
	wstring text;
	wstring cto_warning;
	INT64 interval;
	bool freeze;

	Overhead shader_hash_lookup_overhead;
	Overhead shader_reload_lookup_overhead;
	Overhead shader_original_lookup_overhead;
	Overhead shaderoverride_lookup_overhead;
	Overhead texture_handle_info_lookup_overhead;
	Overhead textureoverride_lookup_overhead;
	Overhead resource_pool_lookup_overhead;
	Overhead texture_override_fuzzy_match_overhead;
	Overhead texture_override_candidates_lookup_overhead;

	unsigned resource_full_copies;
	unsigned resource_reference_copies;
	unsigned inter_device_copies;
	unsigned msaa_resolutions;
	unsigned buffer_region_copies;
	unsigned views_cleared;
	unsigned shader_resource_bind_calls;
	unsigned shader_resource_slots_bound;
	unsigned constant_buffer_bind_calls;
	unsigned constant_buffer_slots_bound;
	unsigned resources_created;
	unsigned resources_shared;
	unsigned resource_pool_swaps;
	unsigned max_copies_per_frame_exceeded;
	unsigned injected_draw_calls;
	unsigned skipped_draw_calls;
	unsigned max_executions_per_frame_exceeded;
	unsigned iniparams_updates;
	unsigned video_frames_shown;
	unsigned video_frames_late;
}

static LARGE_INTEGER profiling_start_time;
static unsigned start_frame_no;

static const struct D3D11_QUERY_DESC query_timestamp = {
	D3D11_QUERY_TIMESTAMP,
	0,
};

static std::unordered_set<CommandList*> warned_cto_command_lists;

static void cto_warn_post_commands(CommandList *command_list)
{
	IfCommand *if_command;
	RunExplicitCommandList *run_command;

	// Only visit each command list at most once both to keep the list
	// shorter and make sure we can't enter an infinite recursion if a list
	// calls itself:
	if (warned_cto_command_lists.count(command_list))
		return;
	warned_cto_command_lists.insert(command_list);

	for (auto &command : command_list->commands) {
		if_command = dynamic_cast<IfCommand*>(command.get());
		if (if_command) {
			// If commands aren't the culprits - it's whatever
			// stopped their post phases from being optimised out
			// we should warn about:
			cto_warn_post_commands(if_command->true_commands_post.get());
			cto_warn_post_commands(if_command->false_commands_post.get());
		} else
			Profiling::cto_warning += command->ini_line + L"\n";

		run_command = dynamic_cast<RunExplicitCommandList*>(command.get());
		if (run_command) {
			// Run commands can be the culprits themselves, or
			// what they contain, so list the run command and
			// recurse into the command lists it calls:
			if (run_command->run_pre_and_post_together)
				cto_warn_post_commands(&run_command->command_list_section->command_list);
			cto_warn_post_commands(&run_command->command_list_section->post_command_list);
		}
	}
}

void Profiling::update_cto_warning(bool warn)
{
	Profiling::cto_warning.clear();

	if (!warn)
		return;

	Profiling::cto_warning = L"\nThe following commands prevented optimising out all implicit post checktextureoverrides:\n";
	warned_cto_command_lists.clear();

	for (auto &tolkv : G->mTextureOverrideMap) {
		for (TextureOverride &to : tolkv.second)
			cto_warn_post_commands(&to.post_command_list);
	}
	for (auto &tof : G->mFuzzyTextureOverrides)
		cto_warn_post_commands(&tof->texture_override->post_command_list);

	LogInfoNoNL("%S", Profiling::cto_warning.c_str());
}

static void update_txt_cto_warning()
{
	Profiling::text += L" (post [TextureOverride] commands):\n" + Profiling::cto_warning;
}

static void update_txt_summary(LARGE_INTEGER collection_duration, LARGE_INTEGER freq, unsigned frames)
{
	LARGE_INTEGER present_overhead = {0};
	LARGE_INTEGER command_list_overhead = {0};
	LARGE_INTEGER overlay_overhead;
	LARGE_INTEGER draw_overhead;
	LARGE_INTEGER map_overhead;
	LARGE_INTEGER hash_tracking_overhead;
	LARGE_INTEGER region_tracking_overhead;
	LARGE_INTEGER stat_overhead;
	LARGE_INTEGER shaderregex_overhead;
	LARGE_INTEGER cursor_overhead;
	LARGE_INTEGER shader_hash_lookup_overhead;
	LARGE_INTEGER shader_reload_lookup_overhead;
	LARGE_INTEGER shader_original_lookup_overhead;
	LARGE_INTEGER shaderoverride_lookup_overhead;
	LARGE_INTEGER texture_handle_info_lookup_overhead;
	LARGE_INTEGER textureoverride_lookup_overhead;
	LARGE_INTEGER resource_pool_lookup_overhead;
	LARGE_INTEGER texture_override_fuzzy_match_overhead;
	LARGE_INTEGER texture_override_candidates_lookup_overhead;
	wchar_t buf[1024];

	// The overlay overhead should be a subset of the present overhead, but
	// given that it includes the overhead of drawing the profiling HUD we
	// want it counted separately. The > check is to stop the case where
	// the profiling overlay was only just turned on and the first frame
	// won't have counted any present overhead yet, but will have counted
	// overlay overhead:
	if (Profiling::present_overhead.cpu.QuadPart > Profiling::overlay_overhead.cpu.QuadPart)
		present_overhead.QuadPart = Profiling::present_overhead.cpu.QuadPart - Profiling::overlay_overhead.cpu.QuadPart;

	for (CommandList *command_list : command_lists_profiling)
		command_list_overhead.QuadPart += command_list->time_spent_exclusive.QuadPart;

	present_overhead.QuadPart = present_overhead.QuadPart * 1000000 / freq.QuadPart;
	command_list_overhead.QuadPart = command_list_overhead.QuadPart * 1000000 / freq.QuadPart;
	overlay_overhead.QuadPart = Profiling::overlay_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	draw_overhead.QuadPart = Profiling::draw_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	map_overhead.QuadPart = Profiling::map_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	hash_tracking_overhead.QuadPart = Profiling::hash_tracking_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	region_tracking_overhead.QuadPart = Profiling::region_tracking_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	stat_overhead.QuadPart = Profiling::stat_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	shaderregex_overhead.QuadPart = Profiling::shaderregex_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	cursor_overhead.QuadPart = Profiling::cursor_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;

	shader_hash_lookup_overhead.QuadPart = Profiling::shader_hash_lookup_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	shader_reload_lookup_overhead.QuadPart = Profiling::shader_reload_lookup_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	shader_original_lookup_overhead.QuadPart = Profiling::shader_original_lookup_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	shaderoverride_lookup_overhead.QuadPart = Profiling::shaderoverride_lookup_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	texture_handle_info_lookup_overhead.QuadPart = Profiling::texture_handle_info_lookup_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	textureoverride_lookup_overhead.QuadPart = Profiling::textureoverride_lookup_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	resource_pool_lookup_overhead.QuadPart = Profiling::resource_pool_lookup_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	texture_override_fuzzy_match_overhead.QuadPart = Profiling::texture_override_fuzzy_match_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;
	texture_override_candidates_lookup_overhead.QuadPart = Profiling::texture_override_candidates_lookup_overhead.cpu.QuadPart * 1000000 / freq.QuadPart;

	Profiling::text += L" (CPU Performance Summary):\n";
	_snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE,
			    L"     Present overhead: %7.2fus/frame ~%ffps\n"
			    L"     Overlay overhead: %7.2fus/frame ~%ffps\n"
			    L"   Draw call overhead: %7.2fus/frame ~%ffps\n"
			    L"  Command lists total: %7.2fus/frame ~%ffps\n"
			    L"   Map/Unmap overhead: %7.2fus/frame ~%ffps\n"
			    L"track_texture_updates: %7.2fus/frame ~%ffps (%u/%u hits/frame)\n"
		        L"  track_region_hashes: %7.2fus/frame ~%ffps\n"
			    L"  dump_usage overhead: %7.2fus/frame ~%ffps\n"
			    L" ShaderRegex overhead: %7.2fus/frame ~%ffps\n"
			    L"Mouse cursor overhead: %7.2fus/frame ~%ffps\n"
			    ,
			    (float)present_overhead.QuadPart / frames,
			    60.0 * present_overhead.QuadPart / collection_duration.QuadPart,

			    (float)overlay_overhead.QuadPart / frames,
			    60.0 * overlay_overhead.QuadPart / collection_duration.QuadPart,

			    (float)draw_overhead.QuadPart / frames,
			    60.0 * draw_overhead.QuadPart / collection_duration.QuadPart,

			    (float)command_list_overhead.QuadPart / frames,
			    60.0 * command_list_overhead.QuadPart / collection_duration.QuadPart,

			    (float)map_overhead.QuadPart / frames,
			    60.0 * map_overhead.QuadPart / collection_duration.QuadPart,

			    (float)hash_tracking_overhead.QuadPart / frames,
			    60.0 * hash_tracking_overhead.QuadPart / collection_duration.QuadPart,
			    Profiling::hash_tracking_overhead.hits / frames,
			    Profiling::hash_tracking_overhead.count / frames,

				(float)region_tracking_overhead.QuadPart / frames,
				60.0 * region_tracking_overhead.QuadPart / collection_duration.QuadPart,

			    (float)stat_overhead.QuadPart / frames,
			    60.0 * stat_overhead.QuadPart / collection_duration.QuadPart,

			    (float)shaderregex_overhead.QuadPart / frames,
			    60.0 * shaderregex_overhead.QuadPart / collection_duration.QuadPart,

			    (float)cursor_overhead.QuadPart / frames,
			    60.0 * cursor_overhead.QuadPart / collection_duration.QuadPart
	);
	Profiling::text += buf;

	_snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE,
			    L"\n"
			    L"Map Lookups (CPU):\n"
			    L"          Shader hash: %7.2fus/frame ~%ffps (%u/%u hits/frame)\n"
			    L"Live reloaded shaders: %7.2fus/frame ~%ffps (%u/%u hits/frame)\n"
			    L"     Original shaders: %7.2fus/frame ~%ffps (%u/%u hits/frame)\n"
			    L"       ShaderOverride: %7.2fus/frame ~%ffps (%u/%u hits/frame)\n"
			    L"  Texture hash / info: %7.2fus/frame ~%ffps (%u/%u hits/frame)\n"
			    L"      TextureOverride: %7.2fus/frame ~%ffps (%u/%u hits/frame)\n"
			    L"       Resource pools: %7.2fus/frame ~%ffps (%u/%u hits/frame)\n"
			    L"TO candidates rebuild: %7.2fus/frame ~%ffps (%u/%u hits/frame)\n"
			    L" TO candidates lookup: %7.2fus/frame ~%ffps (%u/%u hits/frame)\n"
			    ,
			    (float)shader_hash_lookup_overhead.QuadPart / frames,
			    60.0 * shader_hash_lookup_overhead.QuadPart / collection_duration.QuadPart,
			    Profiling::shader_hash_lookup_overhead.hits / frames,
			    Profiling::shader_hash_lookup_overhead.count / frames,

			    (float)shader_reload_lookup_overhead.QuadPart / frames,
			    60.0 * shader_reload_lookup_overhead.QuadPart / collection_duration.QuadPart,
			    Profiling::shader_reload_lookup_overhead.hits / frames,
			    Profiling::shader_reload_lookup_overhead.count / frames,

			    (float)shader_original_lookup_overhead.QuadPart / frames,
			    60.0 * shader_original_lookup_overhead.QuadPart / collection_duration.QuadPart,
			    Profiling::shader_original_lookup_overhead.hits / frames,
			    Profiling::shader_original_lookup_overhead.count / frames,

			    (float)shaderoverride_lookup_overhead.QuadPart / frames,
			    60.0 * shaderoverride_lookup_overhead.QuadPart / collection_duration.QuadPart,
			    Profiling::shaderoverride_lookup_overhead.hits / frames,
			    Profiling::shaderoverride_lookup_overhead.count / frames,

			    (float)texture_handle_info_lookup_overhead.QuadPart / frames,
			    60.0 * texture_handle_info_lookup_overhead.QuadPart / collection_duration.QuadPart,
			    Profiling::texture_handle_info_lookup_overhead.hits / frames,
			    Profiling::texture_handle_info_lookup_overhead.count / frames,

			    (float)textureoverride_lookup_overhead.QuadPart / frames,
			    60.0 * textureoverride_lookup_overhead.QuadPart / collection_duration.QuadPart,
			    Profiling::textureoverride_lookup_overhead.hits / frames,
			    Profiling::textureoverride_lookup_overhead.count / frames,

			    (float)resource_pool_lookup_overhead.QuadPart / frames,
			    60.0 * resource_pool_lookup_overhead.QuadPart / collection_duration.QuadPart,
			    Profiling::resource_pool_lookup_overhead.hits / frames,
			    Profiling::resource_pool_lookup_overhead.count / frames,

			    (float)texture_override_fuzzy_match_overhead.QuadPart / frames,
			    60.0 * texture_override_fuzzy_match_overhead.QuadPart / collection_duration.QuadPart,
			    Profiling::texture_override_fuzzy_match_overhead.hits / frames,
			    Profiling::texture_override_fuzzy_match_overhead.count / frames,

			    (float)texture_override_candidates_lookup_overhead.QuadPart / frames,
			    60.0 * texture_override_candidates_lookup_overhead.QuadPart / collection_duration.QuadPart,
			    Profiling::texture_override_candidates_lookup_overhead.hits / frames,
			    Profiling::texture_override_candidates_lookup_overhead.count / frames
	);
	Profiling::text += buf;

	_snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE,
			    L"\n"
			    L"GPU Performance Impacting Stats (costs are guidelines only):\n"
			    L"   IniParams GPU resource updates: %4u/frame (%Iu bytes)\n"
			    L"             Full resource copies: %4u/frame (High cost)\n"
			    L"     By-Reference resource copies: %4u/frame (Low cost)\n"
			    L"     Inter-device resource copies: %4u/frame (Extremely high cost)\n"
			    L"          MSAA resources resolved: %4u/frame (High cost)\n"
			    L"             Region buffer copies: %4u/frame\n"
			    L"                Resources cleared: %4u/frame (Cost saving in some circumstances, e.g. SLI)\n"
			    L"            Resources [re]created: %4u       (High cost)\n"
			    L"   Resources shared between files: %4u       (Cost saving)\n"
			    L"              Resource pool swaps: %4u/frame (Low cost)\n"
			    L"    max_copies_per_frame exceeded: %4u/frame (Cost saving)\n"
			    L"     Injected draw/dispatch calls: %4u/frame\n"
			    L"               Skipped draw calls: %4u/frame (Cost saving)\n"
			    L"max_executions_per_frame exceeded: %4u/frame (Cost saving)\n"
			    L"       Video texture frames shown: %4u/frame\n"
			    L"        Video texture frames late: %4u/frame\n"
			    ,
			    Profiling::iniparams_updates / frames, G->iniParams.size() * sizeof(DirectX::XMFLOAT4),
			    Profiling::resource_full_copies / frames,
			    Profiling::resource_reference_copies / frames,
			    Profiling::inter_device_copies / frames,
			    Profiling::msaa_resolutions / frames,
			    Profiling::buffer_region_copies / frames,
			    Profiling::views_cleared / frames,
			    Profiling::resources_created,
			    Profiling::resources_shared,
			    Profiling::resource_pool_swaps / frames,
			    Profiling::max_copies_per_frame_exceeded / frames,
			    Profiling::injected_draw_calls / frames,
			    Profiling::skipped_draw_calls / frames,
			    Profiling::max_executions_per_frame_exceeded / frames,
			    Profiling::video_frames_shown / frames,
			    Profiling::video_frames_late / frames
	);
	Profiling::text += buf;

	_snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE,
			    L"       Shader resource bind calls: %4u/frame (%u slots/frame)\n"
			    L"       Constant buffer bind calls: %4u/frame (%u slots/frame)\n"
			    ,
			    Profiling::shader_resource_bind_calls / frames,
			    Profiling::shader_resource_slots_bound / frames,
			    Profiling::constant_buffer_bind_calls / frames,
			    Profiling::constant_buffer_slots_bound / frames
	);
	Profiling::text += buf;

	if (G->implicit_post_checktextureoverride_used && !Profiling::cto_warning.empty())
		Profiling::text += L"\nImplicit post checktextureoverrides were not optimised out\n";
}

static void update_txt_command_lists(LARGE_INTEGER collection_duration, LARGE_INTEGER freq, unsigned frames)
{
	LARGE_INTEGER inclusive, exclusive;
	double inclusive_fps, exclusive_fps;
	wchar_t buf[256];

	vector<CommandList*> sorted(command_lists_profiling.begin(), command_lists_profiling.end());
	std::sort(sorted.begin(), sorted.end(), [](const CommandList *lhs, const CommandList *rhs) {
		return lhs->time_spent_inclusive.QuadPart > rhs->time_spent_inclusive.QuadPart;
	});

	Profiling::text += L" (Top Command Lists):\n"
			    L"      | Including sub-lists | Excluding sub-lists |\n"
			    L"count | CPU/frame ~fps cost | CPU/frame ~fps cost |\n"
			    L"----- | --------- --------- | --------- --------- |\n";
	for (CommandList *command_list : sorted) {
		inclusive.QuadPart = command_list->time_spent_inclusive.QuadPart * 1000000 / freq.QuadPart;
		exclusive.QuadPart = command_list->time_spent_exclusive.QuadPart * 1000000 / freq.QuadPart;

		// fps estimate based on the assumption that if we took 100%
		// CPU time it would cost all 60fps:
		inclusive_fps = 60.0 * inclusive.QuadPart / collection_duration.QuadPart;
		exclusive_fps = 60.0 * exclusive.QuadPart / collection_duration.QuadPart;

		_snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE,
				L"%5.0f | %7.2fus %9f | %7.2fus %9f | %4s [%s]\n",
				ceil((float)command_list->executions / frames),
				(float)inclusive.QuadPart / frames,
				inclusive_fps,
				(float)exclusive.QuadPart / frames,
				exclusive_fps,
				command_list->post ? L"post" : L"pre",
				command_list->ini_section.c_str()
		);
		Profiling::text += buf;
		// TODO: GPU time spent
	}
}

static void update_txt_commands(LARGE_INTEGER collection_duration, LARGE_INTEGER freq, unsigned frames)
{
	LARGE_INTEGER pre_time_spent, post_time_spent;
	double pre_fps_cost, post_fps_cost;
	wchar_t buf[256];

	vector<CommandListCommand*> sorted(command_lists_cmd_profiling.begin(), command_lists_cmd_profiling.end());

	std::sort(sorted.begin(), sorted.end(), [](const CommandListCommand *lhs, const CommandListCommand *rhs) {
		return (lhs->pre_time_spent.QuadPart + lhs->post_time_spent.QuadPart) >
		       (rhs->pre_time_spent.QuadPart + rhs->post_time_spent.QuadPart);
	});

	Profiling::text += L" (Top Commands):\n"
			    L"         pre              |         post\n"
			    L"count CPU/frame ~fps cost | count CPU/frame ~fps cost\n"
			    L"----- --------- --------- | ----- --------- ---------\n";
	for (CommandListCommand *cmd : sorted) {
		pre_time_spent.QuadPart = cmd->pre_time_spent.QuadPart * 1000000 / freq.QuadPart;
		post_time_spent.QuadPart = cmd->post_time_spent.QuadPart * 1000000 / freq.QuadPart;

		// fps estimate based on the assumption that if we took 100%
		// CPU time it would cost all 60fps:
		pre_fps_cost = 60.0 * pre_time_spent.QuadPart / collection_duration.QuadPart;
		post_fps_cost = 60.0 * post_time_spent.QuadPart / collection_duration.QuadPart;

		if (cmd->pre_executions) {
			_snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE,
					L"%5.0f %7.2fus %9f | ",
					ceil((float)cmd->pre_executions / frames),
					(float)pre_time_spent.QuadPart / frames,
					pre_fps_cost);
			Profiling::text += buf;
		} else
			Profiling::text += L"                          | ";
		if (cmd->post_executions) {
			_snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE,
					L"%5.0f %7.2fus %9f ",
					ceil((float)cmd->post_executions / frames),
					(float)post_time_spent.QuadPart / frames,
					post_fps_cost);
			Profiling::text += buf;
		} else
			Profiling::text += L"                          ";
		Profiling::text += cmd->ini_line;
		Profiling::text += L"\n";
		// TODO: GPU time spent
	}
}

// The overlay shows only what fits on the screen. The whole text of the last
// interval goes to d3d11_profile_<mode>.txt next to the DLL, replaced each
// interval.
static void write_profile_file()
{
	static const wchar_t *names[] = { L"", L"summary", L"command_lists", L"commands", L"cto_warning" };
	static wchar_t dir[MAX_PATH];
	wchar_t path[MAX_PATH];
	size_t mode = (size_t)Profiling::mode;
	FILE *file;

	if (mode == 0 || mode >= ARRAYSIZE(names))
		return;
	if (!dir[0]) {
		if (!GetModuleFileName(migoto_handle, dir, MAX_PATH) || !wcsrchr(dir, L'\\'))
			return;
		wcsrchr(dir, L'\\')[1] = 0;
	}
	_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsd3d11_profile_%ls.txt", dir, names[mode]);
	file = _wfsopen(path, L"w, ccs=UTF-8", _SH_DENYNO);
	if (!file)
		return;
	fputws(Profiling::text.c_str(), file);
	fclose(file);
}

void Profiling::update_txt()
{
	static LARGE_INTEGER freq = {0};
	LARGE_INTEGER end_time, collection_duration;
	unsigned frames = G->frame_no - start_frame_no;
	wchar_t buf[256];

	if (freeze)
		return;

	QueryPerformanceCounter(&end_time);
	if (!freq.QuadPart)
		QueryPerformanceFrequency(&freq);

	// Safety - in case of zero frequency avoid divide by zero:
	if (!freq.QuadPart)
		return;

	collection_duration.QuadPart = (end_time.QuadPart - profiling_start_time.QuadPart) * 1000000 / freq.QuadPart;
	if (collection_duration.QuadPart < interval && !Profiling::text.empty())
		return;

	if (frames && collection_duration.QuadPart) {
		_snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE,
				    L"Performance Monitor %.1ffps", frames * 1000000.0 / collection_duration.QuadPart);
		Profiling::text = buf;

		switch (Profiling::mode) {
			case Profiling::Mode::SUMMARY:
				update_txt_summary(collection_duration, freq, frames);
				break;
			case Profiling::Mode::TOP_COMMAND_LISTS:
				update_txt_command_lists(collection_duration, freq, frames);
				break;
			case Profiling::Mode::TOP_COMMANDS:
				update_txt_commands(collection_duration, freq, frames);
				break;
			case Profiling::Mode::CTO_WARNING:
				update_txt_cto_warning();
				break;
		}
		write_profile_file();
	}

	// Restart profiling for the next time interval:
	clear();
}

void Profiling::clear()
{
	clear_command_list_profiling();
	present_overhead.clear();
	overlay_overhead.clear();
	draw_overhead.clear();
	map_overhead.clear();
	hash_tracking_overhead.clear();
	region_tracking_overhead.clear();
	stat_overhead.clear();
	shaderregex_overhead.clear();
	cursor_overhead.clear();
	freeze = false;

	shader_hash_lookup_overhead.clear();
	shader_reload_lookup_overhead.clear();
	shader_original_lookup_overhead.clear();
	shaderoverride_lookup_overhead.clear();
	texture_handle_info_lookup_overhead.clear();
	textureoverride_lookup_overhead.clear();
	resource_pool_lookup_overhead.clear();
	texture_override_fuzzy_match_overhead.clear();
	texture_override_candidates_lookup_overhead.clear();

	resource_full_copies = 0;
	resource_reference_copies = 0;
	inter_device_copies = 0;
	msaa_resolutions = 0;
	buffer_region_copies = 0;
	views_cleared = 0;
	shader_resource_bind_calls = 0;
	shader_resource_slots_bound = 0;
	constant_buffer_bind_calls = 0;
	constant_buffer_slots_bound = 0;
	resources_created = 0;
	resources_shared = 0;
	resource_pool_swaps = 0;
	max_copies_per_frame_exceeded = 0;
	injected_draw_calls = 0;
	skipped_draw_calls = 0;
	max_executions_per_frame_exceeded = 0;
	iniparams_updates = 0;
	video_frames_shown = 0;
	video_frames_late = 0;

	start_frame_no = G->frame_no;
	QueryPerformanceCounter(&profiling_start_time);
}

namespace Profiling {
	namespace Spike {
		std::atomic<INT64> threshold;
		std::atomic<bool> command_detail;
		std::atomic<unsigned> depth_copies_reused;
		const wchar_t *reason_names[NUM_REASONS];
		volatile LONG reason_counts[NUM_REASONS];
		thread_local UINT32 sample_state;
		thread_local const wchar_t *command_line;
		thread_local unsigned top_level_scopes;
	}
}

using Profiling::Spike::Category;
using Profiling::Spike::NUM_CATEGORIES;

static const wchar_t *spike_category_names[NUM_CATEGORIES] = {
	L"frame actions before Present (input, [Present], overlay)",
	L"the original Present call (driver, GPU, vsync)",
	L"post [Present] command list",
	L"3DMigoto work before draw calls",
	L"3DMigoto work after draw calls",
	L"Map/Unmap tracking",
	L"shader creation requested by the game",
	L"resource creation requested by the game",
	L"D3D12: applying what the mods set to a draw, and the draw",
	L"D3D12: ExecuteCommandLists, our part",
	L"D3D12: ExecuteCommandLists, the driver's part",
	L"D3D12: looking at a pipeline the game created",
	L"D3D12: pipeline creation requested by the game (driver)",
	L"D3D12: hashing a texture the game uploads",
	L"D3D12: hashing a buffer the game uploads",
	L"D3D12: recording GPU work for deferred upload hashes",
	L"Vulkan: our part of object creation, binding and destruction by the game",
	L"Vulkan: our part of vkMapMemory, vkUnmapMemory and vkFreeMemory by the game",
	L"Vulkan: our part of command recording by the game (begin, binds, copies, updates)",
	L"Vulkan: our part of vkQueueSubmit by the game",
	L"Vulkan: our part of vkQueuePresentKHR by the game",
	L"creating mod resources and views on use",
	L"creating CustomShader objects on first use",
	L"video textures: opening a video and waiting for a decoded frame",
	L"shader creation: the driver's part",
	L"ShaderRegex",
	L"ShaderRegex: reading the cache files",
	L"ShaderRegex: analysis (disassemble, match, assemble)",
	L"ShaderRegex: creating the patched shader (driver)",
	L"config reload",
	L"waiting for a 3DMigoto lock",
	L"D3D12: draws the mods are asked about, in all",
	L"D3D12: dispatches the mods are asked about, in all",
	L"D3D12: submitting our command list",
	L"D3D12: waiting for the GPU",
	L"D3D12: creating a pipeline for a mod (driver)",
	L"D3D12: creating a resource for a mod (driver)",
	L"D3D12: copying a mod's resource for a write while the game's lists use it",
	L"D3D12: upkeep of the draw path at present",
	L"D3D12: matching skin cache raster inputs",
	L"D3D12: recording skin cache raster draws",
	L"D3D12: resolving skin cache raster bindings at submission",
	L"D3D12: working out how far an index buffer reaches",
	L"D3D12: deciding without the lock whether a draw or dispatch concerns the mods",
	L"D3D12: noting what the game writes to a descriptor",
	L"D3D12: writing a descriptor of the game to the mirror as well (driver)",
	L"D3D12: draw filter, vertex and index buffers",
	L"D3D12: draw filter, constant buffers and textures",
	L"D3D12: a dispatch of the game while mods write buffers of the game's",
	L"D3D12: ExecuteCommandLists, the resource states the lists leave",
	L"D3D12: ExecuteCommandLists, the buffer copies of the lists",
	L"[Resource] files: opening the file",
	L"[Resource] files: reading the file",
	L"[Resource] files: direct upload",
	L"[Resource] files: recording file use",
	L"[Resource] creating a buffer",
	L"[Resource] files: creating a DDS texture",
	L"[Resource] files: creating a WIC texture",
	L"[Resource] reading cached WIC pixels",
	L"[Resource] decoding WIC pixels",
	L"[Resource] writing cached WIC pixels",
	L"[Resource] files: comparing with identical files already loaded",
	L"D3D12: allocating an upload page for mods",
	L"D3D12: copying what a mod uploads to upload memory",
	L"D3D12: completing deferred upload hashes",
	L"D3D12: creating readback memory for upload hashes",
	L"Vulkan: draws the mods are asked about, in all",
	L"Vulkan: creating a pipeline for a mod (driver)",
	L"Vulkan: creating an image for a mod's texture",
	L"Vulkan: recording the copy of a mod's texture",
	L"Vulkan: allocating memory for mods (driver)",
	L"Vulkan: waiting for the D3D12 copies at submit and moving them to Vulkan memory",
	L"command list execution (inclusive)",
	L"Vulkan: constant-buffer lookup (inclusive)",
	L"Vulkan: shader-resource lookup (inclusive)",
	L"Vulkan: publishing a game buffer (inclusive)",
	L"Vulkan: index-region hash lookup (inclusive)",
	L"Vulkan: reading mapped buffer memory",
	L"Vulkan: filling CPU shadow pages (inclusive)",
	L"Vulkan: preparing shadow uploads (inclusive)",
	L"Vulkan: reading and comparing shadow pages",
	L"Vulkan: waiting for shadow refresh workers",
	L"Vulkan: recording refreshed-page uploads",
	L"Vulkan: preparing mod draw bindings (inclusive)",
	L"Vulkan: recording mod draws",
	L"Vulkan: forgetting unused published buffers",
	L"waiting for a D3D12 fence of the game, signalled event or blocking SetEventOnCompletion",
	L"waiting on a swap chain's frame latency object",
	L"other waits on the render thread within the 3DMigoto times above (Present included)",
	L"other waits on the render thread outside 3DMigoto (by caller below)",
	L"preparing compute dispatches",
	L"checking texture overrides and running matches",
	L"querying texture dHashes and fingerprints",
	L"D3D12: resolving skinning resources",
	L"frame boundary and presentation passes (including command lists)",
	L"command list self time: interpreter, conditions, other commands",
	L"command list self time: checktextureoverride batches",
	L"command list self time: resource copy commands",
	L"command list self time: run custom shader commands",
	L"command list self time: draw commands",
	L"command list self time: slot binding commands",
	L"command list self time: IniParams uploads",
	L"command list self time: Vulkan constant-buffer lookup",
	L"command list self time: Vulkan shader-resource lookup",
	L"command list self time: Vulkan publishing a game buffer, the rest",
	L"command list self time: Vulkan publishing: looking up the entry",
	L"command list self time: Vulkan publishing: is the memory mapped",
	L"command list self time: Vulkan publishing: creating an entry",
	L"command list self time: Vulkan publishing: marking the pages unread",
	L"command list self time: Vulkan publishing: finding the handle info",
	L"command list self time: Vulkan publishing: resetting the lazy cache",
	L"command list self time: Vulkan index-region hash lookup",
	L"command list self time: Vulkan preparing mod draw bindings",
	L"command list self time: D3D12 preparing a mod's draw",
	L"command list self time: D3D12 preparing a mod's draw: root signature and pipeline lookup",
	L"command list self time: D3D12 preparing a mod's draw: buffer addresses and transitions",
	L"command list self time: D3D12 preparing a mod's draw: descriptor tables",
	L"command list self time: D3D12 preparing a dispatch",
	L"command list self time: D3D12 ResourceBarrier (driver)",
	L"command list self time: D3D12 copies (driver)",
	L"command list self time: D3D12 Dispatch (driver)",
	L"part of the interpreter line: if conditions (estimate from 1 in 16)",
};

static const struct {
	const wchar_t *name;
	std::variant<unsigned *, std::atomic<unsigned> *> counter;
} spike_counters[] = {
	{L"resources [re]created", &Profiling::resources_created},
	{L"resources shared between files", &Profiling::resources_shared},
	{L"full resource copies", &Profiling::resource_full_copies},
	{L"D3D12 depth copies reused", &Profiling::Spike::depth_copies_reused},
	{L"inter-device resource copies", &Profiling::inter_device_copies},
	{L"MSAA resolves", &Profiling::msaa_resolutions},
	{L"region buffer copies", &Profiling::buffer_region_copies},
	{L"by-reference copies", &Profiling::resource_reference_copies},
	{L"resource pool swaps", &Profiling::resource_pool_swaps},
	{L"injected draw calls", &Profiling::injected_draw_calls},
	{L"skipped draw calls", &Profiling::skipped_draw_calls},
	{L"IniParams updates", &Profiling::iniparams_updates},
	{L"video texture frames shown", &Profiling::video_frames_shown},
	{L"video texture frames late", &Profiling::video_frames_late},
};
static unsigned spike_counters_prev[ARRAYSIZE(spike_counters)];

struct SpikeTotal {
	std::atomic<INT64> ticks;
	std::atomic<unsigned> count;
	std::atomic<UINT64> bytes;
};
// Games create shaders and resources on worker threads, which costs the frame
// nothing unless the render thread ends up waiting on them, so the thread that
// calls Present [0] is kept apart from all the others [1]:
static SpikeTotal spike_totals[NUM_CATEGORIES][2];
static std::atomic<DWORD> spike_present_thread;

struct SpikeEvent {
	Category category;
	bool other_thread;
	INT64 ticks;
	wstring name;
};
static const size_t spike_max_events = 64;
static const size_t spike_max_events_logged = 16;
static vector<SpikeEvent> spike_events;
static unsigned spike_events_dropped;
static SRWLOCK spike_events_lock = SRWLOCK_INIT;

static FILE *spike_log;
static INT64 spike_freq;
static INT64 spike_event_min;
static INT64 spike_last_present;
static double spike_average_ms;
static double spike_relative;

// What a run with the mods is compared against one without by: every few
// seconds, and whenever the mods are switched, the frame times since and where
// the time went on average
static const double spike_window_ms = 5000;
static vector<float> spike_window_frames;
static double spike_window_total_ms;
static unsigned spike_window_spikes;
static INT64 spike_window_ticks[NUM_CATEGORIES][2];
static unsigned spike_window_count[NUM_CATEGORIES][2];
static UINT64 spike_window_bytes[NUM_CATEGORIES][2];
static UINT64 spike_window_reasons[Profiling::Spike::NUM_REASONS];
static bool spike_mods_disabled;
static wstring spike_mod_variable;
static std::atomic<int> spike_observed_mod_state(-1);
static int spike_window_mod_state = -1;
static bool spike_window_shim_disabled;
static bool spike_mod_state_logged;

struct SpikeGpuQueueFrames {
	Profiling::Spike::GpuApi api;
	unsigned frame_no;
	vector<Profiling::Spike::GpuQueueFrame> queues;
	bool complete;
};
// Filled by gpu_queues, under spike_events_lock
static vector<SpikeGpuQueueFrames> spike_gpu_queue_frames;
struct SpikeGpuQueueSum {
	Profiling::Spike::GpuApi api;
	Profiling::Spike::GpuQueueFrame times;
};
// Summed per queue over the window
static vector<SpikeGpuQueueSum> spike_window_gpu_queues;
static unsigned spike_window_gpu_queue_frames[Profiling::Spike::NUM_GPU_APIS];
static unsigned spike_window_gpu_queue_incomplete[Profiling::Spike::NUM_GPU_APIS];
static const wchar_t *const spike_gpu_api_names[Profiling::Spike::NUM_GPU_APIS] = { L"D3D12", L"Vulkan" };
// Filled by gpu_lines, under spike_events_lock
static vector<Profiling::Spike::GpuLine> spike_gpu_lines;
static std::unordered_map<wstring, Profiling::Spike::GpuLine> spike_window_gpu_lines;
static const size_t spike_gpu_lines_logged = 30;
struct SpikeSectionTime {
	INT64 ticks;
	unsigned count;
};
struct SpikeSection {
	wstring name;
	SpikeSectionTime time;
};
// Filled by SectionTime, under spike_events_lock, by the address of the
// section's name with the low bit set for a post list. The name is copied
// when its address is first seen in a frame: a config reload frees it.
static std::unordered_map<UINT_PTR, SpikeSection> spike_sections;
static std::unordered_map<wstring, SpikeSectionTime> spike_window_sections;
static const size_t spike_sections_logged = 30;
static thread_local Profiling::Spike::SectionTime *spike_section_top;
// The frames logged as slow lately, for their GPU time to be written when it
// is known
static unsigned spike_slow_frames[64];
static unsigned spike_slow_frames_next;
// Filled by d3d11_frame_actions_gpu and wait_caller, under spike_events_lock
static double spike_d3d11_actions_gpu_ms, spike_window_d3d11_actions_gpu_ms;
static unsigned spike_d3d11_actions_gpu_frames, spike_window_d3d11_actions_gpu_frames;
struct SpikeWaitCaller {
	INT64 ticks;
	unsigned count;
};
static std::unordered_map<HMODULE, SpikeWaitCaller> spike_wait_callers, spike_window_wait_callers;
static const size_t spike_wait_callers_logged = 12;

void Profiling::Spike::configure_mod_state(const wchar_t *variable)
{
	if (spike_mod_variable != variable)
		spike_mod_state_logged = false;
	spike_mod_variable = variable;
	spike_observed_mod_state.store(-1, std::memory_order_relaxed);
}

void Profiling::Spike::sample_mod_state()
{
	if (!threshold || spike_mod_variable.empty())
		return;

	CommandListVariable *variable = NULL;
	wstring ini_namespace;
	// Config reload replaces the registry; a variable pointer cannot be kept between frames.
	int state = parse_command_list_var_name(spike_mod_variable, &ini_namespace, &variable)
		? (variable->fval != 0 ? 1 : 0) : -1;
	spike_observed_mod_state.store(state, std::memory_order_relaxed);
}

// What a measurement adds to what it measures: the time between two calls to
// QueryPerformanceCounter with nothing in between, in ticks. A mean, as most
// such pairs fall within one tick.
static double spike_timer_ticks;

static void measure_timer_cost()
{
	const int pairs = 4096;
	LARGE_INTEGER a, b;
	INT64 sum = 0;

	for (int i = 0; i < pairs; i++) {
		QueryPerformanceCounter(&a);
		QueryPerformanceCounter(&b);
		sum += b.QuadPart - a.QuadPart;
	}
	spike_timer_ticks = (double)sum / pairs;
}

void Profiling::Spike::init(float threshold_ms, float relative, bool detail, const wchar_t *log_dir)
{
	LARGE_INTEGER freq;
	wchar_t path[MAX_PATH];
	bool was_enabled = !!threshold;

	threshold = 0;
	command_detail = false;

	if (threshold_ms < 0)
		threshold_ms = 0;
	if (relative <= 1)
		relative = 0;
	if ((!threshold_ms && !relative) || !QueryPerformanceFrequency(&freq) || !freq.QuadPart)
		return;

	if (!spike_log) {
		_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%lsd3d11_spike_log.txt", log_dir);
		// Mod paths are frequently not ASCII. Started afresh with every
		// run of the game, like d3d11_log.txt:
		spike_log = _wfsopen(path, L"w, ccs=UTF-8", _SH_DENYNO);
		if (!spike_log) {
			LogInfo("  *** Unable to create %S\n", path);
			return;
		}
	}

	spike_freq = freq.QuadPart;
	spike_event_min = freq.QuadPart / 1000;
	if (!was_enabled) {
		// The time since the last Present we saw is not a frame time:
		spike_last_present = 0;
		spike_average_ms = 0;
	}

	// The config is loaded more than once while the game starts
	static float header_threshold_ms = -1, header_relative = -1;
	static bool header_detail;
	if (threshold_ms == header_threshold_ms && relative == header_relative && detail == header_detail)
		goto enable;
	header_threshold_ms = threshold_ms;
	header_relative = relative;
	header_detail = detail;

	fwprintf(spike_log, L"Logging frames that take longer than");
	if (threshold_ms)
		fwprintf(spike_log, L" %.1fms", threshold_ms);
	if (relative)
		fwprintf(spike_log, L"%ls %.2f times the recent average", threshold_ms ? L" or" : L"", relative);
	fwprintf(spike_log, L". Times listed per frame:\n"
			L"  Render thread: where the thread that calls Present spent the frame\n"
			L"  Included in the above: parts of those times worth singling out\n"
			L"  Other threads: ran concurrently, only matters if the render thread waited on it\n"
			L"  Slowest operations: individual operations that took at least 1ms\n"
			L"  Nested measurements are inclusive; do not add them to their parent totals.\n"
			L"  Byte counts describe work performed by that measurement, not GPU transfer bandwidth.\n"
			L"  Mod state is sampled after frame actions and observed at the following Present.\n"
			L"  GPU: per D3D12 direct and compute queue and Vulkan graphics and compute queue, busy time and\n"
			L"  what the queue was idle for between submissions, written a few frames later, once known.\n"
			L"Every %.0f seconds a summary of the frames since is written as well.\n\n",
			spike_window_ms / 1000);
	if (detail)
		fwprintf(spike_log, L"The \"command list self time\" lines add up to the command list execution of the same\n"
				L"column. They slow the frame down themselves: use them for shares, not for frame times.\n"
				L"The CPU times by ini section are those of its command lists less the command lists they run.\n"
				L"The GPU times by ini line come from timestamps that slow the GPU down themselves, and so\n"
				L"do the GPU times per queue.\n\n");
	fflush(spike_log);

enable:
	if (!spike_timer_ticks)
		measure_timer_cost();
	spike_relative = relative;
	command_detail = detail;
	threshold = threshold_ms ? (INT64)((double)threshold_ms * freq.QuadPart / 1000.0) : INT64_MAX;
	WaitTimingInstall();
}

bool Profiling::Spike::on_render_thread()
{
	return GetCurrentThreadId() == spike_present_thread.load(std::memory_order_relaxed);
}

namespace DesktopProfile {
using namespace DesktopProtocol;
using namespace Profiling::Spike;

namespace {
struct Total {
	uint64_t count = 0, ticks = 0, bytes = 0;
};

struct Queue {
	UINT64 key;
	GpuApi api;
	const wchar_t *kind;
	uint64_t frames = 0;
	double busy = 0, mods = 0, wait = 0;
};

struct Measurement {
	Profile request;
	Category draw_category;
	uint32_t connection;
	ProfileState result;
	LARGE_INTEGER frequency, start, last;
	ULONGLONG deadline;
	DWORD thread;
	uint64_t cpu_start;
	unsigned first = 0, end = 0;
	unsigned drain = 0;
	bool primed = false, armed = false, previous_detail = false;
	Total totals[NUM_CATEGORIES][2];
	uint64_t counters[ARRAYSIZE(spike_counters)]{};
	uint64_t reasons[NUM_REASONS]{};
	uint64_t shader_memory = 0, shader_disk = 0;
	bool shader_stats = false;
	std::unordered_map<wstring, Total> sections;
	vector<Queue> queues;
	Total actions;
	ProfileFrame pending;

	uint64_t ns(INT64 ticks) const {
		return uint64_t(double(ticks) * 1e9 / frequency.QuadPart + 0.5);
	}

	bool includes(unsigned frame) const {
		return (result.phase == PROFILE_RECORDING || result.phase == PROFILE_DRAINING)
			&& frame >= first && (result.phase != PROFILE_DRAINING || frame < end);
	}

	void arm();
	void restore();
	void start_window(LARGE_INTEGER now);
	void stop_window();
	void metrics(vector<ProfileMetric> &out);
};

std::mutex guard;
std::unique_ptr<Measurement> job;
std::atomic<bool> active, standalone;

bool thread_time(uint64_t &value)
{
	FILETIME created, exited, kernel, user;
	if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
		return false;
	value = ((uint64_t(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime)
		+ ((uint64_t(user.dwHighDateTime) << 32) | user.dwLowDateTime);
	return true;
}

void Measurement::arm()
{
	if (!(request.flags & PROFILE_DETAIL))
		return;
	previous_detail = command_detail.load();
	if (!threshold) {
		spike_freq = frequency.QuadPart;
		spike_event_min = INT64_MAX;
		spike_last_present = 0;
		standalone = true;
		threshold = INT64_MAX;
	}
	command_detail = true;
	armed = true;
}

void Measurement::restore()
{
	if (armed) {
		command_detail = previous_detail;
		if (standalone) {
			threshold = 0;
			standalone = false;
		}
		armed = false;
	}
}

void Measurement::start_window(LARGE_INTEGER now)
{
	start = last = now;
	first = G->frame_no;
	thread = GetCurrentThreadId();
	result.cpu_valid = (request.flags & PROFILE_THREAD_CPU) && thread_time(cpu_start);
	shader_stats = ShaderStats::enabled && armed;
	shader_memory = ShaderStats::memory_hits.count.load();
	shader_disk = ShaderStats::disk_hits.count.load();
	result.phase = PROFILE_RECORDING;
}

void Measurement::stop_window()
{
	if (shader_stats) {
		shader_stats = ShaderStats::enabled;
		shader_memory = ShaderStats::memory_hits.count.load() - shader_memory;
		shader_disk = ShaderStats::disk_hits.count.load() - shader_disk;
	}
	end = G->frame_no;
	uint64_t cpu;
	if (result.cpu_valid && thread_time(cpu) && cpu >= cpu_start)
		result.cpu_ns = (cpu - cpu_start) * 100;
	else
		result.cpu_valid = false;
	if (armed && result.recorded) {
		result.phase = PROFILE_DRAINING;
		drain = 8;
	} else {
		result.phase = PROFILE_COMPLETE;
		restore();
		active = false;
	}
}

void Measurement::metrics(vector<ProfileMetric> &out)
{
	for (unsigned i = 0; i < NUM_CATEGORIES; ++i) {
		for (uint8_t lane = 0; lane < 2; ++lane) {
			const auto &value = totals[i][lane];
			if (value.count)
				out.push_back({lane, uint16_t(i+1), DesktopUtf8(spike_category_names[i]), value.count, ns(value.ticks), value.bytes});
		}
	}
	for (unsigned i = 0; i < ARRAYSIZE(counters); ++i)
		if (counters[i])
			out.push_back({2, 0, DesktopUtf8(spike_counters[i].name), counters[i]});
	for (unsigned i = 0; i < NUM_REASONS; ++i)
		if (reasons[i] && reason_names[i])
			out.push_back({2, 0, DesktopUtf8(reason_names[i]), reasons[i]});
	if (shader_stats) {
		out.push_back({2, 0, "shader cache memory hits", shader_memory});
		out.push_back({2, 0, "shader cache disk hits", shader_disk});
	}
	for (auto &[name, value] : sections)
		out.push_back({3, 0, DesktopUtf8(name.c_str()), value.count, ns(value.ticks)});
	if (actions.count)
		out.push_back({4, 0, "D3D11 frame actions before Present", actions.count, actions.ticks});
	for (size_t i = 0; i < queues.size(); ++i) {
		auto &q = queues[i];
		auto name = DesktopUtf8(spike_gpu_api_names[q.api]) + " " + DesktopUtf8(q.kind) + " queue " + std::to_string(i+1);
		out.push_back({4, 0, name + " busy", q.frames, uint64_t(q.busy * 1e6)});
		out.push_back({4, 0, name + " mod submissions", q.frames, uint64_t(q.mods * 1e6)});
		out.push_back({5, 0, name + " idle after waits", q.frames, uint64_t(q.wait * 1e6)});
	}
}

void finish(uint8_t phase)
{
	job->restore();
	job->result.phase = phase;
	active = false;
}
}

void BeforeReload()
{
	if (active) {
		std::lock_guard lock(guard);
		if (active)
			job->restore();
	}
}

void AfterReload()
{
	if (!active)
		return;
	std::lock_guard lock(guard);
	if (active) {
		if (!desktop_channel_enabled)
			finish(PROFILE_CANCELLED);
		else
			job->arm();
	}
}

void Advance(uint32_t connection)
{
	if (!active)
		return;
	std::lock_guard lock(guard);
	if (!active)
		return;
	auto &m = *job;
	auto &r = m.result;
	if (m.connection != connection || GetTickCount64() >= m.deadline) {
		finish(PROFILE_EXPIRED);
		return;
	}
	if (r.phase == PROFILE_DRAINING) {
		if (!--m.drain)
			finish(PROFILE_COMPLETE);
		return;
	}
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	if (r.phase == PROFILE_WARMUP) {
		if (m.primed)
			++r.warmed;
		m.primed = true;
		if (r.warmed >= m.request.warmup)
			m.start_window(now);
		return;
	}
	if (GetCurrentThreadId() != m.thread)
		r.cpu_valid = false;
	m.pending.frame = G->frame_no;
	m.pending.interval_ns = m.ns(now.QuadPart - m.last.QuadPart);
	m.last = now;
	r.samples.push_back(m.pending);
	m.pending = {};
	++r.recorded;
	if (r.recorded >= m.request.frames || (m.request.duration_ms &&
			m.ns(now.QuadPart - m.start.QuadPart) >= m.request.duration_ms * 1000000ull)) {
		m.stop_window();
	}
}

const char *Request(const Profile &cmd, ProfileState &reply, uint32_t connection, uint8_t api)
{
	std::lock_guard lock(guard);
	if (cmd.action == PROFILE_BEGIN) {
		if (active)
			return "BUSY";
		if (!cmd.frames || cmd.frames > 8192 || cmd.warmup > 4096 || cmd.duration_ms > 120000 ||
				(cmd.flags & ~(PROFILE_THREAD_CPU | PROFILE_DETAIL)))
			return "INVALID_ARGUMENT";
		job = std::make_unique<Measurement>();
		if (!QueryPerformanceFrequency(&job->frequency))
			return "NO_CLOCK";
		job->request = cmd;
		job->draw_category = api == RENDER_D3D11 ? DRAW_PRE : api == RENDER_VULKAN ? VK_DRAW : DX12_DRAW;
		job->connection = connection;
		job->deadline = GetTickCount64() + 180000;
		job->result.flags = cmd.flags;
		job->result.phase = PROFILE_WARMUP;
		job->result.samples.reserve(cmd.frames);
		job->arm();
		active = true;
	} else if (!job || job->connection != connection || job->request.id != cmd.id) {
		return "UNKNOWN_PROFILE";
	} else if (active && cmd.action == PROFILE_CANCEL) {
		finish(PROFILE_CANCELLED);
	} else if (active && cmd.action == PROFILE_STOP && job->result.phase != PROFILE_DRAINING) {
		job->stop_window();
	}
	auto &r = job->result;
	reply.phase = r.phase;
	reply.flags = r.flags;
	reply.warmed = r.warmed;
	reply.recorded = r.recorded;
	reply.cpu_valid = r.cpu_valid;
	reply.cpu_ns = r.cpu_ns;
	reply.truncated = r.truncated;
	reply.incomplete_gpu = r.incomplete_gpu;
	reply.offset = cmd.offset;
	if (cmd.limit && r.phase == PROFILE_COMPLETE) {
		if (cmd.offset > r.recorded)
			return "INVALID_ARGUMENT";
		reply.samples.assign(r.samples.begin()+cmd.offset, r.samples.begin()+(std::min)(int(r.recorded), cmd.offset+cmd.limit));
		if (!cmd.offset && (r.flags & PROFILE_DETAIL))
			job->metrics(reply.metrics);
	}
	return nullptr;
}

static void actions_gpu(double ms, unsigned frame)
{
	if (!active)
		return;
	std::lock_guard lock(guard);
	if (active && job->armed && job->includes(frame)) {
		++job->actions.count;
		job->actions.ticks += uint64_t(ms * 1e6);
	}
}

static void collect(INT64 ticks[][2], unsigned count[][2], UINT64 bytes[][2], unsigned *counters, LONG *reasons,
		const std::unordered_map<UINT_PTR, SpikeSection> &sections, const vector<SpikeGpuQueueFrames> &frames)
{
	std::lock_guard lock(guard);
	if (!active || !job->armed)
		return;
	auto &m = *job;
	for (auto &frame : frames) {
		if (!m.includes(frame.frame_no))
			continue;
		if (!frame.complete)
			++m.result.incomplete_gpu;
		for (auto &q : frame.queues) {
			auto pos = std::find_if(m.queues.begin(), m.queues.end(), [&](auto &entry) {
				return entry.key == q.queue && entry.api == frame.api;
			});
			if (pos == m.queues.end()) {
				if (m.queues.size() == 16) {
					m.result.truncated = true;
					continue;
				}
				m.queues.push_back({q.queue, frame.api, q.kind});
				pos = m.queues.end()-1;
			}
			++pos->frames;
			pos->busy += q.busy_ms;
			pos->mods += q.ours_ms;
			pos->wait += q.mod_wait_ms + q.game_wait_ms;
		}
	}
	if (m.result.phase != PROFILE_RECORDING)
		return;
	for (unsigned i = 0; i < NUM_CATEGORIES; ++i) {
		for (int lane = 0; lane < 2; ++lane) {
			auto &total = m.totals[i][lane];
			total.ticks += ticks[i][lane];
			total.count += count[i][lane];
			total.bytes += bytes[i][lane];
		}
		if (ticks[i][0] > 0 && m.ns(ticks[i][0]) > m.pending.main_ns) {
			m.pending.main_category = uint16_t(i+1);
			m.pending.main_ns = m.ns(ticks[i][0]);
		}
	}
	m.pending.draws += count[m.draw_category][0] + count[m.draw_category][1];
	for (unsigned i = 0; i < ARRAYSIZE(m.counters); ++i)
		m.counters[i] += counters[i];
	for (unsigned i = 0; i < NUM_REASONS; ++i)
		m.reasons[i] += reasons[i];
	for (auto &[key, section] : sections) {
		if (section.name.size() > 256 || (m.sections.size() >= 128 && !m.sections.contains(section.name))) {
			m.result.truncated = true;
			continue;
		}
		auto &sum = m.sections[section.name];
		sum.count += section.time.count;
		sum.ticks += section.time.ticks;
	}
}
}

void Profiling::Spike::d3d11_frame_actions_gpu(double ms, unsigned frame)
{
	if (!threshold)
		return;
	DesktopProfile::actions_gpu(ms, frame);
	AcquireSRWLockExclusive(&spike_events_lock);
	spike_d3d11_actions_gpu_ms += ms;
	spike_d3d11_actions_gpu_frames++;
	ReleaseSRWLockExclusive(&spike_events_lock);
}

void Profiling::Spike::wait_caller(HMODULE module, INT64 ticks)
{
	if (!threshold)
		return;
	AcquireSRWLockExclusive(&spike_events_lock);
	SpikeWaitCaller &caller = spike_wait_callers[module];
	caller.ticks += ticks;
	caller.count++;
	ReleaseSRWLockExclusive(&spike_events_lock);
}

static bool spike_add_total(Category category, INT64 ticks, UINT64 bytes = 0)
{
	bool other_thread = GetCurrentThreadId() != spike_present_thread.load(std::memory_order_relaxed);

	SpikeTotal &total = spike_totals[category][other_thread];
	total.ticks.fetch_add(ticks, std::memory_order_relaxed);
	total.count.fetch_add(1, std::memory_order_relaxed);
	if (bytes)
		total.bytes.fetch_add(bytes, std::memory_order_relaxed);
	return other_thread;
}

static void spike_add_event(SpikeEvent &&event)
{
	AcquireSRWLockExclusive(&spike_events_lock);
	if (spike_events.size() < spike_max_events)
		spike_events.push_back(std::move(event));
	else
		spike_events_dropped++;
	ReleaseSRWLockExclusive(&spike_events_lock);
}

void Profiling::Spike::add(Category category, INT64 start, const wchar_t *name, UINT64 id, UINT64 bytes)
{
	LARGE_INTEGER end;
	wchar_t buf[32];

	QueryPerformanceCounter(&end);
	INT64 ticks = end.QuadPart - start;
	bool other_thread = spike_add_total(category, ticks, bytes);
	if (!name || ticks < spike_event_min)
		return;

	SpikeEvent event = {category, other_thread, ticks, name};
	if (id) {
		_snwprintf_s(buf, ARRAYSIZE(buf), _TRUNCATE, L" %016I64x", id);
		event.name += buf;
	}
	spike_add_event(std::move(event));
}

void Profiling::Spike::add_sampled(Category category, INT64 ticks)
{
	bool other_thread = GetCurrentThreadId() != spike_present_thread.load(std::memory_order_relaxed);
	SpikeTotal &total = spike_totals[category][other_thread];

	total.ticks.fetch_add(ticks * SAMPLED_INTERVAL, std::memory_order_relaxed);
	total.count.fetch_add(SAMPLED_INTERVAL, std::memory_order_relaxed);
}

void Profiling::Spike::SelfTime::begin(bool root)
{
	TLS *tls = get_tls();

	parent = (SelfTime*)tls->spike_self_time;
	if (!parent && !root)
		return;
	children = 0;
	tls->spike_self_time = this;
	QueryPerformanceCounter(&start);
}

void Profiling::Spike::SelfTime::end()
{
	LARGE_INTEGER now;

	QueryPerformanceCounter(&now);
	INT64 ticks = now.QuadPart - start.QuadPart;
	get_tls()->spike_self_time = parent;
	if (parent)
		parent->children += ticks;

	bool other_thread = GetCurrentThreadId() != spike_present_thread.load(std::memory_order_relaxed);
	SpikeTotal &total = spike_totals[category][other_thread];
	total.ticks.fetch_add(ticks - children, std::memory_order_relaxed);
	total.count.fetch_add(1, std::memory_order_relaxed);
}

void Profiling::Spike::SectionTime::begin()
{
	parent = spike_section_top;
	children = 0;
	spike_section_top = this;
	QueryPerformanceCounter(&start);
}

void Profiling::Spike::SectionTime::end()
{
	LARGE_INTEGER now;

	QueryPerformanceCounter(&now);
	INT64 ticks = now.QuadPart - start.QuadPart;
	spike_section_top = parent;
	if (parent)
		parent->children += ticks;

	AcquireSRWLockExclusive(&spike_events_lock);
	SpikeSection &sum = spike_sections[(UINT_PTR)section | post];
	if (sum.name.empty()) {
		sum.name = L"[" + wstring(section) + L"]";
		if (post)
			sum.name += L" post";
	}
	sum.time.ticks += ticks - children;
	sum.time.count++;
	ReleaseSRWLockExclusive(&spike_events_lock);
}

static double spike_ms(double ticks)
{
	return ticks * 1000.0 / spike_freq;
}

void Profiling::Spike::add_dx12_rename(INT64 start, UINT64 width, bool keep_contents, bool succeeded,
		size_t spares_before, size_t busy_spares_checked, const Dx12ResourceCreationTiming &creation)
{
	LARGE_INTEGER end;
	wchar_t details[320];

	QueryPerformanceCounter(&end);
	INT64 ticks = end.QuadPart - start;
	bool other_thread = spike_add_total(DX12_RENAME, ticks);
	if (ticks < spike_event_min)
		return;

	bool spare_reused = busy_spares_checked < spares_before;
	const wchar_t *spare_status = spare_reused ? L"reused" : spares_before ? L"all_busy" : L"empty";
	_snwprintf_s(details, ARRAYSIZE(details), _TRUNCATE,
			L"bytes or texels wide %016I64x, spare_reused=%ls, spare_status=%ls, spares_before=%Iu, "
			L"busy_spares_checked=%Iu, keep_contents=%ls, result=%ls",
			width, spare_reused ? L"yes" : L"no", spare_status, spares_before, busy_spares_checked,
			keep_contents ? L"yes" : L"no", succeeded ? L"success" : L"failed");
	SpikeEvent event = {DX12_RENAME, other_thread, ticks, details};
	if (creation.create_calls) {
		_snwprintf_s(details, ARRAYSIZE(details), _TRUNCATE,
				L", CreateCommittedResource=%.3fms (x%u), residency_lock_wait=%.3fms, EnqueueMakeResident=%.3fms (requested=%ls)",
				spike_ms(creation.create_ticks), creation.create_calls, spike_ms(creation.residency_lock_ticks),
				spike_ms(creation.residency_request_ticks), creation.residency_requested ? L"yes" : L"no");
		event.name += details;
	}
	event.name += L", ini=";
	event.name += command_line ? command_line : L"<outside command list>";
	spike_add_event(std::move(event));
}

static void spike_log_totals(const wchar_t *heading, INT64 ticks[][2], unsigned count[][2], UINT64 bytes[][2],
		int first, int last, int thread)
{
	bool heading_logged = !heading;

	for (int i = first; i < last; i++) {
		if (!count[i][thread])
			continue;
		if (!heading_logged) {
			fwprintf(spike_log, L"  %ls:\n", heading);
			heading_logged = true;
		}
		fwprintf(spike_log, L"  %10.2fms  %ls (x%u)\n",
				spike_ms(ticks[i][thread]), spike_category_names[i], count[i][thread]);
		if (bytes[i][thread])
			fwprintf(spike_log, L"              processed %llu bytes\n", bytes[i][thread]);
	}
}

static void spike_log_outside(double frames)
{
	INT64 accounted = 0;

	for (int i = 0; i < Profiling::Spike::FIRST_NESTED; i++)
		accounted += spike_window_ticks[i][0];
	double outside_ms = spike_window_total_ms - spike_ms(accounted);
	fwprintf(spike_log, L"  %8.3fms                          outside 3DMigoto on the render thread (game, driver)\n",
			outside_ms > 0 ? outside_ms / frames : 0);
}

static void spike_log_gpu_queue(Profiling::Spike::GpuApi api, const Profiling::Spike::GpuQueueFrame &queue, double frames)
{
	double idle_ms = queue.cpu_ms + queue.mod_wait_ms + queue.game_wait_ms + queue.present_ms + queue.other_ms;

	fwprintf(spike_log, L"    %ls %ls queue %016llx: busy %.3fms (the mods' own submissions %.3fms), idle %.3fms of that: "
			L"until the CPU submitted %.3fms; once submitted, behind a wait the mods added %.3fms, "
			L"a wait of the game %.3fms, a Present %.3fms, none of these %.3fms; %.1f submissions\n",
			spike_gpu_api_names[api], queue.kind, queue.queue, queue.busy_ms / frames, queue.ours_ms / frames, idle_ms / frames,
			queue.cpu_ms / frames, queue.mod_wait_ms / frames, queue.game_wait_ms / frames,
			queue.present_ms / frames, queue.other_ms / frames, queue.submissions / frames);
}

static void spike_log_window()
{
	size_t frames = spike_window_frames.size();
	bool heading_logged = false;
	bool nested_logged = false;
	SYSTEMTIME time;

	if (!frames)
		return;

	// The slowest 1% of the frames start here
	size_t nth = frames - 1 - frames / 100;
	std::nth_element(spike_window_frames.begin(), spike_window_frames.begin() + nth, spike_window_frames.end());
	float percentile = spike_window_frames[nth];
	float worst = *std::max_element(spike_window_frames.begin(), spike_window_frames.end());

	GetLocalTime(&time);
	fwprintf(spike_log, L"[%02u:%02u:%02u.%03u] summary of %.1fs with mods %ls: %Iu frames, average %.2fms (%.1f fps), "
			L"99th percentile %.2fms, worst %.2fms, %u logged as slow\n",
			time.wHour, time.wMinute, time.wSecond, time.wMilliseconds, spike_window_total_ms / 1000,
			spike_mods_disabled ? L"OFF" : L"on",
			frames, spike_window_total_ms / frames,
			frames * 1000.0 / spike_window_total_ms, percentile, worst, spike_window_spikes);
	for (int api = 0; api < Profiling::Spike::NUM_GPU_APIS; api++) {
		if (!spike_window_gpu_queue_frames[api])
			continue;
		fwprintf(spike_log, L"  GPU per %ls queue, per frame (measured a few frames late): %u frames",
				spike_gpu_api_names[api], spike_window_gpu_queue_frames[api]);
		if (spike_window_gpu_queue_incomplete[api])
			fwprintf(spike_log, L", %u of them with submissions left out", spike_window_gpu_queue_incomplete[api]);
		fwprintf(spike_log, L"\n");
		for (const SpikeGpuQueueSum &queue : spike_window_gpu_queues) {
			if (queue.api == api)
				spike_log_gpu_queue(queue.api, queue.times, spike_window_gpu_queue_frames[api]);
		}
	}
	if (!spike_window_gpu_lines.empty()) {
		vector<const Profiling::Spike::GpuLine*> lines;
		double total_ms = 0;
		for (const auto &entry : spike_window_gpu_lines) {
			lines.push_back(&entry.second);
			total_ms += entry.second.ms;
		}
		std::sort(lines.begin(), lines.end(), [](const Profiling::Spike::GpuLine *lhs, const Profiling::Spike::GpuLine *rhs) {
			return lhs->ms > rhs->ms;
		});
		fwprintf(spike_log, L"  GPU time of the mods' own command list by ini line, per frame (measured a few frames late), "
				L"%.3fms in all:\n", total_ms / frames);
		for (size_t i = 0; i < lines.size() && i < spike_gpu_lines_logged; i++) {
			fwprintf(spike_log, L"  %8.3fms (x%-7.1f)  %ls\n",
					lines[i]->ms / frames, (double)lines[i]->count / frames, lines[i]->line.c_str());
		}
		if (lines.size() > spike_gpu_lines_logged)
			fwprintf(spike_log, L"              ... and %Iu more lines\n", lines.size() - spike_gpu_lines_logged);
	}
	if (spike_window_d3d11_actions_gpu_frames) {
		fwprintf(spike_log, L"  D3D11 GPU time of the frame actions before Present (input, [Present]), per frame "
				L"(measured a few frames late): %.3fms over %u frames\n",
				spike_window_d3d11_actions_gpu_ms / spike_window_d3d11_actions_gpu_frames,
				spike_window_d3d11_actions_gpu_frames);
	}
	if (!spike_window_wait_callers.empty()) {
		vector<std::pair<HMODULE, SpikeWaitCaller>> callers(spike_window_wait_callers.begin(), spike_window_wait_callers.end());
		std::sort(callers.begin(), callers.end(), [](const auto &lhs, const auto &rhs) {
			return lhs.second.ticks > rhs.second.ticks;
		});
		fwprintf(spike_log, L"  Other waits on the render thread outside 3DMigoto by the module that called, per frame:\n");
		for (size_t i = 0; i < callers.size() && i < spike_wait_callers_logged; i++) {
			wchar_t path[MAX_PATH] = L"(unknown)";
			if (callers[i].first)
				GetModuleFileNameW(callers[i].first, path, MAX_PATH);
			const wchar_t *file = wcsrchr(path, L'\\');
			fwprintf(spike_log, L"  %8.3fms (x%-7.1f)  %ls\n", spike_ms(callers[i].second.ticks) / frames,
					(double)callers[i].second.count / frames, file ? file + 1 : path);
		}
	}
	if (!spike_window_sections.empty()) {
		vector<std::pair<const wstring*, const SpikeSectionTime*>> sections;
		INT64 total = 0;
		for (const auto &entry : spike_window_sections) {
			sections.emplace_back(&entry.first, &entry.second);
			total += entry.second.ticks;
		}
		std::sort(sections.begin(), sections.end(), [](const auto &lhs, const auto &rhs) {
			return lhs.second->ticks > rhs.second->ticks;
		});
		fwprintf(spike_log, L"  CPU time of command lists by ini section, without the command lists they run, per frame, "
				L"%.3fms in all:\n", spike_ms(total) / frames);
		for (size_t i = 0; i < sections.size() && i < spike_sections_logged; i++) {
			fwprintf(spike_log, L"  %8.3fms (x%-7.1f)  %ls\n", spike_ms(sections[i].second->ticks) / frames,
					(double)sections[i].second->count / frames, sections[i].first->c_str());
		}
		if (sections.size() > spike_sections_logged)
			fwprintf(spike_log, L"              ... and %Iu more sections\n", sections.size() - spike_sections_logged);
	}
	for (int i = 0; i < NUM_CATEGORIES; i++) {
		if (!spike_window_count[i][0] && !spike_window_count[i][1])
			continue;
		if (!heading_logged)
			fwprintf(spike_log, L"  Per frame, on the render thread and on other threads:\n");
		if (i >= Profiling::Spike::FIRST_NESTED && !nested_logged) {
			spike_log_outside((double)frames);
			fwprintf(spike_log, L"  Nested per-frame measurements (inclusive; may overlap), less %.0fns a measurement "
					L"for the timer itself:\n", spike_ms(spike_timer_ticks) * 1e6);
			nested_logged = true;
		}
		heading_logged = true;
		// The self times are left as they are: they add up to their parent's
		double timer = i >= Profiling::Spike::FIRST_NESTED && i < Profiling::Spike::CL_OTHER ? spike_timer_ticks : 0;
		fwprintf(spike_log, L"  %8.3fms (x%-7.1f) %8.3fms (x%-7.1f)  %ls\n",
				max(0.0, spike_ms(spike_window_ticks[i][0] - timer * spike_window_count[i][0])) / frames,
				(double)spike_window_count[i][0] / frames,
				max(0.0, spike_ms(spike_window_ticks[i][1] - timer * spike_window_count[i][1])) / frames,
				(double)spike_window_count[i][1] / frames,
				spike_category_names[i]);
		if (spike_window_bytes[i][0] || spike_window_bytes[i][1])
			fwprintf(spike_log, L"              bytes/frame: render %.1f, other %.1f\n",
					(double)spike_window_bytes[i][0] / frames, (double)spike_window_bytes[i][1] / frames);
	}
	if (!nested_logged)
		spike_log_outside((double)frames);
	heading_logged = false;
	for (unsigned i = 0; i < Profiling::Spike::NUM_REASONS; i++) {
		if (!spike_window_reasons[i])
			continue;
		fwprintf(spike_log, L"%ls%ls %.1f", heading_logged ? L", " : L"  Per frame: ",
				Profiling::Spike::reason_names[i], (double)spike_window_reasons[i] / frames);
		heading_logged = true;
	}
	fwprintf(spike_log, heading_logged ? L"\n\n" : L"\n");
	fflush(spike_log);

	memset(spike_window_reasons, 0, sizeof(spike_window_reasons));
	spike_window_frames.clear();
	spike_window_total_ms = 0;
	spike_window_spikes = 0;
	spike_window_gpu_queues.clear();
	spike_window_gpu_lines.clear();
	spike_window_sections.clear();
	spike_window_wait_callers.clear();
	spike_window_d3d11_actions_gpu_ms = 0;
	spike_window_d3d11_actions_gpu_frames = 0;
	memset(spike_window_gpu_queue_frames, 0, sizeof(spike_window_gpu_queue_frames));
	memset(spike_window_gpu_queue_incomplete, 0, sizeof(spike_window_gpu_queue_incomplete));
	memset(spike_window_ticks, 0, sizeof(spike_window_ticks));
	memset(spike_window_count, 0, sizeof(spike_window_count));
	memset(spike_window_bytes, 0, sizeof(spike_window_bytes));
}

void Profiling::Spike::gpu_queues(GpuApi api, unsigned frame_no, const GpuQueueFrame *queues, size_t count, bool complete)
{
	if (!threshold)
		return;
	AcquireSRWLockExclusive(&spike_events_lock);
	if (spike_gpu_queue_frames.size() < 256)
		spike_gpu_queue_frames.push_back({api, frame_no, vector<GpuQueueFrame>(queues, queues + count), complete});
	ReleaseSRWLockExclusive(&spike_events_lock);
}

void Profiling::Spike::gpu_lines(const GpuLine *lines, size_t count)
{
	if (!threshold)
		return;
	AcquireSRWLockExclusive(&spike_events_lock);
	spike_gpu_lines.insert(spike_gpu_lines.end(), lines, lines + count);
	ReleaseSRWLockExclusive(&spike_events_lock);
}

static void spike_log_gpu_queue_frames(const vector<SpikeGpuQueueFrames> &frames)
{
	SYSTEMTIME time;

	for (const SpikeGpuQueueFrames &frame : frames) {
		spike_window_gpu_queue_frames[frame.api]++;
		if (!frame.complete)
			spike_window_gpu_queue_incomplete[frame.api]++;
		for (const Profiling::Spike::GpuQueueFrame &queue : frame.queues) {
			Profiling::Spike::GpuQueueFrame *sum = NULL;
			for (SpikeGpuQueueSum &entry : spike_window_gpu_queues) {
				if (entry.api == frame.api && entry.times.queue == queue.queue)
					sum = &entry.times;
			}
			if (!sum) {
				spike_window_gpu_queues.push_back({frame.api, {queue.queue, queue.kind}});
				sum = &spike_window_gpu_queues.back().times;
			}
			sum->submissions += queue.submissions;
			sum->busy_ms += queue.busy_ms;
			sum->ours_ms += queue.ours_ms;
			sum->cpu_ms += queue.cpu_ms;
			sum->mod_wait_ms += queue.mod_wait_ms;
			sum->game_wait_ms += queue.game_wait_ms;
			sum->present_ms += queue.present_ms;
			sum->other_ms += queue.other_ms;
		}
		if (std::find(std::begin(spike_slow_frames), std::end(spike_slow_frames), frame.frame_no) == std::end(spike_slow_frames))
			continue;
		GetLocalTime(&time);
		fwprintf(spike_log, L"[%02u:%02u:%02u.%03u] GPU of frame %u per %ls queue%ls:\n",
				time.wHour, time.wMinute, time.wSecond, time.wMilliseconds, frame.frame_no,
				spike_gpu_api_names[frame.api], frame.complete ? L"" : L" (submissions left out)");
		for (const Profiling::Spike::GpuQueueFrame &queue : frame.queues)
			spike_log_gpu_queue(frame.api, queue, 1);
		fwprintf(spike_log, L"\n");
	}
}

void Profiling::Spike::frame(bool mods_disabled)
{
	vector<SpikeGpuQueueFrames> gpu_queue_frames;
	vector<GpuLine> lines_timed;
	std::unordered_map<UINT_PTR, SpikeSection> sections;
	INT64 ticks[NUM_CATEGORIES][2];
	unsigned count[NUM_CATEGORIES][2];
	UINT64 bytes[NUM_CATEGORIES][2];
	unsigned counters[ARRAYSIZE(spike_counters)];
	LONG reasons[NUM_REASONS];
	vector<SpikeEvent> events;
	unsigned events_dropped;
	LARGE_INTEGER now;
	SYSTEMTIME time;

	if (!threshold)
		return;
	const bool desktop_only = DesktopProfile::standalone;
	bool shim_disabled = mods_disabled;
	int mod_state = spike_observed_mod_state.load(std::memory_order_relaxed);
	mods_disabled |= mod_state == 0;

	QueryPerformanceCounter(&now);
	INT64 frame_ticks = now.QuadPart - spike_last_present;
	bool first_frame = !spike_last_present;
	spike_last_present = now.QuadPart;
	spike_present_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);

	for (int i = 0; i < NUM_CATEGORIES; i++) {
		for (int thread = 0; thread < 2; thread++) {
			ticks[i][thread] = spike_totals[i][thread].ticks.exchange(0, std::memory_order_relaxed);
			count[i][thread] = spike_totals[i][thread].count.exchange(0, std::memory_order_relaxed);
			bytes[i][thread] = spike_totals[i][thread].bytes.exchange(0, std::memory_order_relaxed);
		}
	}

	for (size_t i = 0; i < ARRAYSIZE(spike_counters); i++) {
		const auto &counter = spike_counters[i].counter;
		if (auto interval = std::get_if<std::atomic<unsigned> *>(&counter)) {
			counters[i] = (*interval)->exchange(0, std::memory_order_relaxed);
			continue;
		}
		unsigned current = *std::get<unsigned *>(counter);
		// The performance monitor zeroes these whenever it starts a new interval:
		counters[i] = current >= spike_counters_prev[i] ? current - spike_counters_prev[i] : current;
		spike_counters_prev[i] = current;
	}

	for (unsigned i = 0; i < NUM_REASONS; i++)
		reasons[i] = InterlockedExchange(&reason_counts[i], 0);

	AcquireSRWLockExclusive(&spike_events_lock);
	events.swap(spike_events);
	events_dropped = spike_events_dropped;
	spike_events_dropped = 0;
	gpu_queue_frames.swap(spike_gpu_queue_frames);
	lines_timed.swap(spike_gpu_lines);
	sections.swap(spike_sections);
	if (!desktop_only) {
		for (const auto &entry : spike_wait_callers) {
			SpikeWaitCaller &sum = spike_window_wait_callers[entry.first];
			sum.ticks += entry.second.ticks;
			sum.count += entry.second.count;
		}
		spike_window_d3d11_actions_gpu_ms += spike_d3d11_actions_gpu_ms;
		spike_window_d3d11_actions_gpu_frames += spike_d3d11_actions_gpu_frames;
	}
	spike_wait_callers.clear();
	spike_d3d11_actions_gpu_ms = 0;
	spike_d3d11_actions_gpu_frames = 0;
	ReleaseSRWLockExclusive(&spike_events_lock);

	if (DesktopProfile::active)
		DesktopProfile::collect(ticks, count, bytes, counters, reasons, sections, gpu_queue_frames);
	if (desktop_only || !spike_log)
		return;

	for (const auto &entry : sections) {
		SpikeSectionTime &sum = spike_window_sections[entry.second.name];
		sum.ticks += entry.second.time.ticks;
		sum.count += entry.second.time.count;
	}

	for (GpuLine &line : lines_timed) {
		GpuLine &sum = spike_window_gpu_lines[line.line];
		if (sum.line.empty())
			sum.line = std::move(line.line);
		sum.ms += line.ms;
		sum.count += line.count;
	}

	spike_log_gpu_queue_frames(gpu_queue_frames);

	if (!spike_mod_state_logged || mods_disabled != spike_mods_disabled ||
		mod_state != spike_window_mod_state || shim_disabled != spike_window_shim_disabled) {
		spike_log_window();
		spike_mods_disabled = mods_disabled;
		spike_window_mod_state = mod_state;
		spike_window_shim_disabled = shim_disabled;
		spike_mod_state_logged = true;
		GetLocalTime(&time);
		fwprintf(spike_log, L"[%02u:%02u:%02u.%03u] observed mod state: %ls; shim %ls; %ls=%ls\n",
				time.wHour, time.wMinute, time.wSecond, time.wMilliseconds,
				mods_disabled ? L"OFF" : L"ON", shim_disabled ? L"OFF" : L"ON",
				spike_mod_variable.empty() ? L"mod state variable" : spike_mod_variable.c_str(),
				mod_state < 0 ? L"unavailable" : mod_state ? L"ON" : L"OFF");
		fflush(spike_log);
	}
	if (first_frame)
		return;

	double frame_ms = spike_ms(frame_ticks);
	spike_window_frames.push_back((float)frame_ms);
	spike_window_total_ms += frame_ms;
	for (unsigned i = 0; i < NUM_REASONS; i++)
		spike_window_reasons[i] += reasons[i];
	for (int i = 0; i < NUM_CATEGORIES; i++) {
		for (int thread = 0; thread < 2; thread++) {
			spike_window_ticks[i][thread] += ticks[i][thread];
			spike_window_count[i][thread] += count[i][thread];
			spike_window_bytes[i][thread] += bytes[i][thread];
		}
	}

	bool slow = frame_ticks >= threshold
		|| (spike_relative && spike_average_ms && frame_ms >= spike_average_ms * spike_relative);
	if (slow)
		spike_window_spikes++;
	if (spike_window_total_ms >= spike_window_ms)
		spike_log_window();

	if (!slow) {
		if (spike_average_ms == 0)
			spike_average_ms = frame_ms;
		else
			spike_average_ms += (frame_ms - spike_average_ms) * 0.05;
		return;
	}

	unsigned frame_no = G->frame_no.load(std::memory_order_relaxed);
	spike_slow_frames[spike_slow_frames_next++ % ARRAYSIZE(spike_slow_frames)] = frame_no;
	GetLocalTime(&time);
	fwprintf(spike_log, L"[%02u:%02u:%02u.%03u] frame %u: %.2fms (recent average %.2fms)%ls\n",
			time.wHour, time.wMinute, time.wSecond, time.wMilliseconds,
			frame_no, frame_ms, spike_average_ms, mods_disabled ? L", mods OFF" : L"");

	INT64 accounted = 0;
	for (int i = 0; i < FIRST_NESTED; i++)
		accounted += ticks[i][0];
	fwprintf(spike_log, L"  Render thread:\n");
	spike_log_totals(NULL, ticks, count, bytes, 0, FIRST_NESTED, 0);
	fwprintf(spike_log, L"  %10.2fms  outside 3DMigoto (game, driver)\n",
			spike_ms(frame_ticks > accounted ? frame_ticks - accounted : 0));
	spike_log_totals(L"Included in the above (inclusive; may overlap)", ticks, count, bytes, FIRST_NESTED, NUM_CATEGORIES, 0);
	spike_log_totals(L"Other threads (categories may overlap)", ticks, count, bytes, 0, NUM_CATEGORIES, 1);

	if (!events.empty()) {
		std::sort(events.begin(), events.end(), [](const SpikeEvent &lhs, const SpikeEvent &rhs) {
			return lhs.ticks > rhs.ticks;
		});
		fwprintf(spike_log, L"  Slowest operations:\n");
		size_t logged = events.size() < spike_max_events_logged ? events.size() : spike_max_events_logged;
		for (size_t i = 0; i < logged; i++) {
			fwprintf(spike_log, L"  %10.2fms  %ls: %ls%ls\n",
					spike_ms(events[i].ticks), spike_category_names[events[i].category],
					events[i].name.c_str(), events[i].other_thread ? L" (other thread)" : L"");
		}
		if (events.size() + events_dropped > logged)
			fwprintf(spike_log, L"              ... and %Iu more\n", events.size() + events_dropped - logged);
	}

	bool reasons_logged = false;
	for (unsigned i = 0; i < NUM_REASONS; i++) {
		if (!reasons[i])
			continue;
		fwprintf(spike_log, L"%ls%ls %d", reasons_logged ? L", " : L"  Stopped for: ", reason_names[i], reasons[i]);
		reasons_logged = true;
	}
	if (reasons_logged)
		fwprintf(spike_log, L"\n");

	bool counters_logged = false;
	for (size_t i = 0; i < ARRAYSIZE(spike_counters); i++) {
		if (!counters[i])
			continue;
		fwprintf(spike_log, L"%ls%ls %u", counters_logged ? L", " : L"  Counters: ", spike_counters[i].name, counters[i]);
		counters_logged = true;
	}
	fwprintf(spike_log, counters_logged ? L"\n\n" : L"\n");
	fflush(spike_log);
}
