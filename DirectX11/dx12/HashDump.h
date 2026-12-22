#pragma once

#include <atomic>
#include <string_view>

#include "BufferHash.h"
#include "PipelineRegistry.h"

class Dx12GraphicsCommandList;

// Tells how well the identification layer does against the mods that are
// installed: hashes collected during startup or diagnostics are checked
// against the loaded [TextureOverride] and [ShaderOverride] sections.
// The totals go to the log with the frame statistics.
//
// With dx12_dump_hashes in [Hunting], hashes identified while enabled are
// also written to CSV files next to the log for comparing against a D3D11
// session of the same scene:
//
//   dx12_shaders.csv   every distinct shader a pipeline was created with
//   dx12_textures.csv  every texture as it gets a hash
//   dx12_buffers.csv   every buffer upload that was hashed
//   dx12_draws.csv     what the draws of one frame use, a frame every few
//                      seconds as resolving that is far from free

// True while the draws being recorded go to dx12_draws.csv
extern std::atomic<bool> dx12_dump_draws;

void Dx12ConfigureHashCollection(bool dump, bool debug_log);

struct Dx12ShaderTiming {
	std::atomic<UINT64> ticks{}, count{};
};

struct Dx12ShaderStats {
	Dx12ShaderTiming hash, reflection, processing, patch, cache_load, pipeline;
	std::atomic<UINT64> hits{};
};
extern Dx12ShaderStats dx12_shader_stats;

class Dx12ShaderTimer {
	Dx12ShaderTiming &timing;
	LARGE_INTEGER start{};
public:
	explicit Dx12ShaderTimer(Dx12ShaderTiming &timing);
	bool active() const { return start.QuadPart != 0; }
	~Dx12ShaderTimer();
};

void Dx12DumpShader(Dx12ShaderStage stage, const Dx12ShaderInfo *info);
void Dx12DumpTexture(ID3D12Resource *texture, const char *source);
void Dx12DumpBuffer(ID3D12Resource *buffer, UINT64 offset, const Dx12BufferHash *hash);
void Dx12DumpDraw(Dx12GraphicsCommandList *list, const char *type, UINT count, UINT instances, UINT start, INT base_vertex);

// A line for the log that also goes to dx12_report.txt, as what the draw path
// has to say is needed most from sessions of a game run without a log
void Dx12DumpNote(const char *format, ...);
// Dx12DumpNote, but into dx12_report.txt without dx12_dump_hashes too: for
// what another key asked to have reported
void Dx12ReportNote(const char *format, ...);
// Only to dx12_report.txt, from any thread, also one that is in the middle of
// writing the report: the line is left out while another holds it
void Dx12DumpReportLineIfFree(const char *line);

void Dx12DumpFramePresented();
void Dx12WriteRayTrace(std::string_view records, bool raster = false);
void Dx12HashReport(bool info, bool last_startup_report);
