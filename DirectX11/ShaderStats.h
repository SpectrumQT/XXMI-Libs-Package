#pragma once

#include <atomic>
#include <windows.h>

namespace ShaderStats {
inline std::atomic<bool> enabled;

struct Metric {
	std::atomic<UINT64> count{}, ticks{};

	void add(UINT64 n = 1)
	{
		if (enabled.load(std::memory_order_relaxed))
			count.fetch_add(n, std::memory_order_relaxed);
	}

	void record(UINT64 duration)
	{
		ticks.fetch_add(duration, std::memory_order_relaxed);
		count.fetch_add(1, std::memory_order_relaxed);
	}

	void elapsed(LONGLONG start)
	{
		if (start) {
			LARGE_INTEGER end;
			QueryPerformanceCounter(&end);
			record(end.QuadPart - start);
		}
	}
};

inline Metric memory_hits, disk_hits, reads, writes, preprocess, patch;
inline Metric unavailable, invalid_files, assembly_mismatch;
inline Metric fxc, dxil, spirv, spirv_probe, signature_fit, includes, dxc_source_read, assembly, first_use;
inline Metric prepare, prepared_hits, pipeline_prepare;
inline Metric validate, disassemble, reflect, driver, queue_wait, draw_wait, pending_draws;
inline Metric jit, fit_wait, dxil_link, dxil_draw, dxil_prepare, dxil_wait;
inline Metric game_draws, mod_batches, classifications, rejections, patch_probes, callback_evaluations, callback_plans, selections, variants;
inline Metric pipeline_hits, queue_full, submit_failed;
inline Metric inference, unique_matches, ranked_matches, ambiguous_matches, weak_matches, no_matches, invalid_matches, emission_failures;

inline LONGLONG now()
{
	if (!enabled.load(std::memory_order_relaxed))
		return 0;
	LARGE_INTEGER time;
	QueryPerformanceCounter(&time);
	return time.QuadPart;
}

class Timer {
	Metric &metric;
	LONGLONG start = now();
public:
	explicit Timer(Metric &metric) : metric(metric) {}
	~Timer() { metric.elapsed(start); }
};

void report(unsigned frame);
}
