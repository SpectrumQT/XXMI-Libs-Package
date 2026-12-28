#include "../ShaderRecords.h"
#include "Analysis.h"
#include "Commands.h"
#include "Channel.h"

#include "../HackerDevice.h"
#include "../FrameAnalysis.h"
#include "../FrameCapture.h"
#include "../ShaderCache.h"
#include "../globals.h"
#include "../dx12/Bridge.h"

#include <algorithm>
#include <atomic>
#include <ctime>

namespace DesktopAnalysis {
using namespace DesktopProtocol;

namespace {
constexpr uint32_t directory_option = 1u << 27;
constexpr uint32_t desktop_options = directory_option | command_option | binding_option;
constexpr uint32_t options = desktop_options | 0x3f | (uint32_t)FrameAnalysisOptions::FMT_BUF_BIN
	| (uint32_t)FrameAnalysisOptions::FMT_BUF_TXT | (uint32_t)FrameAnalysisOptions::FMT_2D_DDS;

struct Writes {
	PassBatch passes;
	std::unique_ptr<BindingBatch> bindings;
	std::unique_ptr<CommandBatch> commands;
	uint64_t bytes = 0;
	std::vector<std::move_only_function<bool()>> files;
	std::atomic<bool> cancel{}, done{};
	uint32_t failed = 0;
	bool submitted = false;
};

struct Capture {
	std::unique_ptr<Writes> writes;
	Analyse request;
	AnalysisState state;
	uint32_t connection = 0;
	ULONGLONG deadline = 0;
	FrameAnalysisOptions defaults{}, current{};
	bool cancelled = false;
	bool changed = false;
};

Capture job;
std::atomic<bool> recording;
std::atomic<FrameAnalysisContext*> immediate;

void CALLBACK write_files(PTP_CALLBACK_INSTANCE instance, void *module)
{
	FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
	// The render thread owns the batch until done, including after cancellation.
	auto &writes = *job.writes;
	for (auto &file : writes.files) {
		if (writes.cancel)
			break;
		try {
			if (!file())
				++writes.failed;
		} catch (...) {
			++writes.failed;
		}
		file = nullptr;
	}
	writes.files.clear();
	writes.done = true;
}

void phase(uint8_t next)
{
	job.state.phase = next;
	job.state.frame = G->frame_no;
	job.changed = true;
}

void stop()
{
	G->analyse_frame = false;
	ShaderRecords::SetCaptureDirectory(nullptr);
	G->def_analyse_options = job.defaults;
	G->cur_analyse_options = job.current;
	recording = false;
	phase(ANALYSIS_SAVING);
	if (auto *context = immediate.exchange(nullptr)) {
		bool saved = context->CloseAnalysisLog();
		context->Release();
		LogClosed(saved);
	} else if (!FrameCapture::Current()) {
		LogClosed(false);
	}
}

FrameAnalysisContext *immediate_context(HackerDevice *device)
{
	FrameAnalysisContext *context = nullptr;
	if (!dx12_shim && device && device->GetHackerContext())
		device->GetHackerContext()->QueryInterface(IID_FrameAnalysisContext, (void**)&context);
	return context;
}
}

bool Recording() { return recording.load(std::memory_order_relaxed); }

PassBatch *Passes()
{
	return Recording() ? &job.writes->passes : nullptr;
}

BindingBatch *Bindings()
{
	return Recording() ? job.writes->bindings.get() : nullptr;
}

CommandBatch *RecordingCommands()
{
	return Recording() ? job.writes->commands.get() : nullptr;
}

bool IncludesContext(const FrameAnalysisContext *context)
{
	return !Recording() || immediate.load() == context;
}

bool Active()
{
	return job.state.phase == ANALYSIS_RECORDING || job.state.phase == ANALYSIS_SAVING;
}

void Missing(const char *reason)
{
	if (Active()) {
		if (!job.state.missing)
			job.state.detail = reason;
		job.state.missing++;
	}
}

bool Reserve(uint64_t bytes)
{
	if (!Active())
		return true;
	if (bytes > ((uint64_t)job.request.readback_mb << 20) - job.state.reserved_bytes) {
		Missing("readback budget exceeded");
		return false;
	}
	job.state.reserved_bytes += bytes;
	return true;
}

bool ReserveResource()
{
	if (!Active())
		return true;
	if (job.state.resources >= job.request.max_resources) {
		Missing("resource limit reached");
		return false;
	}
	job.state.resources++;
	return true;
}

bool Matches(uint32_t draw, const uint64_t *hashes, size_t count)
{
	if (!Recording())
		return true;
	const auto &filter = job.request;
	job.state.draws++;
	if (draw < filter.first_draw || (filter.last_draw && draw > filter.last_draw))
		return false;
	if (filter.shader && std::find(hashes, hashes + count, filter.shader) == hashes + count)
		return false;
	job.state.matched++;
	return true;
}

void Advance()
{
	if (!Recording())
		return;
	++job.state.recorded;
	job.changed = true;
	if (job.state.recorded >= job.request.frames) {
		stop();
	} else {
		++G->analyse_frame_no;
		if (auto *context = immediate.load())
			context->NextAnalysisFrame();
	}
}

void QueueWrite(size_t bytes, std::move_only_function<bool()> write)
{
	if (job.cancelled)
		return;
	auto &writes = *job.writes;
	if (bytes > (uint64_t(job.request.readback_mb) << 20) - writes.bytes || writes.files.size() >= job.request.max_resources) {
		Missing("file queue budget exceeded");
		return;
	}
	writes.files.push_back(std::move(write));
	writes.bytes += bytes;
}

void LogClosed(bool success)
{
	if (job.state.phase != ANALYSIS_SAVING)
		return;
	auto &writes = *job.writes;
	if (writes.submitted && !writes.done)
		return;
	if (!writes.submitted && job.state.draws && success && !job.cancelled)
		writes.files.emplace_back([batch = std::move(writes.passes), path = std::wstring(G->ANALYSIS_PATH)] {
			return batch.Write(path);
		});
	if (writes.bindings && success && !job.cancelled)
		writes.files.emplace_back([batch = std::move(writes.bindings), path = std::wstring(G->ANALYSIS_PATH)] {
			return batch->Write(path);
		});
	if (writes.commands && success && !job.cancelled)
		writes.files.emplace_back([batch = std::move(writes.commands), path = std::wstring(G->ANALYSIS_PATH)] {
			return batch->Write(path);
		});
	if (!writes.files.empty() && success && !job.cancelled) {
		writes.submitted = true;
		if (ShaderCache::submit_worker(write_files))
			return;
		writes.failed = UINT32(writes.files.size());
	}
	writes.files.clear();
	if (writes.failed) {
		job.state.missing += writes.failed;
		job.state.detail = "resource file write failed";
	}
	if (job.cancelled) {
		phase(ANALYSIS_CANCELLED);
	} else if (!success || !job.state.draws) {
		job.state.detail = job.state.draws ? "capture log unavailable" : "no draw or dispatch recorded";
		phase(ANALYSIS_FAILED);
	} else if (!job.state.matched) {
		job.state.detail = "no matching draw or dispatch";
		phase(ANALYSIS_PARTIAL);
	} else {
		phase(job.state.missing ? ANALYSIS_PARTIAL : ANALYSIS_COMPLETE);
	}
}

void CancelAnalysis()
{
	if (!Active())
		return;
	job.cancelled = true;
	job.writes->cancel = true;
	if (Recording()) {
		if (!immediate.load())
			FrameCapture::Cancel();
		stop();
	}
}

void UpdateAnalysis(uint32_t connection)
{
	if (!job.request.id)
		return;
	if (job.connection != connection || GetTickCount64() >= job.deadline)
		CancelAnalysis();
	if (job.state.phase == ANALYSIS_SAVING && job.writes->done)
		LogClosed(true);
	if (job.changed && connection == job.connection) {
		Event event{ EVENT_ANALYSIS_CHANGED, G->frame_no };
		DesktopChannelQueueMessage(DesktopSend::EVENT, MessageType::Event, 0, event, connection);
		job.changed = false;
	}
	if (job.connection != connection && !Active())
		job = {};
}

const char *Analysis(HackerDevice *device, const Analyse &cmd, AnalysisState &reply, uint32_t connection)
{
	if (cmd.action == ANALYSIS_BEGIN) {
		if (Active() || G->analyse_frame || G->gReloadConfigPending || FrameCapture::Current())
			return "BUSY";
		if (!cmd.frames || cmd.frames > 60 || !cmd.max_resources || cmd.max_resources > 4096
				|| !cmd.readback_mb || cmd.readback_mb > 512 || cmd.options & ~options
				|| (cmd.last_draw && cmd.first_draw > cmd.last_draw))
			return "INVALID_ARGUMENT";
		if (G->hunting != HUNTING_MODE_ENABLED)
			return "HUNT_NOT_READY";
		auto *context = immediate_context(device);
		if (!dx12_shim && !context)
			return "RESTART_WITH_HUNTING";
		wchar_t folder[96];
		time_t now = time(nullptr);
		tm local{};
		localtime_s(&local, &now);
		auto pos = wcsftime(folder, 64, L"FrameAnalysis-%Y-%m-%d-%H%M%S", &local);
		swprintf_s(folder + pos, 96 - pos, L"-%016llx", cmd.id);
		auto defaults = G->def_analyse_options;
		auto current = G->cur_analyse_options;
		if (context)
			context->CloseAnalysisLog();
		const bool configured = (cmd.options & directory_option) != 0;
		G->def_analyse_options = FrameAnalysisOptions(cmd.options & ~desktop_options);
		if (cmd.frames > 1)
			G->def_analyse_options |= FrameAnalysisOptions::HOLD;
		if (!Start(folder, configured)) {
			G->def_analyse_options = defaults;
			if (context)
				context->Release();
			return "DIRECTORY_FAILED";
		}
		job = {};
		job.defaults = defaults;
		job.writes = std::make_unique<Writes>();
		if (cmd.options & binding_option)
			job.writes->bindings = std::make_unique<BindingBatch>();
		if (cmd.options & command_option)
			job.writes->commands = std::make_unique<CommandBatch>();
		job.current = current;
		immediate = context;
		job.request = cmd;
		job.connection = connection;
		job.deadline = GetTickCount64() + 120000;
		job.state.requested = cmd.frames;
		const wchar_t *directory = configured ? G->ANALYSIS_PATH : folder;
		job.state.directory = DesktopUtf8(directory, wcslen(directory));
		job.state.options = cmd.options;
		phase(ANALYSIS_RECORDING);
		recording = true;
	} else if (cmd.id) {
		if (cmd.id != job.request.id || connection != job.connection)
			return "UNKNOWN_CAPTURE";
		if (cmd.action == ANALYSIS_CANCEL)
			CancelAnalysis();
	}
	if (cmd.id) {
		reply = job.state;
		reply.ready = true;
	} else {
		auto *context = immediate_context(device);
		reply.ready = dx12_shim || context;
		if (context)
			context->Release();
		reply.frame = G->frame_no;
		reply.options = options;
		reply.phase = Active() ? job.state.phase : G->analyse_frame ? ANALYSIS_EXTERNAL : ANALYSIS_IDLE;
		if (!reply.ready)
			reply.detail = "restart the game with hunting enabled";
		else if (G->hunting != HUNTING_MODE_ENABLED)
			reply.detail = "enable hunting before capture";
	}
	return nullptr;
}
}
