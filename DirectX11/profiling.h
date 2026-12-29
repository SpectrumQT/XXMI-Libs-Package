#pragma once

#include <wrl.h>
#include <atomic>
#include <string>

struct Dx12ResourceCreationTiming;

namespace Profiling {
	enum class Mode {
		NONE = 0,
		SUMMARY,
		TOP_COMMAND_LISTS,
		TOP_COMMANDS,
		CTO_WARNING,

		INVALID, // Must be last
	};

	class Overhead {
	public:
		LARGE_INTEGER cpu;
		unsigned count, hits;

		void clear();
	};

	struct State {
		LARGE_INTEGER start_time;
	};

	static inline void start(State *state)
	{
		QueryPerformanceCounter(&state->start_time);
	}

	static inline void end(State *state, Profiling::Overhead *overhead)
	{
		LARGE_INTEGER end_time;

		QueryPerformanceCounter(&end_time);
		overhead->cpu.QuadPart += end_time.QuadPart - state->start_time.QuadPart;
	}

	extern Mode mode;

	template<class T>
	static inline typename T::iterator lookup_map(T &map, typename T::key_type key, Profiling::Overhead *overhead)
	{
		Profiling::State state;

		if (Profiling::mode == Profiling::Mode::SUMMARY) {
			overhead->count++;
			Profiling::start(&state);
		}
		auto ret = map.find(key);
		if (Profiling::mode == Profiling::Mode::SUMMARY) {
			Profiling::end(&state, overhead);
			if (ret != map.end())
				overhead->hits++;
		}
		return ret;
	}

	void update_txt();
	void update_cto_warning(bool warn);
	void clear();

	extern Overhead present_overhead;
	extern Overhead overlay_overhead;
	extern Overhead draw_overhead;
	extern Overhead region_tracking_overhead;
	extern Overhead map_overhead;
	extern Overhead hash_tracking_overhead;
	extern Overhead stat_overhead;
	extern Overhead shaderregex_overhead;
	extern Overhead cursor_overhead;
	extern std::wstring text;
	extern std::wstring cto_warning;
	extern INT64 interval;
	extern bool freeze;

	extern Overhead shader_hash_lookup_overhead;
	extern Overhead shader_reload_lookup_overhead;
	extern Overhead shader_original_lookup_overhead;
	extern Overhead shaderoverride_lookup_overhead;
	extern Overhead texture_handle_info_lookup_overhead;
	extern Overhead textureoverride_lookup_overhead;
	extern Overhead resource_pool_lookup_overhead;
	// Building a resource's cached candidate lists (rare: first sight of the
	// resource, a hash change, or after config reload invalidates them):
	extern Overhead texture_override_fuzzy_match_overhead;
	// Looking up (and per-draw filtering) those already-cached candidates,
	// which is what actually runs on most draw calls:
	extern Overhead texture_override_candidates_lookup_overhead;

	extern unsigned resource_full_copies;
	extern unsigned resource_reference_copies;
	extern unsigned inter_device_copies;
	extern unsigned msaa_resolutions;
	extern unsigned buffer_region_copies;
	extern unsigned views_cleared;
	extern unsigned shader_resource_bind_calls;
	extern unsigned shader_resource_slots_bound;
	extern unsigned constant_buffer_bind_calls;
	extern unsigned constant_buffer_slots_bound;
	extern unsigned resources_created;
	extern unsigned resources_shared;
	extern unsigned resource_pool_swaps;
	extern unsigned max_copies_per_frame_exceeded;
	extern unsigned injected_draw_calls;
	extern unsigned skipped_draw_calls;
	extern unsigned max_executions_per_frame_exceeded;
	extern unsigned iniparams_updates;
	extern unsigned video_frames_shown;
	// Uses of a video texture where the frame of its clock was not decoded
	// yet, so an earlier frame stayed
	extern unsigned video_frames_late;

