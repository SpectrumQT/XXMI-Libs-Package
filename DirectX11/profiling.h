#pragma once

#include <wrl.h>
#include <string>
#include <vector>
#include <d3d11.h>

class HackerDevice;

namespace Profiling {
	enum class Mode {
		NONE = 0,
		SUMMARY,
		TOP_COMMAND_LISTS,
		TOP_COMMANDS,
		CTO_WARNING,
		COMMAND_LIST_VARIABLES,
		CUSTOM_RESOURCES,
		POOLS,

		INVALID, // Must be last
	};

	enum class SortMode
	{
		DEFAULT,
		NAME,
		VALUE,
		TYPE,
		FORMAT,
		SIZE,
		STRIDE,
		SUBSTANTIATED,
		RESOURCE_ID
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
			if (ret != end(map))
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
	extern unsigned resource_pool_swaps;
	extern unsigned max_copies_per_frame_exceeded;
	extern unsigned injected_draw_calls;
	extern unsigned skipped_draw_calls;
	extern unsigned max_executions_per_frame_exceeded;
	extern unsigned iniparams_updates;

	// Values Viewer

	// Variables

	struct VariableColumn
	{
		int namespace_index = -1;
		int scroll_offset = 0;
	};

	extern std::vector<VariableColumn> variable_columns;
	extern int active_column;

	// Pools

	struct ResourcePoolColumn
	{
		int pool_index = -1;
		int scroll_offset = 0;
	};

	extern std::vector<ResourcePoolColumn> resource_pool_columns;
	extern int active_pool_column;

	extern const int column_width;
	extern const int visible_rows;

	// Custom Resources

	struct CustomResourceColumn
	{
		int namespace_index = -1;
		int resource_index = 0;
		int scroll_offset = 0;
	};

	extern std::vector<CustomResourceColumn> custom_resource_columns;
	extern int active_custom_resource_column;

	extern const int custom_resource_visible_rows;
	extern const int custom_resource_metadata_rows;

	// Sorting

	extern SortMode variable_sort_mode;
	extern bool variable_sort_descending;

	extern SortMode custom_resource_sort_mode;
	extern bool custom_resource_sort_descending;

	extern SortMode pool_sort_mode;
	extern bool pool_sort_descending;

	extern bool natural_sort;

	// Cache Sorting
	extern std::vector<int> sorted_variable_indices;
	extern std::vector<int> sorted_custom_resource_indices;
	extern std::vector<int> sorted_pool_indices;

	extern bool variable_sort_cache_dirty;
	extern bool custom_resource_sort_cache_dirty;
	extern bool pool_sort_cache_dirty;

	void NextSortMode(HackerDevice* device, void* private_dat);
	void ToggleSortDirection(HackerDevice* device, void* private_dat);
	void ToggleNaturalSort(HackerDevice* device, void* private_dat);

	bool NaturalSort(const std::wstring& lhs, const std::wstring& rhs);

	std::wstring SortModeToWString(SortMode mode);
	std::wstring SortingHeader(SortMode mode, bool descending);

	ID3D11Resource* GetSelectedCustomResource();
	DXGI_FORMAT GetSelectedCustomResourceFormat();
	UINT GetSelectedCustomResourceStride();
}