	// Spike log: the performance monitor above averages over its interval,
	// which hides a single slow frame. This instead keeps per-frame totals
	// that are thrown away at every Present unless the frame took longer
	// than the threshold, in which case they are written to
	// d3d11_spike_log.txt along with the individual slow operations.
	namespace Spike {
		enum Category {
			// Mutually exclusive on the render thread, so the frame
			// time left after subtracting these was spent outside
			// 3DMigoto (game or driver):
			PRESENT_PRE,
			PRESENT_CALL,
			PRESENT_POST,
			DRAW_PRE,
			DRAW_POST,
			MAP,
			SHADER_CREATE,
			RESOURCE_CREATE,
			DX12_APPLY,
			DX12_EXECUTE,
			DX12_EXECUTE_DRIVER,
			DX12_PIPELINE,
			DX12_PIPELINE_DRIVER,
			DX12_TEXTURE_HASH,
			DX12_BUFFER_HASH,
			DX12_UPLOAD_HASH_COPY,
			VK_GAME_OBJECT,
			VK_GAME_MEMORY,
			VK_GAME_RECORD,
			VK_GAME_SUBMIT,
			VK_GAME_PRESENT,
			// Nested inside the above (or inside each other):
			MOD_RESOURCE_ON_USE,
			MOD_SHADER_ON_USE,
			MOD_VIDEO_WAIT,
			SHADER_CREATE_DRIVER,
			SHADER_REGEX,
			SHADER_REGEX_CACHE,
			SHADER_REGEX_ANALYSIS,
			SHADER_REGEX_DRIVER,
			CONFIG_RELOAD,
			LOCK_WAIT,
			DX12_DRAW,
			DX12_DISPATCH,
			DX12_SUBMIT,
			DX12_GPU_WAIT,
			DX12_MOD_PIPELINE,
			DX12_MOD_RESOURCE,
			DX12_RENAME,
			DX12_UPKEEP,
			DX12_RASTER_INPUTS,
			DX12_RASTER_DRAW,
			DX12_RASTER_RESOLVE,
			DX12_REACH,
			DX12_FILTER,
			DX12_DESCRIPTORS,
			DX12_MIRROR,
			DX12_FILTER_BUFFERS,
			DX12_FILTER_VIEWS,
			DX12_GAME_DISPATCHED,
			DX12_EXECUTE_STATES,
			DX12_EXECUTE_WRITES,
			RESOURCE_FILE_OPEN,
			RESOURCE_FILE_READ,
			RESOURCE_FILE_UPLOAD,
			RESOURCE_FILE_RECORD,
			RESOURCE_FILE_BUFFER,
			RESOURCE_FILE_DDS,
			RESOURCE_FILE_WIC,
			RESOURCE_WIC_CACHE_READ,
			RESOURCE_WIC_DECODE,
			RESOURCE_WIC_CACHE_WRITE,
			RESOURCE_FILE_SHARE,
			DX12_UPLOAD_PAGE,
			DX12_UPLOAD_COPY,
			DX12_UPLOAD_HASH_FINISH,
			DX12_UPLOAD_HASH_RING,
			VK_DRAW,
			VK_MOD_PIPELINE,
			VK_TEXTURE_IMAGE,
			VK_TEXTURE_COPY,
			VK_MEMORY,
			VK_TRANSFERS,
			COMMAND_LIST,
			VK_CB_LOOKUP,
			VK_SRV_LOOKUP,
			VK_BUFFER_PUBLISH,
			VK_REGION_HASH,
			VK_CONSTANT_READ,
			VK_SHADOW_FILL,
			VK_SHADOW_UPLOAD,
			VK_REFRESH,
			VK_REFRESH_WAIT,
			VK_REFRESH_UPLOAD,
			VK_MOD_BINDINGS,
			VK_RECORD_DRAWS,
			VK_FORGET_CONSTANTS,
			// Blocking waits, see WaitTiming.h:
			WAIT_D3D12_FENCE,
			WAIT_FRAME_LATENCY,
			WAIT_RENDER_INSIDE,
			WAIT_RENDER_OUTSIDE,
			DISPATCH_PRE,
			OVERRIDE_CHECK,
			TEXTURE_SIGNATURE,
			SKIN_RESOLVE,
			PRESENT_PASS,
			// With spike_log_command_detail, see SelfTime:
			CL_OTHER,
			CL_CHECK_BATCH,
			CL_COPY,
			CL_CUSTOM_SHADER,
			CL_DRAW,
			CL_BINDINGS,
			CL_INI_PARAMS,
			CL_VK_CB,
			CL_VK_SRV,
			CL_VK_PUBLISH,
			CL_PUBLISH_LOOKUP,
			CL_PUBLISH_MAPPED,
			CL_PUBLISH_CREATE,
			CL_PUBLISH_SOURCE,
			CL_PUBLISH_HANDLE,
			CL_PUBLISH_LAZY,
			CL_VK_REGION_HASH,
			CL_VK_MOD_BINDINGS,
			CL_PREPARE_DRAW,
			CL_PREPARE_DRAW_PIPELINE,
			CL_PREPARE_DRAW_RESOURCES,
			CL_PREPARE_DRAW_TABLES,
			CL_PREPARE_DISPATCH,
			CL_D3D12_BARRIER,
			CL_D3D12_COPY,
			CL_D3D12_DISPATCH,
			// Part of CL_OTHER, measured on one in SAMPLED_INTERVAL:
			CL_IF_CONDITIONS,

			NUM_CATEGORIES, // Must be last
		};
		const Category FIRST_NESTED = MOD_RESOURCE_ON_USE;

		// In QueryPerformanceCounter ticks, 0 while disabled:
		extern std::atomic<INT64> threshold;
		extern std::atomic<bool> command_detail;
		extern std::atomic<unsigned> depth_copies_reused;

		// A frame is logged for taking threshold_ms, or relative times
		// the recent average, whichever is given
		void init(float threshold_ms, float relative, bool detail, const wchar_t *log_dir);
		void add(Category category, INT64 start, const wchar_t *name, UINT64 id, UINT64 bytes = 0);
		void add_dx12_rename(INT64 start, UINT64 width, bool keep_contents, bool succeeded,
				size_t spares_before, size_t busy_spares_checked,
				const Dx12ResourceCreationTiming &creation);
		void frame(bool mods_disabled = false);
		// What a queue did in a frame, known a few frames after its
		// Present, see Dx12GpuTiming and VkGpuTiming
		enum GpuApi { GPU_D3D12, GPU_VULKAN, NUM_GPU_APIS };
		struct GpuQueueFrame {
			// The queue's address
			UINT64 queue;
			const wchar_t *kind;
			unsigned submissions;
			double busy_ms;
			// Of busy_ms, the submissions of the mods' own work
			double ours_ms;
			// Idle before a submission: until the CPU handed it to
			// the queue, then after what the queue was handed
			// before it (a wait the mods added, a wait of the game,
			// a Present, nothing)
			double cpu_ms, mod_wait_ms, game_wait_ms, present_ms, other_ms;
		};
		void gpu_queues(GpuApi api, unsigned frame_no, const GpuQueueFrame *queues, size_t count, bool complete);
		// D3D12: GPU time of what the mods' own list did for an ini
		// line, in the submissions whose results came in since the last
		struct GpuLine {
			std::wstring line;
			double ms;
			unsigned count;
		};
		void gpu_lines(const GpuLine *lines, size_t count);
		// D3D11: GPU time of the frame actions before Present of a
		// frame, known a few frames later
		void d3d11_frame_actions_gpu(double ms, unsigned frame);
		// A wait on the render thread outside 3DMigoto, by the module
		// whose code called it
		void wait_caller(HMODULE module, INT64 ticks);
		bool on_render_thread();
		void configure_mod_state(const wchar_t *variable);
		void sample_mod_state();

		// Things counted per frame for whoever has names for them,
		// listed with the summaries and the slow frames
		const unsigned NUM_REASONS = 32;
		extern const wchar_t *reason_names[NUM_REASONS];
		extern volatile LONG reason_counts[NUM_REASONS];
		static inline void reason(unsigned index, const wchar_t *name)
		{
			if (!threshold || index >= NUM_REASONS)
				return;
			reason_names[index] = name;
			InterlockedIncrement(&reason_counts[index]);
		}

		extern thread_local const wchar_t *command_line;
		// Scopes of the categories before FIRST_NESTED the thread is
		// in, which is time the summaries do not count as outside
		// 3DMigoto
		extern thread_local unsigned top_level_scopes;

		class CommandScope {
			const wchar_t *previous = nullptr;
			bool active;
		public:
			CommandScope(bool enabled, const wchar_t *line) : active(enabled && *line)
			{
				if (active) {
					previous = command_line;
					command_line = line;
				}
			}

			~CommandScope()
			{
				if (active)
					command_line = previous;
			}
		};

		class Scope {
			LARGE_INTEGER start;
			Category category;
			// Only read if the operation turns out slow enough to
			// be listed by itself, so has to outlive the scope:
			const wchar_t *name;
			UINT64 id;
			UINT64 bytes;
		public:
			Scope(Category category, const wchar_t *name = NULL, UINT64 id = 0) :
				category(category), name(name), id(id), bytes(0)
			{
				start.QuadPart = 0;
				if (threshold) {
					QueryPerformanceCounter(&start);
					if (category < FIRST_NESTED)
						top_level_scopes++;
				}
			}

			~Scope()
			{
				if (start.QuadPart) {
					if (category < FIRST_NESTED)
						top_level_scopes--;
					add(category, start.QuadPart, name, id, bytes);
				}
			}

			void add_bytes(UINT64 count) { bytes += count; }

			// Leaves the time it lives out of the scope, for a call to
			// the driver in the middle of our part of a call
			class Paused {
				Scope &scope;
				LARGE_INTEGER at;
			public:
				Paused(Scope &scope) : scope(scope)
				{
					at.QuadPart = 0;
					if (scope.start.QuadPart) {
						QueryPerformanceCounter(&at);
						if (scope.category < FIRST_NESTED)
							top_level_scopes--;
					}
				}

				~Paused()
				{
					LARGE_INTEGER now;

					if (!at.QuadPart)
						return;
					if (scope.category < FIRST_NESTED)
						top_level_scopes++;
					QueryPerformanceCounter(&now);
					scope.start.QuadPart += now.QuadPart - at.QuadPart;
				}
			};
		};

		const unsigned SAMPLED_INTERVAL = 16;
		void add_sampled(Category category, INT64 ticks);

		extern thread_local UINT32 sample_state;

		// Picked at random rather than every SAMPLED_INTERVAL-th call,
		// so that calls a game makes in a repeating order are not
		// always sampled at the same position
		static inline bool sample_this_call()
		{
			UINT32 x = sample_state;

			if (!x)
				x = GetCurrentThreadId() * 2654435761u | 1;
			x ^= x << 13;
			x ^= x >> 17;
			x ^= x << 5;
			sample_state = x;
			return x % SAMPLED_INTERVAL == 0;
		}

		// A Scope for calls made thousands of times a frame, where
		// timing every call would cost more than the call itself:
		// times one call in SAMPLED_INTERVAL on average.
		class SampledScope {
			LARGE_INTEGER start;
			Category category;
		public:
			SampledScope(Category category) : category(category)
			{
				start.QuadPart = 0;
				if (threshold && sample_this_call())
					QueryPerformanceCounter(&start);
			}

			~SampledScope()
			{
				LARGE_INTEGER end;

				if (start.QuadPart) {
					QueryPerformanceCounter(&end);
					add_sampled(category, end.QuadPart - start.QuadPart);
				}
			}
		};

		// The time of a part of a command list less that of the parts
		// inside it, so that the categories add up to the time of the
		// outermost command list. Only runs inside a root, so what the
		// same code does for anything else is left out. Off unless
		// spike_log_command_detail is set, since unlike Scope these sit
		// on calls made thousands of times a frame.
		class SelfTime {
			LARGE_INTEGER start;
			Category category;
			INT64 children;
			SelfTime *parent;
			void begin(bool root);
			void end();
		public:
			SelfTime(Category category, bool root = false) : category(category)
			{
				start.QuadPart = 0;
				if (command_detail)
					begin(root);
			}

			~SelfTime()
			{
				if (start.QuadPart)
					end();
			}
		};

		// With spike_log_command_detail: the time of a command list
		// less that of the command lists it runs, listed by its ini
		// section. Without a section the time is its parent's.
		class SectionTime {
			LARGE_INTEGER start;
			const wchar_t *section;
			bool post;
			INT64 children;
			SectionTime *parent;
			void begin();
			void end();
		public:
			SectionTime(const wchar_t *section, bool post) : section(section), post(post)
			{
				start.QuadPart = 0;
				if (command_detail && section)
					begin();
			}

			~SectionTime()
			{
				if (start.QuadPart)
					end();
			}
		};
	}

}
