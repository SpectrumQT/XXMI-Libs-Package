// Checks the desktop channel (docs/desktop-channel.md) without a game. Loads
// the d3d11.dll of a run folder, writes Mods\channel\mod.ini there with
// global variables, and presents a cleared WARP swap chain every frame while a
// client thread connects to the pipe the DLL serves. The client checks the
// handshake, a refused second client, Ping, GetVars and SetVars, the refusal
// of PickArm, then:
//
//   reload order  a SetVars carried out at the Present of the first
//                 configuration reload; RELOADED must leave before its
//                 VarsApplied
//   reconnect     disconnects during large variable requests; their responses
//                 must not reach the next connection
//   backpressure  512 GetVars and SetVars requests interleaved with unknown
//                 frames; each gets one matching reply or BUSY, and only
//                 acknowledged SetVars change variables
//   limits        responses of exactly 4 MiB and one byte over, which is
//                 rejected with the request ID and changes no variable
//   overlay       a shared texture of a second WARP device drawn over the
//                 presented frame, a held keyed mutex that must not stall
//                 the game, a shared memory section, input capture through
//                 the window's messages, and a reconnect that drops it all
//
//   channel.exe <run folder> [idle <seconds>]
//
// With idle it presents for that long without its client, for client.exe to
// connect to. Exits with 2 when a check fails, 1 when the DLL or D3D11 fails.

#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <fstream>
#include <map>
#include "../../../../../ThirdPartyLibs/nlohmann/json.hpp"
#include "../../../../../ShaderFingerprint/Fnv.h"
#include <d3dcompiler.h>
#include <math.h>
#include <stdio.h>
#include <algorithm>
#include <string>
#include <vector>
#include "../../../common/window.h"
#include "../../../../../DirectX11/desktop/Protocol.h"
#include "../../../../../DirectX11/MouseCapture.h"

#pragma comment(lib, "user32.lib")

using namespace DesktopProtocol;

typedef HRESULT (WINAPI *CreateFn)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
		const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

#define CHECK(call) do { HRESULT hr_ = (call); if (FAILED(hr_)) { printf("FAILED %s = 0x%08x\n", #call, (unsigned)hr_); exit(1); } } while (0)

static const UINT WIDTH = 320, HEIGHT = 180;
static const char *TEST_VARIABLE = "$\\Mods\\channel\\mod.ini\\test";
static const char *PERSIST_VARIABLE = "$\\Mods\\channel\\mod.ini\\preview";
static const char *OTHER_VARIABLE = "$\\Mods\\channel\\mod.ini\\other";
static volatile LONG failures;
static bool mouse_test;
static constexpr LRESULT GAME_MOUSE = 0x10000;
static volatile bool client_done;
static std::string run_folder;
// config_initialization_delay of the run folder's d3dx.ini
static DWORD reload_delay_ms;
static DWORD launch_tick, first_present_ms;
// After the first Present, which starts the channel, presents wait until the
// client lets them go on, so that the first configuration reload runs when
// the client chooses
static volatile LONG hold_present = 1, present_held, frames_presented;
enum AnalysisScene : LONG { NO_SCENE, TWO_SWAP_CHAINS, VOLUME_TEXTURE };
static volatile LONG analysis_scene, analysis_frames;
static HWND harness_window;
static bool srgb_back_buffer;
static uint64_t shader_hash;
// In srgb mode the render loop presents with a geometry shader bound that
// emits nothing, as a game may leave one bound after its last draw
static ID3D11GeometryShader *present_gs;
static volatile LONG present_gs_lost;
// Messages that reached the harness's own window procedure
static volatile LONG game_mouse_moves, game_keys, game_key_ups, game_button_ups, game_ime_chars;
// The render loop presents with an occlusion predicate set that skips
// rendering, as a game may leave it
static volatile LONG present_predicated;
// The render loop calls SetCursor(NULL) as a game that hides the cursor does,
// and records the cursor of the window's thread after every Present
static volatile LONG hide_window_cursor;
// The render loop calls TranslateMessage for every posted key press, as a
// game's message loop does
static volatile LONG translate_presses;
static HCURSOR volatile window_cursor;
// A pixel of the back buffer as presented, which the render loop reads when
// the client asks for it
static volatile LONG readback_x, readback_y, readback_pending;
static uint32_t readback_pixel;

static void expect(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		InterlockedIncrement(&failures);
}

static HANDLE open_pipe(DWORD *error)
{
	wchar_t name[64];
	_snwprintf_s(name, _TRUNCATE, L"\\\\.\\pipe\\nahida-migoto-%lu", GetCurrentProcessId());
	HANDLE h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	*error = h == INVALID_HANDLE_VALUE ? GetLastError() : 0;
	return h;
}

static bool write_all(HANDLE h, const std::vector<uint8_t> &data)
{
	DWORD n;
	return WriteFile(h, data.data(), (DWORD)data.size(), &n, NULL) && n == data.size();
}

template <class M> static bool send(HANDLE h, MessageType type, uint32_t id, M m)
{
	std::vector<uint8_t> frame;
	return EncodeFrame(type, id, m, &frame) && write_all(h, frame);
}

static bool read_exact(HANDLE h, void *out, DWORD size)
{
	uint8_t *p = (uint8_t*)out;
	while (size) {
		DWORD n = 0;
		if (!ReadFile(h, p, size, &n, NULL) || !n)
			return false;
		p += n;
		size -= n;
	}
	return true;
}

struct Received {
	FrameHeader header;
	std::vector<uint8_t> payload;
};

static bool receive(HANDLE h, Received *r)
{
	uint8_t header[HEADER_SIZE];
	if (!read_exact(h, header, HEADER_SIZE) || !ParseHeader(header, &r->header))
		return false;
	r->payload.resize(r->header.payload_size);
	return !r->header.payload_size || read_exact(h, r->payload.data(), r->header.payload_size);
}

// What the server sends on its own, between any two replies
static bool unsolicited(const Received &r)
{
	return r.header.request_id == 0 && (r.header.type == (uint16_t)MessageType::Event
		|| r.header.type == (uint16_t)MessageType::OverlaySurface || r.header.type == (uint16_t)MessageType::OverlayInput);
}

template <class M> static bool receive_as(HANDLE h, MessageType type, uint32_t id, M *m)
{
	Received r;
	do {
		if (!receive(h, &r))
			return false;
	} while (unsolicited(r));
	return r.header.type == (uint16_t)type && r.header.request_id == id && DecodePayload(r.payload.data(), r.payload.size(), m);
}

static bool error_reply(HANDLE h, uint32_t id, const char *code)
{
	Error e;
	return receive_as(h, MessageType::Error, id, &e) && e.code == code;
}

template <class M> static void check_large_rejection(HANDLE h, MessageType type, uint32_t id, M &message)
{
	Ping ping;
	ping.nonce = id;
	bool sent = send(h, type, id, message) && send(h, MessageType::Ping, id + 1, ping);
	expect("the oversized-response request fits in a frame", sent);
	if (!sent)
		return;
	Received r;
	if (!receive(h, &r)) {
		expect("the oversized-response request is answered", false);
		return;
	}
	Error error;
	bool rejected = r.header.type == (uint16_t)MessageType::Error && r.header.request_id == id
		&& DecodePayload(r.payload.data(), r.payload.size(), &error) && error.code == "RESPONSE_TOO_LARGE";
	expect("the oversized response is rejected with the request ID", rejected);
	if (r.header.type != (uint16_t)MessageType::Pong && !receive(h, &r)) {
		expect("Ping after rejection is answered", false);
		return;
	}
	Pong pong;
	expect("the connection remains usable after rejection", r.header.type == (uint16_t)MessageType::Pong
		&& r.header.request_id == id + 1 && DecodePayload(r.payload.data(), r.payload.size(), &pong) && pong.nonce == id);
}

static void check_variable_limits(HANDLE h)
{
	GetVars get;
	get.names.assign(64, std::string(65535, 'a'));
	size_t excess = HEADER_SIZE + 2 + get.names.size() * (65535 + 7) - MAX_FRAME_SIZE;
	get.names.back().resize(65535 - excess);
	VarsReply reply;
	bool ok = send(h, MessageType::GetVars, 100, get) && receive_as(h, MessageType::VarsReply, 100, &reply);
	expect("GetVars accepts a response of exactly 4 MiB", ok && reply.values.size() == get.names.size()
		&& reply.values.back().name == get.names.back() && !reply.values.back().exists);
	get.names.back().push_back('a');
	check_large_rejection(h, MessageType::GetVars, 101, get);

	SetVars set;
	set.vars.push_back({ TEST_VARIABLE, 9 });
	for (const std::string &filler : get.names)
		set.vars.push_back({ filler, 0 });
	size_t size = HEADER_SIZE + 8 + 2;
	for (const Assign &a : set.vars)
		size += 7 + a.name.size();
	set.vars.back().name.resize(set.vars.back().name.size() - (size - MAX_FRAME_SIZE) + 1);
	check_large_rejection(h, MessageType::SetVars, 103, set);
	get.names = { TEST_VARIABLE };
	ok = send(h, MessageType::GetVars, 105, get) && receive_as(h, MessageType::VarsReply, 105, &reply);
	expect("rejected SetVars does not change any variable", ok && reply.values.size() == 1
		&& reply.values[0].exists && reply.values[0].value == 5);

	set.vars.back().name.pop_back();
	VarsApplied applied;
	ok = send(h, MessageType::SetVars, 106, set) && receive_as(h, MessageType::VarsApplied, 106, &applied);
	expect("SetVars accepts a response of exactly 4 MiB", ok && applied.values.size() == set.vars.size()
		&& applied.values[0].exists && applied.values[0].value == 9 && applied.values.back().name == set.vars.back().name);
}

static bool wait_count(volatile LONG *count, LONG above);

static void check_profile(HANDLE h)
{
	Profile command;
	ProfileState state;
	auto call = [&](uint8_t action) {
		command.action = action;
		return send(h, MessageType::Profile, 188, command) && receive_as(h, MessageType::ProfileState, 188, &state);
	};
	command.id = 731;
	command.frames = 8193;
	command.action = PROFILE_BEGIN;
	expect("limit the profile buffer", send(h, MessageType::Profile, 188, command)
		&& error_reply(h, 188, "INVALID_ARGUMENT"));
	command.frames = 32;
	command.warmup = 1;
	command.flags = PROFILE_DETAIL;
	expect("start a detailed profile", call(PROFILE_BEGIN) && state.phase == PROFILE_WARMUP);
	command.id++;
	expect("a second profile cannot take over", send(h, MessageType::Profile, 188, command)
		&& error_reply(h, 188, "BUSY"));
	command.id--;
	expect("cancel detailed timing", call(PROFILE_CANCEL) && state.phase == PROFILE_CANCELLED);
	command.id++;
	command.frames = 3;
	command.flags = PROFILE_THREAD_CPU;
	command.limit = 2;
	expect("start a basic profile after cancellation", call(PROFILE_BEGIN));
	for (unsigned i = 0; i < 8 && state.phase != PROFILE_COMPLETE; ++i)
		if (!call(PROFILE_QUERY))
			break;
	expect("warmup is excluded and the page is bounded", state.phase == PROFILE_COMPLETE
		&& state.warmed == 1 && state.recorded == 3 && state.samples.size() == 2 && state.metrics.empty());
	command.offset = 2;
	expect("read the last profile sample", call(PROFILE_QUERY) && state.samples.size() == 1 && state.offset == 2);
}

static void check_analysis(HANDLE h)
{
	Hunt change;
	HuntState initial, state;
	auto hunt = [&](uint8_t action, HuntState &result) {
		change.action = action;
		return send(h, MessageType::Hunt, 131, change) && receive_as(h, MessageType::HuntState, 131, &result);
	};
	expect("read initial hunting state", hunt(HUNT_QUERY, initial));
	change.id = 123;
	expect("control hunting without a key", hunt(HUNT_BEGIN, state) && state.enabled && state.busy);
	change.mode = initial.mode == 2 ? 0 : 2;
	expect("change marking mode", hunt(HUNT_MODE, state) && state.mode == change.mode);
	change.id++;
	change.action = HUNT_END;
	expect("a foreign hunt cannot restore selection", send(h, MessageType::Hunt, 132, change)
		&& error_reply(h, 132, "UNKNOWN_HUNT"));
	change.id--;
	Analyse cmd;
	AnalysisState result;
	auto capture = [&](uint8_t action) {
		cmd.action = action;
		return send(h, MessageType::Analyse, 133, cmd) && receive_as(h, MessageType::AnalysisState, 133, &result);
	};
	expect("the immediate context can record frame analysis", capture(ANALYSIS_QUERY) && result.ready);
	constexpr uint32_t configured_directory = 1u << 27;
	expect("analysis advertises the configured directory", result.options & configured_directory);
	cmd.id = 321;
	cmd.action = ANALYSIS_BEGIN;
	cmd.max_resources = 10;
	cmd.readback_mb = 1;
	expect("reject zero frames", send(h, MessageType::Analyse, 134, cmd) && error_reply(h, 134, "INVALID_ARGUMENT"));
	cmd.frames = 60;
	expect("capture acceptance precedes execution", capture(ANALYSIS_BEGIN)
		&& result.phase == ANALYSIS_RECORDING && result.recorded == 0);
	expect("a second capture cannot displace the first", send(h, MessageType::Analyse, 135, cmd) && error_reply(h, 135, "BUSY"));
	expect("cancellation closes the recording", capture(ANALYSIS_CANCEL) && result.phase == ANALYSIS_CANCELLED
		&& result.recorded < 60 && capture(ANALYSIS_QUERY) && result.phase == ANALYSIS_CANCELLED);
	cmd.id++;
	cmd.frames = 1;
	expect("an empty frame is reported as failed", capture(ANALYSIS_BEGIN) && capture(ANALYSIS_QUERY)
		&& result.phase == ANALYSIS_FAILED && result.recorded == 1 && !result.detail.empty());
	InterlockedExchange(&analysis_scene, TWO_SWAP_CHAINS);
	expect("the secondary swap chain is presenting", wait_count(&analysis_frames, 0));
	cmd.id++;
	auto await_save = [&] {
		for (int i = 0; i < 200; ++i) {
			if (!capture(ANALYSIS_QUERY))
				return false;
			if (result.phase != ANALYSIS_SAVING)
				return true;
		}
		return false;
	};
	expect("only the driving swap chain advances the capture", capture(ANALYSIS_BEGIN) && await_save()
		&& result.phase == ANALYSIS_COMPLETE && result.draws == 1);
	cmd.id++;
	std::ifstream passes(run_folder + "\\" + result.directory + "\\passes.jsonl");
	unsigned color = 0, ini = 0, input = 0;
	bool linked = false;
	for (std::string text; std::getline(passes, text);) {
		auto row = nlohmann::json::parse(text);
		if (row.value("path", "") == "Mods\\channel\\mod.ini")
			ini = row.at("id");
		if (row.value("slot", "") == "o0" && row.at("width") == 320 && row.at("height") == 180)
			color = row.at("id");
		if (row.value("slot", "") == "vs-t1" && row.at("offset") == 32 && row.at("bytes") == 64)
			input = row.at("id");
		if (row.value("draw", 0) == 1 && ini && color && input) {
			auto &views = row.at("views");
			linked = std::find(views.begin(), views.end(), color) != views.end()
				&& std::find(views.begin(), views.end(), input) != views.end() && row.at("inis").at(0) == ini;
		}
	}
	expect("log-only capture links the output, VS buffer range and matching INI without readback", linked && !result.resources && !result.reserved_bytes);
	cmd.options = configured_directory | (1u << 26) | (1u << 25) | 0x208;
	cmd.max_resources = 1;
	bool saved = capture(ANALYSIS_BEGIN) && await_save();
	expect("metadata does not count against the buffer limit", saved && result.phase == ANALYSIS_COMPLETE
		&& result.resources == 1 && result.options == cmd.options);
	expect("configured capture uses the default parent", result.directory.starts_with(run_folder + "\\FrameAnalysis\\FrameAnalysis-"));
	std::ifstream bindings(result.directory + "\\bindings.jsonl");
	std::string line;
	bool window = false;
	while (std::getline(bindings, line)) {
		auto row = nlohmann::json::parse(line);
		if (row.value("slot", "") == "vs-cb0")
			window = row["draw"] == 1 && row["dump_offset"] == 256 && row["bytes"] == 256;
	}
	expect("the CBV preserves the visible DX11.1 range", window);
	std::ifstream commands(result.directory + "\\commands.jsonl");
	bool branch = false, assignment = false, second = false, outcome = false;
	std::map<int, std::string> definitions;
	unsigned slots = 0;
	int condition = 0, seq = 0;
	while (std::getline(commands, line)) {
		auto row = nlohmann::json::parse(line);
		if (row.contains("id"))
			definitions.emplace(row["id"].get<int>(), row["text"].get<std::string>());
		outcome |= row.value("outcome", "") == "issued" && row.value("draw", 0) == 1;
		if (!row.contains("definition"))
			continue;
		++seq;
		auto &text = definitions.at(row["definition"].get<int>());
		branch |= text.ends_with("if $trace >= 0") && row.value("result", "") == "true";
		assignment |= text.ends_with("$trace = 7") && row.value("value", "") == "7" && row.value("parent", 0) > 0;
		second |= text.ends_with("$trace_second = 13") && row.value("value", "") == "13";
		if (text.ends_with("if $trace == 7") && row.value("result", "") == "true")
			condition = seq;
		for (int i = 0; i < 4; ++i)
			if (row.value("slot", "") == "ps-t" + std::to_string(i) &&
					(i != 1 || (condition && row.value("parent", 0) == condition)))
				slots |= 1u << i;
	}
	expect("the command trace records the evaluated branch and assignment on the submitted draw",
		branch && assignment && second && outcome);
	expect("batched and ranged bindings retain their slots and condition", slots == 15);
	cmd.max_resources = 10;
	InterlockedExchange(&analysis_scene, VOLUME_TEXTURE);
	cmd.id++;
	cmd.options = 0x104; // DUMP_SRV | FMT_2D_DDS
	expect("an unsupported volume texture makes the capture partial", capture(ANALYSIS_BEGIN) && await_save()
		&& result.phase == ANALYSIS_PARTIAL && result.missing == 1 && !result.detail.empty());
	InterlockedExchange(&analysis_scene, NO_SCENE);
	expect("ending the hunt restores previous settings", hunt(HUNT_END, state)
		&& !state.busy && state.enabled == initial.enabled && state.mode == initial.mode);
}

static void check_trials(HANDLE h)
{
	TriggerBindingsReply keys;
	bool listed = send(h, MessageType::GetTriggerBindings, 130, GetKeyBindings{})
		&& receive_as(h, MessageType::TriggerBindingsReply, 130, &keys);
	uint64_t cycle = 0, hold = 0, fade = 0;
	for (const auto &key : keys.bindings) {
		if (key.section.ends_with("LogicalCycle"))
			cycle = key.id;
		if (key.section.ends_with("Fade"))
			fade = key.id;
		if (key.kind == KEY_HOLD)
			hold = key.id;
	}
	expect("logical binding IDs", listed && cycle && hold && cycle != hold);
	BindingTriggered result;
	auto trigger = [&](TriggerBinding request, const char *error = nullptr) {
		return send(h, MessageType::TriggerBinding, 131, request) &&
			(error ? error_reply(h, 131, error) : receive_as(h, MessageType::BindingTriggered, 131, &result));
	};
	expect("IniParams transition blocks a second press", fade && trigger({ fade, 21, BINDING_PRESS, 0, -1 })
		&& result.transitioning && trigger({ fade, 22, BINDING_PRESS, 0, 0 }, "TRANSITION_PENDING"));
	SweepBindingsReply sweep;
	bool conditional = false, sparse = false, pending = false, complete = false;
	listed = send(h, MessageType::GetSweepBindings, 132, GetKeyBindings{})
		&& receive_as(h, MessageType::SweepBindingsReply, 132, &sweep);
	for (const auto &key : sweep.bindings) {
		if (key.id == fade)
			pending = key.transitioning;
		if (key.id == cycle)
			complete = !key.conditional && key.vars.size() == 1 && key.vars[0].cycle_values.size() == 2;
		if (key.section.ends_with("Sparse")) {
			conditional = key.conditional;
			for (const auto &var : key.vars)
				if (var.name.ends_with("preview"))
					sparse = var.cycle_values.empty();
		}
	}
	expect("sweep metadata identifies conditional and partial cycles", listed && complete && conditional && sparse);
	expect("IniParams transition is visible in binding queries", pending);
	TriggerBinding next{ cycle, 1, BINDING_NEXT, 0, -1 };
	expect("logical cycle and retry", trigger(next) && result.before == -1 && result.after == 0
		&& trigger(next, "DUPLICATE_OPERATION"));
	expect("check a lost reply without repeating the step", trigger({ cycle, 1, BINDING_CHECK, 0, -2 })
		&& result.before == -1 && result.after == 0
		&& trigger({ hold, 1, BINDING_CHECK, 0, -2 }, "UNKNOWN_OPERATION")
		&& trigger({ cycle, 2, BINDING_CHECK, 0, -2 }, "UNKNOWN_OPERATION"));
	expect("stale index cannot advance a cycle", trigger({ cycle, 2, BINDING_NEXT, 0, -1 }, "BINDING_CHANGED"));
	expect("cycle boundaries and back", trigger({ cycle, 3, BINDING_PREVIOUS, 0, 0 }, "CONDITION_OR_BOUNDARY")
		&& trigger({ cycle, 4, BINDING_NEXT, 0, 0 }) && trigger({ cycle, 5, BINDING_PREVIOUS, 0, 1 })
		&& result.after == 0);
	expect("hold starts", trigger({ hold, 6, BINDING_HOLD, 80, -1 }) && result.after == 0);
	Sleep(350);
	expect("hold expires and can be released early", trigger({ hold, 7, BINDING_HOLD, 3000, -1 })
		&& trigger({ hold, 8, BINDING_RELEASE, 0, 0 }) && result.after == -1);
	Sleep(250);
	BeginTrial begin;
	begin.id = 41;
	begin.duration_ms = 10000;
	begin.vars = { { PERSIST_VARIABLE, 7 }, { "$missing", 8 } };
	TrialState state;
	GetVars get;
	get.names = { PERSIST_VARIABLE, OTHER_VARIABLE };
	VarsReply vars;
	auto read_values = [&](float preview, float other) {
		return send(h, MessageType::GetVars, 111, get) && receive_as(h, MessageType::VarsReply, 111, &vars)
			&& vars.values.size() == 2 && vars.values[0].exists && vars.values[1].exists
			&& vars.values[0].value == preview && vars.values[1].value == other;
	};
	auto start = [&]() {
		return send(h, MessageType::BeginTrial, 112, begin) && receive_as(h, MessageType::TrialState, 112, &state)
			&& state.id == begin.id && state.status == TRIAL_ACTIVE;
	};
	auto stop = [&](uint8_t status) {
		return send(h, MessageType::EndTrial, 113, EndTrial{ begin.id }) && receive_as(h, MessageType::TrialState, 113, &state)
			&& state.id == begin.id && state.status == status;
	};
	expect("a rejected preview changes no variables", send(h, MessageType::BeginTrial, 110, begin)
		&& error_reply(h, 110, "INVALID_VARIABLE") && read_values(3, 1));
	begin.vars.resize(1);
	expect("a preview is visible", start() && read_values(7, 1));
	expect("no trigger during preview", trigger({ cycle, 9, BINDING_NEXT, 0, 0 }, "BUSY"));
	expect("a second preview cannot replace the first", send(h, MessageType::BeginTrial, 114, begin)
		&& error_reply(h, 114, "BUSY"));
	expect("a different owner cannot restore a preview", send(h, MessageType::EndTrial, 115, EndTrial{ 42 })
		&& error_reply(h, 115, "UNKNOWN_TRIAL") && read_values(7, 1));
	expect("explicit restore is idempotent", stop(TRIAL_ENDED) && state.preserved.empty() && stop(TRIAL_ENDED) && read_values(3, 1));
	begin.id++;
	VarsApplied applied;
	SetVars set;
	set.vars = { { OTHER_VARIABLE, 6 } };
	auto reload = [&]() {
		ReloadQueued queued;
		if (!send(h, MessageType::ReloadConfig, 117, ReloadConfig{}) || !receive_as(h, MessageType::ReloadQueued, 117, &queued))
			return false;
		Received r;
		Event event;
		while (receive(h, &r)) {
			if (r.header.type == (uint16_t)MessageType::Event && DecodePayload(r.payload.data(), r.payload.size(), &event)
					&& event.kind == EVENT_RELOADED)
				return true;
		}
		return false;
	};
	bool ok = start() && send(h, MessageType::SetVars, 116, set) && receive_as(h, MessageType::VarsApplied, 116, &applied) && reload();
	expect("reload saves unrelated persistent edits without the preview", ok && stop(TRIAL_RELOADED) && read_values(3, 6));
	expect("reload invalidates binding IDs", trigger({ cycle, 10, BINDING_NEXT, 0, -2 }, "STALE_BINDING"));
	listed = send(h, MessageType::GetTriggerBindings, 130, GetKeyBindings{})
		&& receive_as(h, MessageType::TriggerBindingsReply, 130, &keys);
	for (const auto &key : keys.bindings)
		if (key.kind == KEY_HOLD)
			hold = key.id;
	auto overlay = [&](float other, float preview) {
		set.vars = { { OTHER_VARIABLE, other } };
		if (!send(h, MessageType::SetVars, 116, set) || !receive_as(h, MessageType::VarsApplied, 116, &applied))
			return false;
		for (int i = 0; i < 10; ++i)
			if (read_values(preview, other))
				return true;
		return false;
	};
	expect("releasing an overlapping preset restores the active hold", listed
		&& trigger({ hold, 11, BINDING_HOLD, 5000, -1 }) && read_values(7, 6) && overlay(9, 9) && overlay(6, 7));
	expect("reload during hold does not persist the temporary value", reload() && read_values(3, 6));
	begin.id++;
	begin.duration_ms = 150;
	expect("a bounded preview starts", start());
	Sleep(220);
	expect("expiry restores the original value", stop(TRIAL_EXPIRED) && read_values(3, 6));
	InterlockedExchange(&present_held, 0);
	InterlockedExchange(&hold_present, 1);
	begin.id++;
	Pong pong;
	ok = wait_count(&present_held, 0) && send(h, MessageType::BeginTrial, 122, begin)
		&& send(h, MessageType::Ping, 123, Ping{}) && receive_as(h, MessageType::Pong, 123, &pong);
	Sleep(220);
	InterlockedExchange(&hold_present, 0);
	expect("a preview queued while Present is stopped cannot apply after its deadline",
		ok && error_reply(h, 122, "EXPIRED") && read_values(3, 6));
	begin.id++;
	begin.duration_ms = 10000;
	set.vars = begin.vars;
	expect("a permanent write of the previewed value takes priority", start() && send(h, MessageType::SetVars, 118, set)
		&& receive_as(h, MessageType::VarsApplied, 118, &applied) && stop(TRIAL_ENDED)
		&& state.preserved.size() == 1 && !_stricmp(state.preserved.front().c_str(), PERSIST_VARIABLE) && read_values(7, 6));
	WatchVarsReply watch;
	auto configure = [&](WatchVars request, uint32_t count) {
		return send(h, MessageType::WatchVars, 119, request) && receive_as(h, MessageType::WatchVarsReply, 119, &watch)
			&& watch.mode == request.mode && watch.watched_count == count;
	};
	expect("additional watches merge with the base watch", configure({ WATCH_EXPLICIT, { TEST_VARIABLE } }, 1)
		&& configure({ WATCH_ADDITIONAL, { PERSIST_VARIABLE, TEST_VARIABLE } }, 2)
		&& configure({ WATCH_KEY_BOUND, {} }, 2));
	begin.id++;
	begin.vars = { { TEST_VARIABLE, 9 } };
	VarChanged change;
	expect("the shared watch reports a Desktop write", send(h, MessageType::BeginTrial, 120, begin)
		&& receive_as(h, MessageType::VarChanged, 0, &change) && change.source == VAR_CHANGE_DESKTOP
		&& change.changes.size() == 1 && change.changes.front().old_value == 2 && change.changes.front().new_value == 9
		&& receive_as(h, MessageType::TrialState, 120, &state));
	expect("clearing the shared watch retains the base", configure({ WATCH_EXPLICIT, { TEST_VARIABLE } }, 2)
		&& configure({ WATCH_CLEAR_ADDITIONAL, {} }, 1) && stop(TRIAL_ENDED));
	set.vars = { { TEST_VARIABLE, 5 } };
	begin.id++;
	expect("leave a preview active for the reconnect test", send(h, MessageType::SetVars, 121, set)
		&& receive_as(h, MessageType::VarsApplied, 121, &applied) && start());
}

static void check_reconnect(HANDLE *connection)
{
	Hello hello;
	hello.client = "reconnect harness";
	hello.min_version = hello.max_version = 1;
	GetVars large, barrier;
	large.names.assign(65535, "$\\missing-variable-xxxxxxxxxxxxxxxxxxxxxxxxx");
	barrier.names = { TEST_VARIABLE };
	bool isolated = true;
	for (unsigned trial = 0; trial < 12; trial++) {
		if (!send(*connection, MessageType::GetVars, 1000 + trial, large)) {
			expect("GetVars before reconnect is sent", false);
			return;
		}
		Sleep(10 + trial * 2);
		CloseHandle(*connection);
		DWORD error;
		for (unsigned retry = 0; retry < 500; retry++) {
			*connection = open_pipe(&error);
			if (*connection != INVALID_HANDLE_VALUE)
				break;
			Sleep(1);
		}
		HelloReply info;
		if (*connection == INVALID_HANDLE_VALUE || !send(*connection, MessageType::Hello, 1, hello)
				|| !receive_as(*connection, MessageType::HelloReply, 1, &info)
				|| !send(*connection, MessageType::GetVars, 2, barrier)) {
			expect("the new connection accepts requests", false);
			return;
		}
		Received received;
		bool answered = false;
		while (receive(*connection, &received)) {
			if (unsolicited(received))
				continue;
			if (received.header.request_id >= 1000) {
				isolated = false;
				continue;
			}
			VarsReply reply;
			answered = received.header.type == (uint16_t)MessageType::VarsReply
				&& received.header.request_id == 2 && DecodePayload(received.payload.data(), received.payload.size(), &reply)
				&& reply.values.size() == 1 && reply.values[0].exists && reply.values[0].value == 5;
			break;
		}
		expect("the new connection receives its own variable response", answered);
	}
	expect("responses from disconnected clients never reach a new connection", isolated);
}

static std::string pressure_variable(unsigned index)
{
	return "$\\Mods\\channel\\mod.ini\\pressure" + std::to_string(index);
}

static void check_reply_backpressure(HANDLE h)
{
	const unsigned requests = 512;
	const uint32_t first_id = 2000;
	std::vector<uint8_t> bytes, frame;
	bytes.reserve(128 * 1024 * 1024 + 65536);
	for (unsigned i = 0; i < requests; i++) {
		bool encoded;
		if (i % 2) {
			SetVars set;
			set.vars.push_back({ pressure_variable(i / 2), (float)(i + 1) });
			encoded = EncodeFrame(MessageType::SetVars, first_id + i, set, &frame);
		} else {
			GetVars get;
			encoded = EncodeFrame(MessageType::GetVars, first_id + i, get, &frame);
		}
		if (!encoded) {
			expect("backpressure requests encode", false);
			return;
		}
		bytes.insert(bytes.end(), frame.begin(), frame.end());
		if (i % 4 == 3) {
			// Unknown frames keep reads ready while the render thread queues replies.
			size_t offset = bytes.size();
			bytes.resize(offset + 1024 * 1024);
			uint32_t length = 1024 * 1024 - 4;
			uint16_t type = 0x7ffe;
			memcpy(bytes.data() + offset, &length, 4);
			memcpy(bytes.data() + offset + 4, &type, 2);
		}
	}
	if (!write_all(h, bytes)) {
		expect("backpressure requests are sent", false);
		return;
	}
	std::vector<bool> seen(requests), applied(requests / 2);
	unsigned responses = 0, busy = 0;
	bool valid = true;
	DWORD until = GetTickCount() + 5000;
	while (responses < requests && (int)(until - GetTickCount()) > 0) {
		DWORD available = 0;
		if (!PeekNamedPipe(h, NULL, 0, NULL, &available, NULL))
			break;
		if (available < HEADER_SIZE) {
			Sleep(1);
			continue;
		}
		Received r;
		if (!receive(h, &r))
			break;
		if (unsolicited(r))
			continue;
		if (r.header.request_id < first_id || r.header.request_id >= first_id + requests) {
			valid = false;
			continue;
		}
		unsigned i = r.header.request_id - first_id;
		if (seen[i]) {
			valid = false;
			continue;
		}
		seen[i] = true;
		responses++;
		if (r.header.type == (uint16_t)MessageType::Error) {
			Error error;
			valid &= DecodePayload(r.payload.data(), r.payload.size(), &error) && error.code == "BUSY";
			busy++;
		} else if (i % 2) {
			VarsApplied reply;
			applied[i / 2] = true;
			valid &= r.header.type == (uint16_t)MessageType::VarsApplied
				&& DecodePayload(r.payload.data(), r.payload.size(), &reply) && reply.values.size() == 1
				&& reply.values[0].name == pressure_variable(i / 2) && reply.values[0].exists
				&& reply.values[0].value == (float)(i + 1);
		} else {
			VarsReply reply;
			valid &= r.header.type == (uint16_t)MessageType::VarsReply
				&& DecodePayload(r.payload.data(), r.payload.size(), &reply) && reply.values.empty();
		}
	}
	printf("  backpressure: %u responses, %u BUSY, %u missing\n", responses, busy, requests - responses);
	expect("every backpressure request receives one matching response", responses == requests && valid);

	GetVars get;
	for (unsigned i = 0; i < requests / 2; i++)
		get.names.push_back(pressure_variable(i));
	VarsReply reply;
	bool ok = send(h, MessageType::GetVars, first_id + requests, get)
		&& receive_as(h, MessageType::VarsReply, first_id + requests, &reply)
		&& reply.values.size() == get.names.size();
	expect("requests succeed after the reply queue drains", ok);
	for (unsigned i = 0; ok && i < reply.values.size(); i++)
		ok = reply.values[i].name == get.names[i] && reply.values[i].exists
			&& reply.values[i].value == (applied[i] ? (float)(i * 2 + 2) : 0);
	expect("only acknowledged SetVars requests change variables under backpressure", ok);
}

// The pipe thread answers each Ping with a Pong of this size, written as it
// reads. Once the Pongs waiting in the pipe stop growing short of one per Ping
// sent, the pipe thread is waiting in a write for the client to read.
static bool pipe_thread_held(HANDLE h, unsigned pings)
{
	const DWORD PONG_SIZE = HEADER_SIZE + 8;
	DWORD last = MAXDWORD;
	int stable = 0;

	for (int i = 0; i < 500 && stable < 5; i++) {
		DWORD available = 0;
		if (!PeekNamedPipe(h, NULL, 0, NULL, &available, NULL) || available == pings * PONG_SIZE)
			return false;
		stable = available == last ? stable + 1 : 0;
		last = available;
		Sleep(10);
	}
	return stable >= 5;
}

// Sends Pings without reading until the pipe thread is held writing a Pong.
// The client must read *pings Pongs before it writes again.
static bool hold_pipe_thread(HANDLE h, uint32_t id, unsigned *pings)
{
	bool ok = true, held = false;
	*pings = 0;
	while (ok && !held && *pings < (1u << 20)) {
		std::vector<uint8_t> batch, frame;
		for (unsigned i = 0; ok && i < 64; i++, (*pings)++) {
			Ping ping;
			ping.nonce = *pings;
			ok = EncodeFrame(MessageType::Ping, id, ping, &frame);
			batch.insert(batch.end(), frame.begin(), frame.end());
		}
		ok = ok && write_all(h, batch);
		held = ok && pipe_thread_held(h, *pings);
	}
	return held;
}

// The first configuration reload and a SetVars carried out at the same
// Present, while the pipe thread is held writing Pongs the client has not read
// yet, so that RELOADED and VarsApplied are both queued before it sends either
static void check_reload_order(HANDLE h)
{
	while (!frames_presented)
		Sleep(1);
	expect("config_initialization_delay leaves time for the first Present", first_present_ms < reload_delay_ms);
	while (GetTickCount() - launch_tick < reload_delay_ms + 1000)
		Sleep(10);

	SetVars set;
	set.vars = { { "$\\global\\missing", 1 } };
	bool ok = send(h, MessageType::SetVars, 7, set);
	unsigned pings = 0;
	ok = ok && hold_pipe_thread(h, 8, &pings);
	expect("the pipe thread is held writing Pongs", ok);

	LONG frames = frames_presented;
	InterlockedExchange(&hold_present, 0);
	while (frames_presented == frames)
		Sleep(1);

	int event_at = -1, applied_at = -1;
	Event e;
	VarsApplied applied;
	for (unsigned i = 0; ok && i < pings + 2; i++) {
		Received r;
		ok = receive(h, &r);
		if (ok && r.header.type == (uint16_t)MessageType::Event)
			event_at = DecodePayload(r.payload.data(), r.payload.size(), &e) && e.kind == EVENT_RELOADED ? i : -1;
		else if (ok && r.header.type == (uint16_t)MessageType::VarsApplied && r.header.request_id == 7)
			applied_at = DecodePayload(r.payload.data(), r.payload.size(), &applied) ? i : -1;
	}
	expect("the reload ran at the Present that carried out the SetVars",
		ok && event_at >= 0 && applied_at >= 0 && e.frame == applied.frame);
	expect("RELOADED leaves before the VarsApplied of the same Present", ok && event_at >= 0 && applied_at > event_at);
}

static LRESULT CALLBACK harness_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (mouse_test && msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) {
		if (msg == WM_RBUTTONDOWN)
			SetCapture(hwnd);
		else if (msg == WM_RBUTTONUP)
			ReleaseCapture();
		return GAME_MOUSE | LOWORD(wp);
	}
	if (msg == WM_IME_CHAR) {
		InterlockedIncrement(&game_ime_chars);
		return 0;
	}
	if (msg == WM_MOUSEMOVE)
		InterlockedIncrement(&game_mouse_moves);
	else if (msg == WM_KEYDOWN || msg == WM_CHAR)
		InterlockedIncrement(&game_keys);
	else if (msg == WM_KEYUP)
		InterlockedIncrement(&game_key_ups);
	else if (msg == WM_LBUTTONUP)
		InterlockedIncrement(&game_button_ups);
	else if (msg == WM_APP) {
		// Posted key messages leave the key state as it is: the checks set it
		// on the window's thread, in order with those messages
		BYTE state[256];
		GetKeyboardState(state);
		state[wp & 0xff] = lp ? 0x80 : 0;
		SetKeyboardState(state);
		return 0;
	} else if (msg == WM_APP + 1) {
		// Registers the mouse and keyboard as a game that reads only raw
		// input does, or removes them
		RAWINPUTDEVICE devices[2] = {
			{ 0x01, 0x02, (DWORD)(wp ? RIDEV_NOLEGACY | RIDEV_CAPTUREMOUSE : RIDEV_REMOVE), wp ? hwnd : NULL },
			{ 0x01, 0x06, (DWORD)(wp ? RIDEV_NOLEGACY | RIDEV_NOHOTKEYS : RIDEV_REMOVE), wp ? hwnd : NULL },
		};
		return RegisterRawInputDevices(devices, 2, sizeof(RAWINPUTDEVICE));
	} else if (msg == WM_APP + 2) {
		// The registered flags of the mouse (low word) and keyboard (high word)
		RAWINPUTDEVICE devices[8];
		UINT count = ARRAYSIZE(devices);
		UINT got = GetRegisteredRawInputDevices(devices, &count, sizeof(RAWINPUTDEVICE));
		LRESULT flags = 0;
		for (UINT i = 0; got != (UINT)-1 && i < got; i++) {
			if (devices[i].usUsagePage == 0x01 && devices[i].usUsage == 0x02)
				flags |= devices[i].dwFlags & 0xffff;
			else if (devices[i].usUsagePage == 0x01 && devices[i].usUsage == 0x06)
				flags |= (devices[i].dwFlags & 0xffff) << 16;
		}
		return flags;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

static void wait_presents(LONG n)
{
	LONG until = frames_presented + n;
	while (frames_presented < until)
		Sleep(1);
}

static uint32_t read_pixel(int x, int y)
{
	readback_x = x;
	readback_y = y;
	InterlockedExchange(&readback_pending, 1);
	while (readback_pending)
		Sleep(1);
	return readback_pixel;
}

static bool near_rgb(uint32_t pixel, int r, int g, int b)
{
	int got[3] = { (int)(pixel & 0xff), (int)((pixel >> 8) & 0xff), (int)((pixel >> 16) & 0xff) };
	int want[3] = { r, g, b };
	for (int i = 0; i < 3; i++) {
		if (abs(got[i] - want[i]) > 3) {
			printf("  pixel %d,%d,%d, expected %d,%d,%d\n", got[0], got[1], got[2], r, g, b);
			return false;
		}
	}
	return true;
}

static bool wait_count(volatile LONG *count, LONG above)
{
	for (int i = 0; i < 2000 && *count <= above; i++)
		Sleep(1);
	return *count > above;
}

static bool receive_input(HANDLE h, OverlayInput *input)
{
	Received r;
	do {
		if (!receive(h, &r))
			return false;
	} while (r.header.type != (uint16_t)MessageType::OverlayInput && unsolicited(r));
	return r.header.type == (uint16_t)MessageType::OverlayInput && r.header.request_id == 0
		&& DecodePayload(r.payload.data(), r.payload.size(), input);
}

static bool capture(HANDLE h, bool on, uint32_t id)
{
	OverlayCapture request;
	request.capture = on;
	request.cursor = CURSOR_HAND;
	OverlayCaptured reply;
	return send(h, MessageType::OverlayCapture, id, request) && receive_as(h, MessageType::OverlayCaptured, id, &reply);
}

// Reads the Pongs of hold_pipe_thread() and the input queued meanwhile, then
// ends the capture with request off_id and returns once it is answered
static bool read_backlog(HANDLE h, uint32_t ping_id, unsigned pings, uint32_t off_id, std::vector<OverlayInput> *in)
{
	unsigned pongs = 0;
	for (;;) {
		Received r;
		OverlayInput input;
		if (!receive(h, &r))
			return false;
		if (r.header.type == (uint16_t)MessageType::Pong && r.header.request_id == ping_id && ++pongs == pings) {
			OverlayCapture off;
			if (!send(h, MessageType::OverlayCapture, off_id, off))
				return false;
		} else if (r.header.type == (uint16_t)MessageType::OverlayInput) {
			if (!DecodePayload(r.payload.data(), r.payload.size(), &input))
				return false;
			in->push_back(input);
		} else if (r.header.type == (uint16_t)MessageType::OverlayCaptured && r.header.request_id == off_id) {
			return true;
		}
	}
}

// More input than the server queues while the client does not read: moves
// give way, and the release and the end of the capture still arrive. When
// only releases are left, the capture ends.
static void check_input_backlog(HANDLE h)
{
	const int MOVES = 3000;
	unsigned pings = 0;
	bool ok = capture(h, true, 330) && hold_pipe_thread(h, 331, &pings);
	expect("the pipe thread is held before a capture's input", ok);
	LONG moves = game_mouse_moves;
	PostMessageW(harness_window, WM_KEYDOWN, 'A', 0x001e0001);
	for (int i = 0; i < MOVES; i++)
		PostMessageW(harness_window, WM_MOUSEMOVE, 0, MAKELPARAM(i % 300, i / 300));
	PostMessageW(harness_window, WM_KEYUP, 'A', 0xc01e0001);
	PostMessageW(harness_window, WM_KILLFOCUS, 0, 0);
	// The window handled all of the above once a move reaches the game
	PostMessageW(harness_window, WM_MOUSEMOVE, 0, MAKELPARAM(1, 1));
	ok = ok && wait_count(&game_mouse_moves, moves);

	std::vector<OverlayInput> in;
	ok = ok && read_backlog(h, 331, pings, 332, &in);
	size_t n = in.size();
	int last = MOVES - 1;
	expect("a full input queue keeps the press, release and end of the capture",
		ok && n >= 4 && in[0].kind == INPUT_KEY && in[0].down && in[n - 2].kind == INPUT_KEY && in[n - 2].vk == 'A'
		&& !in[n - 2].down && in[n - 1].kind == INPUT_CAPTURE_ENDED);
	// 1024 and capture ended
	expect("a full input queue drops older moves and keeps the last position", ok && n >= 4 && n <= 1025
		&& in[n - 3].kind == INPUT_MOVE && in[n - 3].x == last % 300 && in[n - 3].y == last / 300);

	// Releases alone fill the queue, and the window keeps the focus
	const int PAIRS = 1100;
	OverlayInput z;
	ok = capture(h, true, 340);
	PostMessageW(harness_window, WM_KEYDOWN, 'Z', 0x002c0001);
	ok = ok && receive_input(h, &z) && z.kind == INPUT_KEY && z.vk == 'Z' && z.down && hold_pipe_thread(h, 341, &pings);
	expect("the pipe thread is held while the desktop holds a key", ok);
	moves = game_mouse_moves;
	for (int i = 0; i < PAIRS; i++) {
		PostMessageW(harness_window, WM_KEYDOWN, 'A', 0x001e0001);
		PostMessageW(harness_window, WM_KEYUP, 'A', 0xc01e0001);
	}
	PostMessageW(harness_window, WM_KEYUP, 'Z', 0xc02c0001);
	// The render loop handles the posted messages before its next Present,
	// which ends the capture
	wait_presents(3);
	PostMessageW(harness_window, WM_MOUSEMOVE, 0, MAKELPARAM(1, 1));
	expect("a release lost to a full queue ends the capture", ok && wait_count(&game_mouse_moves, moves));
	in.clear();
	ok = ok && read_backlog(h, 341, pings, 342, &in);
	n = in.size();
	expect("the client is told the capture ended after the lost release, with no input after it",
		ok && n && in[n - 1].kind == INPUT_CAPTURE_ENDED
		&& std::count_if(in.begin(), in.end(), [](const OverlayInput &i) { return i.kind == INPUT_CAPTURE_ENDED; }) == 1);
}

static void check_overlay(HANDLE *connection)
{
	const UINT W = 128, H = 96;
	// The clear color of the render loop and the overlay's pixels as UNORM
	const int CLEAR[3] = { 26, 51, 77 };
	const uint32_t RED = 0xff0000ff, HALF_WHITE = 0x80808080, WHITE = 0xffffffff;
	HANDLE h = *connection;

	// The desktop's side, on a device of its own
	wchar_t path[MAX_PATH];
	GetSystemDirectoryW(path, MAX_PATH);
	wcscat_s(path, L"\\d3d11.dll");
	PFN_D3D11_CREATE_DEVICE create_device = (PFN_D3D11_CREATE_DEVICE)GetProcAddress(LoadLibraryW(path),
		"D3D11CreateDevice");
	ID3D11Device *dev = NULL;
	ID3D11DeviceContext *ctx = NULL;
	if (!create_device || FAILED(create_device(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &dev,
			NULL, &ctx))) {
		expect("a second WARP device for the desktop side", false);
		return;
	}
	std::vector<uint32_t> pixels(W * H);
	for (UINT i = 0; i < W * H; i++)
		pixels[i] = i % W < W / 2 ? RED : HALF_WHITE;
	D3D11_TEXTURE2D_DESC desc = { W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
		D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX };
	D3D11_SUBRESOURCE_DATA data = { pixels.data(), W * 4, 0 };
	ID3D11Texture2D *shared;
	IDXGIResource *resource;
	IDXGIKeyedMutex *mutex;
	ID3D11RenderTargetView *rtv;
	HANDLE handle;
	CHECK(dev->CreateTexture2D(&desc, &data, &shared));
	CHECK(shared->QueryInterface(__uuidof(IDXGIResource), (void**)&resource));
	CHECK(resource->GetSharedHandle(&handle));
	CHECK(shared->QueryInterface(__uuidof(IDXGIKeyedMutex), (void**)&mutex));
	CHECK(dev->CreateRenderTargetView(shared, NULL, &rtv));

	OverlaySetTexture set;
	set.kind = OVERLAY_KMT;
	set.handle = (uint32_t)(uintptr_t)handle;
	set.width = W;
	set.height = H;
	OverlayTextureSet set_reply;
	bool ok = send(h, MessageType::OverlaySetTexture, 300, set)
		&& receive_as(h, MessageType::OverlayTextureSet, 300, &set_reply);
	expect("OverlaySetTexture opens a shared texture of the game's adapter", ok);
	OverlayFrame frame;
	frame.seq = 1;
	send(h, MessageType::OverlayFrame, 301, frame);
	wait_presents(3);
	expect("the overlay is drawn over the presented frame", near_rgb(read_pixel(40, 80), 255, 0, 0));
	int blended[3];
	for (int i = 0; i < 3; i++)
		blended[i] = 128 + (CLEAR[i] * 127 + 127) / 255;
	expect("the overlay blends with premultiplied alpha",
		near_rgb(read_pixel(100, 80), blended[0], blended[1], blended[2]));
	expect("outside the overlay the frame is unchanged", near_rgb(read_pixel(200, 150), CLEAR[0], CLEAR[1], CLEAR[2]));

	const float green[4] = { 0, 1, 0, 1 }, blue[4] = { 0, 0, 1, 1 };
	mutex->AcquireSync(0, INFINITE);
	ctx->ClearRenderTargetView(rtv, green);
	ctx->Flush();
	mutex->ReleaseSync(0);
	frame.seq = 2;
	send(h, MessageType::OverlayFrame, 302, frame);
	wait_presents(3);
	expect("OverlayFrame brings a new picture", near_rgb(read_pixel(40, 80), 0, 255, 0));

	mutex->AcquireSync(0, INFINITE);
	ctx->ClearRenderTargetView(rtv, blue);
	ctx->Flush();
	frame.seq = 3;
	send(h, MessageType::OverlayFrame, 303, frame);
	wait_presents(3);
	expect("while the desktop holds the key, the game presents the previous picture",
		near_rgb(read_pixel(40, 80), 0, 255, 0));
	mutex->ReleaseSync(0);
	wait_presents(3);
	expect("the held frame is copied once the key is free", near_rgb(read_pixel(40, 80), 0, 0, 255));

	InterlockedExchange(&present_predicated, 1);
	wait_presents(3);
	expect("the overlay is drawn under a predicate the game left set", near_rgb(read_pixel(40, 80), 0, 0, 255));
	InterlockedExchange(&present_predicated, 0);

	// Input capture. W goes down to the game before the capture and the
	// game's cursor is hidden.
	LONG keys = game_keys;
	PostMessageW(harness_window, WM_KEYDOWN, 'W', 0x00110001);
	InterlockedExchange(&hide_window_cursor, 1);
	expect("a key reaches the game before the capture", wait_count(&game_keys, keys));
	wait_presents(2);
	LONG moves = game_mouse_moves, ups = game_key_ups;
	keys = game_keys;
	expect("OverlayCapture is answered", capture(h, true, 304));
	PostMessageW(harness_window, WM_MOUSEMOVE, 0, MAKELPARAM(5, 6));
	PostMessageW(harness_window, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(7, 8));
	PostMessageW(harness_window, WM_KEYDOWN, 'A', 0x001e0001);
	PostMessageW(harness_window, WM_CHAR, 0xd83d, 0x001e0001);
	PostMessageW(harness_window, WM_CHAR, 0xde00, 0x001e0001);
	OverlayInput in[4];
	ok = true;
	for (int i = 0; ok && i < 4; i++)
		ok = receive_input(h, &in[i]);
	expect("captured mouse input is forwarded", ok && in[0].kind == INPUT_MOVE && in[0].x == 5 && in[0].y == 6
		&& in[1].kind == INPUT_BUTTON && in[1].button == BUTTON_LEFT && in[1].down && in[1].x == 7 && in[1].y == 8);
	expect("captured keys and characters are forwarded", ok && in[2].kind == INPUT_KEY && in[2].vk == 'A'
		&& in[2].scan == 0x1e && in[2].down && in[3].kind == INPUT_CHAR && in[3].rune == 0x1f600);
	expect("captured input does not reach the game", game_mouse_moves == moves && game_keys == keys);

	LONG ime_chars = game_ime_chars;
	SendMessageW(harness_window, WM_IME_CHAR, 0xd55c, 1);
	OverlayInput ime;
	ok = ime_chars == game_ime_chars && receive_input(h, &ime);
	expect("a committed IME character reaches the overlay as Unicode",
		ok && ime.kind == INPUT_CHAR && ime.rune == 0xd55c);

	PostMessageW(harness_window, WM_KEYDOWN, 'W', 0x40110001);
	PostMessageW(harness_window, WM_KEYUP, 'W', 0xc0110001);
	// After the character TranslateMessage queued for the repeat
	wait_count(&game_key_ups, ups);
	PostMessageW(harness_window, WM_KEYUP, 'A', 0xc01e0001);
	OverlayInput up;
	ok = receive_input(h, &up);
	expect("a key held since before the capture is released to the game, and its repeat and character reach neither side",
		ok && up.kind == INPUT_KEY && up.vk == 'A' && !up.down && game_key_ups == ups + 1 && game_keys == keys);

	// Left and right Ctrl share VK_CONTROL, and each release belongs to its own press
	PostMessageW(harness_window, WM_KEYDOWN, VK_CONTROL, 0x001d0001);
	PostMessageW(harness_window, WM_KEYDOWN, VK_CONTROL, 0x011d0001);
	PostMessageW(harness_window, WM_KEYUP, VK_CONTROL, 0xc01d0001);
	PostMessageW(harness_window, WM_KEYUP, VK_CONTROL, 0xc11d0001);
	PostMessageW(harness_window, WM_MOUSEMOVE, 0, MAKELPARAM(3, 4));
	OverlayInput ctrl[5];
	ok = true;
	for (int i = 0; ok && i < 5; i++)
		ok = receive_input(h, &ctrl[i]);
	expect("the releases of left and right Ctrl pressed during the capture go to the desktop",
		ok && ctrl[0].kind == INPUT_KEY && ctrl[0].down && ctrl[0].scan == 0x1d
		&& ctrl[1].kind == INPUT_KEY && ctrl[1].down && ctrl[1].scan == 0xe01d
		&& ctrl[2].kind == INPUT_KEY && !ctrl[2].down && ctrl[2].scan == 0x1d
		&& ctrl[3].kind == INPUT_KEY && !ctrl[3].down && ctrl[3].scan == 0xe01d
		&& ctrl[4].kind == INPUT_MOVE && game_key_ups == ups + 1);

	// Both Shift keys are held and Windows sends no release for the left one
	// released first
	PostMessageW(harness_window, WM_APP, VK_LSHIFT, 1);
	PostMessageW(harness_window, WM_KEYDOWN, VK_SHIFT, 0x002a0001);
	PostMessageW(harness_window, WM_APP, VK_RSHIFT, 1);
	PostMessageW(harness_window, WM_KEYDOWN, VK_SHIFT, 0x00360001);
	PostMessageW(harness_window, WM_APP, VK_LSHIFT, 0);
	PostMessageW(harness_window, WM_APP, VK_RSHIFT, 0);
	PostMessageW(harness_window, WM_KEYUP, VK_SHIFT, 0xc0360001);
	PostMessageW(harness_window, WM_MOUSEMOVE, 0, MAKELPARAM(3, 4));
	OverlayInput shift[5];
	ok = true;
	for (int i = 0; ok && i < 5; i++)
		ok = receive_input(h, &shift[i]);
	expect("a Shift release Windows did not send goes to the desktop with the other Shift's release",
		ok && shift[0].kind == INPUT_KEY && shift[0].down && shift[0].scan == 0x2a
		&& shift[1].kind == INPUT_KEY && shift[1].down && shift[1].scan == 0x36
		&& shift[2].kind == INPUT_KEY && !shift[2].down && shift[2].scan == 0x2a
		&& shift[3].kind == INPUT_KEY && !shift[3].down && shift[3].scan == 0x36
		&& shift[4].kind == INPUT_MOVE && game_key_ups == ups + 1);
	wait_presents(2);
	expect("the capture sets its cursor", window_cursor == LoadCursor(NULL, IDC_HAND));

	PostMessageW(harness_window, WM_KILLFOCUS, 0, 0);
	OverlayInput ended;
	expect("losing focus ends the capture", receive_input(h, &ended) && ended.kind == INPUT_CAPTURE_ENDED);
	wait_presents(2);
	expect("the end of the capture restores the game's hidden cursor", window_cursor == NULL);
	PostMessageW(harness_window, WM_MOUSEMOVE, 0, MAKELPARAM(1, 1));
	expect("after the capture ended, input reaches the game", wait_count(&game_mouse_moves, moves));

	// A game that reads only raw input: the capture registers the mouse and
	// keyboard without RIDEV_NOLEGACY, keeping the keyboard's RIDEV_NOHOTKEYS,
	// and puts the game's registration back when it ends
	const LRESULT raw_game = (RIDEV_NOLEGACY | RIDEV_CAPTUREMOUSE) | (LRESULT)(RIDEV_NOLEGACY | RIDEV_NOHOTKEYS) << 16;
	ok = SendMessageW(harness_window, WM_APP + 1, 1, 0) && SendMessageW(harness_window, WM_APP + 2, 0, 0) == raw_game;
	expect("the game registers raw input with RIDEV_NOLEGACY", ok);
	ok = ok && capture(h, true, 312);
	LRESULT during = SendMessageW(harness_window, WM_APP + 2, 0, 0);
	expect("a capture receives the legacy messages of a game that reads only raw input",
		ok && during == (LRESULT)RIDEV_NOHOTKEYS << 16);
	ok = ok && capture(h, false, 313);
	LRESULT after = SendMessageW(harness_window, WM_APP + 2, 0, 0);
	expect("the end of the capture restores the game's raw input registration", ok && after == raw_game);
	SendMessageW(harness_window, WM_APP + 1, 0, 0);

	// The desktop ends the capture on a press it received
	ok = capture(h, true, 320);
	PostMessageW(harness_window, WM_KEYDOWN, VK_ESCAPE, 0x00010001);
	PostMessageW(harness_window, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(9, 9));
	PostMessageW(harness_window, WM_KEYDOWN, 'C', 0x002e0001);
	PostMessageW(harness_window, WM_KEYDOWN, 'D', 0x00200001);
	OverlayInput pressed[4];
	ok = ok && receive_input(h, &pressed[0]) && receive_input(h, &pressed[1]) && receive_input(h, &pressed[2])
		&& receive_input(h, &pressed[3]) && capture(h, false, 321);
	wait_presents(3);
	ups = game_key_ups;
	keys = game_keys;
	LONG button_ups = game_button_ups;
	moves = game_mouse_moves;
	InterlockedExchange(&translate_presses, 1);
	PostMessageW(harness_window, WM_KEYUP, VK_ESCAPE, 0xc0010001);
	PostMessageW(harness_window, WM_LBUTTONUP, 0, MAKELPARAM(9, 9));
	// The character of the repeat is queued behind the game's next press of
	// C, whose own character follows
	PostMessageW(harness_window, WM_KEYDOWN, 'C', 0x402e0001);
	PostMessageW(harness_window, WM_KEYUP, 'C', 0xc02e0001);
	PostMessageW(harness_window, WM_KEYDOWN, 'C', 0x002e0001);
	PostMessageW(harness_window, WM_KEYUP, 'C', 0xc02e0001);
	// D's release never arrived: the next press and its character are the game's
	PostMessageW(harness_window, WM_KEYDOWN, 'D', 0x00200001);
	PostMessageW(harness_window, WM_KEYUP, 'D', 0xc0200001);
	PostMessageW(harness_window, WM_MOUSEMOVE, 0, MAKELPARAM(1, 1));
	ok = ok && wait_count(&game_mouse_moves, moves);
	PostMessageW(harness_window, WM_MOUSEMOVE, 0, MAKELPARAM(2, 2));
	ok = ok && wait_count(&game_mouse_moves, moves + 1);
	InterlockedExchange(&translate_presses, 0);
	expect("after the capture ended, the releases, repeats and characters of presses the desktop received do not reach the game",
		ok && game_key_ups == ups + 2 && game_button_ups == button_ups && game_keys == keys + 4);

	// Both Shift keys go down during the capture, and after it the left one's
	// release is not sent
	ok = capture(h, true, 305);
	PostMessageW(harness_window, WM_APP, VK_LSHIFT, 1);
	PostMessageW(harness_window, WM_KEYDOWN, VK_SHIFT, 0x002a0001);
	PostMessageW(harness_window, WM_APP, VK_RSHIFT, 1);
	PostMessageW(harness_window, WM_KEYDOWN, VK_SHIFT, 0x00360001);
	ok = ok && receive_input(h, &shift[0]) && receive_input(h, &shift[1]) && capture(h, false, 306);
	PostMessageW(harness_window, WM_APP, VK_LSHIFT, 0);
	PostMessageW(harness_window, WM_APP, VK_RSHIFT, 0);
	PostMessageW(harness_window, WM_KEYUP, VK_SHIFT, 0xc0360001);
	keys = game_keys;
	PostMessageW(harness_window, WM_KEYDOWN, 'B', 0x00300001);
	expect("OverlayCapture 0 gives input back to the game", ok && wait_count(&game_keys, keys));
	wait_presents(3);
	expect("the window procedure is restored after the capture",
		GetWindowLongPtrW(harness_window, GWLP_WNDPROC) == (LONG_PTR)harness_proc);
	check_input_backlog(h);

	// The shared memory section
	wchar_t name[64];
	_snwprintf_s(name, _TRUNCATE, L"Local\\nahida-overlay-test-%lu", GetCurrentProcessId());
	HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
		OVERLAY_SECTION_HEADER + W * 4 * H, name);
	uint8_t *view = mapping ? (uint8_t*)MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 0) : NULL;
	if (!view) {
		expect("a shared memory section for the overlay", false);
	} else {
		uint32_t header[3] = { W, H, W * 4 };
		memcpy(view + 8, header, sizeof(header));
		for (UINT i = 0; i < W * H; i++)
			memcpy(view + OVERLAY_SECTION_HEADER + i * 4, &WHITE, 4);
		*(volatile uint64_t*)view = 1;
		set.kind = OVERLAY_SECTION;
		set.handle = 0;
		char narrow[64];
		WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow, sizeof(narrow), NULL, NULL);
		set.section = narrow;
		ok = send(h, MessageType::OverlaySetTexture, 307, set)
			&& receive_as(h, MessageType::OverlayTextureSet, 307, &set_reply);
		wait_presents(3);
		expect("a shared memory section is drawn", ok && near_rgb(read_pixel(40, 80), 255, 255, 255));
	}

	set.kind = OVERLAY_KMT;
	set.handle = 0x1234;
	set.section.clear();
	Error error;
	ok = send(h, MessageType::OverlaySetTexture, 308, set) && receive_as(h, MessageType::Error, 308, &error);
	expect("a handle that does not open is refused", ok && error.code == "OVERLAY_OPEN_FAILED");
	wait_presents(3);
	expect("a refused OverlaySetTexture leaves no overlay", near_rgb(read_pixel(40, 80), CLEAR[0], CLEAR[1], CLEAR[2]));

	// A reconnect drops the overlay and the capture
	set.kind = OVERLAY_KMT;
	set.handle = (uint32_t)(uintptr_t)handle;
	frame.seq = 4;
	ok = send(h, MessageType::OverlaySetTexture, 309, set)
		&& receive_as(h, MessageType::OverlayTextureSet, 309, &set_reply)
		&& send(h, MessageType::OverlayFrame, 310, frame) && capture(h, true, 311);
	expect("the overlay is set again before the reconnect", ok);
	CloseHandle(h);
	DWORD open_error;
	for (int retry = 0; retry < 500; retry++) {
		h = open_pipe(&open_error);
		if (h != INVALID_HANDLE_VALUE)
			break;
		Sleep(1);
	}
	*connection = h;
	Hello hello;
	hello.client = "overlay harness";
	hello.min_version = hello.max_version = 1;
	HelloReply info;
	Received r;
	OverlaySurface surface;
	ok = h != INVALID_HANDLE_VALUE && send(h, MessageType::Hello, 1, hello)
		&& receive_as(h, MessageType::HelloReply, 1, &info) && receive(h, &r);
	expect("OverlaySurface follows HelloReply", ok && r.header.type == (uint16_t)MessageType::OverlaySurface
		&& r.header.request_id == 0 && DecodePayload(r.payload.data(), r.payload.size(), &surface)
		&& surface.hwnd == (uint32_t)(uintptr_t)harness_window && surface.width == WIDTH && surface.height == HEIGHT
		&& surface.dpi > 0);
	moves = game_mouse_moves;
	wait_presents(3);
	PostMessageW(harness_window, WM_MOUSEMOVE, 0, MAKELPARAM(2, 2));
	expect("a reconnect ends the capture", wait_count(&game_mouse_moves, moves));
	expect("a reconnect drops the overlay", near_rgb(read_pixel(40, 80), CLEAR[0], CLEAR[1], CLEAR[2]));
	expect("a reconnect restores the window procedure",
		GetWindowLongPtrW(harness_window, GWLP_WNDPROC) == (LONG_PTR)harness_proc);

	if (view)
		UnmapViewOfFile(view);
	if (mapping)
		CloseHandle(mapping);
	rtv->Release();
	mutex->Release();
	resource->Release();
	shared->Release();
	ctx->Release();
	dev->Release();
}

static int srgb_encode(double linear)
{
	double s = linear <= 0.0031308 ? linear * 12.92 : 1.055 * pow(linear, 1 / 2.4) - 0.055;
	return (int)(s * 255 + 0.5);
}

// With a _SRGB back buffer the render target encodes what is drawn, so the
// overlay's pixels, which are sRGB already, must be decoded to come out
// unchanged, and blended in linear light with the alpha taken off first.
static void check_overlay_srgb(HANDLE h)
{
	const UINT W = 128, H = 96;
	const uint32_t GRAY = 0xff404040, HALF_WHITE = 0x80808080;
	// The render loop's clear color, linear on a _SRGB render target
	const double CLEAR[3] = { 0.1, 0.2, 0.3 };
	wchar_t path[MAX_PATH];
	GetSystemDirectoryW(path, MAX_PATH);
	wcscat_s(path, L"\\d3d11.dll");
	PFN_D3D11_CREATE_DEVICE create_device = (PFN_D3D11_CREATE_DEVICE)GetProcAddress(LoadLibraryW(path),
		"D3D11CreateDevice");
	ID3D11Device *dev = NULL;
	if (!create_device || FAILED(create_device(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &dev,
			NULL, NULL))) {
		expect("a second WARP device for the desktop side", false);
		return;
	}
	std::vector<uint32_t> pixels(W * H);
	for (UINT i = 0; i < W * H; i++)
		pixels[i] = i % W < W / 2 ? GRAY : HALF_WHITE;
	D3D11_TEXTURE2D_DESC desc = { W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT,
		D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX };
	D3D11_SUBRESOURCE_DATA data = { pixels.data(), W * 4, 0 };
	ID3D11Texture2D *shared;
	IDXGIResource *resource;
	HANDLE handle;
	CHECK(dev->CreateTexture2D(&desc, &data, &shared));
	CHECK(shared->QueryInterface(__uuidof(IDXGIResource), (void**)&resource));
	CHECK(resource->GetSharedHandle(&handle));

	OverlaySetTexture set;
	set.kind = OVERLAY_KMT;
	set.handle = (uint32_t)(uintptr_t)handle;
	set.width = W;
	set.height = H;
	OverlayTextureSet set_reply;
	OverlayFrame frame;
	frame.seq = 1;
	bool ok = send(h, MessageType::OverlaySetTexture, 400, set)
		&& receive_as(h, MessageType::OverlayTextureSet, 400, &set_reply)
		&& send(h, MessageType::OverlayFrame, 401, frame);
	wait_presents(3);
	expect("on a _SRGB back buffer the overlay keeps its colors", ok && near_rgb(read_pixel(40, 80), 64, 64, 64));
	int blended[3];
	for (int i = 0; i < 3; i++)
		blended[i] = srgb_encode(128 / 255.0 + CLEAR[i] * 127 / 255.0);
	expect("on a _SRGB back buffer premultiplied pixels blend in linear light",
		near_rgb(read_pixel(100, 80), blended[0], blended[1], blended[2]));
	expect("the game's geometry shader is bound again after the overlay", present_gs && !present_gs_lost);

	resource->Release();
	shared->Release();
	dev->Release();
}

static bool check_overlay_backlog(HANDLE h)
{
	const uint32_t first = 2000, last = first + 40;
	InterlockedExchange(&present_held, 0);
	InterlockedExchange(&hold_present, 1);
	bool ok = wait_count(&present_held, 0);

	OverlaySetTexture texture;
	texture.kind = OVERLAY_KMT; // Deliberately invalid. Only the last request should be processed.
	OverlayCapture capturing;
	capturing.capture = true;
	for (uint32_t id = first; ok && id < last; id += 2) {
		ok = send(h, MessageType::OverlaySetTexture, id, texture)
			&& send(h, MessageType::OverlayCapture, id + 1, capturing);
	}
	GetVars get;
	get.names = { TEST_VARIABLE };
	texture.kind = OVERLAY_NONE;
	capturing.capture = false;
	Ping ping;
	Pong pong;
	ok = ok && send(h, MessageType::OverlaySetTexture, last, texture)
		&& send(h, MessageType::OverlayCapture, last + 1, capturing)
		&& send(h, MessageType::GetVars, last + 2, get)
		&& send(h, MessageType::Ping, last + 3, ping);
	for (uint32_t id = first; ok && id < last; id++)
		ok = error_reply(h, id, "SUPERSEDED");
	ok = ok && receive_as(h, MessageType::Pong, last + 3, &pong);
	InterlockedExchange(&hold_present, 0);
	expect("overlay requests replace pending state while Present is stopped", ok);
	if (!ok)
		return false;

	OverlayTextureSet set;
	OverlayCaptured captured;
	VarsReply vars;
	ok = receive_as(h, MessageType::OverlayTextureSet, last, &set)
		&& receive_as(h, MessageType::OverlayCaptured, last + 1, &captured)
		&& receive_as(h, MessageType::VarsReply, last + 2, &vars)
		&& vars.values.size() == 1 && vars.values[0].exists;
	expect("latest overlay state and GetVars succeed at the next Present", ok);
	return ok;
}

static bool check_shader_analysis(HANDLE h)
{
	ShaderAnalysisState state;
	if (!send(h, MessageType::ShaderAnalysis, 99, ShaderAnalysis{}) ||
		!receive_as(h, MessageType::ShaderAnalysisState, 99, &state) || state.active || state.scan != SCAN_NOT_STARTED)
		return false;
	ShaderAnalysis begin{1, 42};
	if (!send(h, MessageType::ShaderAnalysis, 100, begin) || !receive_as(h, MessageType::ShaderAnalysisState, 100, &state) || !state.active)
		return false;
	for (unsigned i = 0; state.scan == SCAN_COLLECTING && i < 500; ++i) {
		Sleep(10);
		ShaderAnalysis query{0, 42};
		if (!send(h, MessageType::ShaderAnalysis, 101, query) || !receive_as(h, MessageType::ShaderAnalysisState, 101, &state))
			return false;
	}
	if (state.scan != SCAN_COMPLETE || !state.ready || state.missing)
		return false;
	ShaderQuery inspect;
	inspect.hash = shader_hash;
	inspect.stage = "ps";
	inspect.limit = 1;
	inspect.inspect = true;
	ShaderPage page;
	if (!send(h, MessageType::ShaderQuery, 102, inspect) || !receive_as(h, MessageType::ShaderPage, 102, &page) ||
		page.rows.size() != 1 || page.rows[0].status != "ready" || !page.artifact)
		return false;
	const uint64_t original = page.rows[0].id;
	ShaderArtifact read{page.artifact, page.size}, record;
	if (!send(h, MessageType::ShaderArtifact, 103, read) || !receive_as(h, MessageType::ShaderArtifact, 103, &record) ||
		record.data.size() != page.size)
		return false;
	auto captured = nlohmann::json::parse(record.data);
	captured["id"] = original + 100;
	const auto text = captured.dump();
	const uint32_t size = uint32_t(text.size());
	ShaderArtifact upload{77, size + 4}, ack;
	upload.data.resize(4);
	memcpy(upload.data.data(), &size, 4);
	if (!send(h, MessageType::ShaderArtifact, 104, upload) || !receive_as(h, MessageType::ShaderArtifact, 104, &ack) || ack.offset != 4)
		return false;
	upload.offset = 4;
	upload.data.assign(text.begin(), text.end());
	if (!send(h, MessageType::ShaderArtifact, 105, upload) || !receive_as(h, MessageType::ShaderArtifact, 105, &ack))
		return false;
	ShaderCompare compare{77, 1ull << 63, original, "t1 t0"};
	if (!send(h, MessageType::ShaderCompare, 106, compare) || !receive_as(h, MessageType::ShaderPage, 106, &page) ||
		page.rows.size() != 2 || !page.rows.back().strict || page.rows.back().operation_overlap != 1000)
		return false;
	expect("a missing texture does not hide another requested slot",
		page.mappings.size() == 2 && page.mappings[0].logical == 1 && page.mappings[0].physical == UINT32_MAX &&
		page.mappings[1].logical == 0 && page.mappings[1].physical == 0);
	upload.offset = 0;
	upload.data.insert(upload.data.begin(), 4, 0);
	memcpy(upload.data.data(), &size, 4);
	ShaderRule verify;
	verify.include = {compare.reference};
	verify.upload = upload.id;
	verify.validate = true;
	verify.limit = 10;
	if (!send(h, MessageType::ShaderArtifact, 112, upload) || !receive_as(h, MessageType::ShaderArtifact, 112, &ack) ||
		!send(h, MessageType::ShaderRule, 113, verify) || !receive_as(h, MessageType::ShaderPage, 113, &page))
		return false;
	expect("record IDs are local to each capture", page.expected == 1);
	verify.scope = verify.include;
	verify.generation = state.generation + 1;
	expect("capture-only validation is independent of runtime generation",
		send(h, MessageType::ShaderArtifact, 114, upload) && receive_as(h, MessageType::ShaderArtifact, 114, &ack) &&
		send(h, MessageType::ShaderRule, 115, verify) && receive_as(h, MessageType::ShaderPage, 115, &page) &&
		page.expected == 1 && !page.incomplete);
	// Without traced outputs, the two formats have no cross-API comparison key.
	upload.data.clear();
	captured["features"].erase("semantics");
	for (int format : {0, 1}) {
		captured["features"]["format"] = format;
		const auto bytes = captured.dump();
		const uint32_t count = uint32_t(bytes.size());
		const size_t start = upload.data.size();
		upload.data.resize(start + 4);
		memcpy(upload.data.data() + start, &count, 4);
		upload.data.append_range(bytes);
	}
	upload.size = uint32_t(upload.data.size());
	verify.generation = 0;
	verify.scope = {compare.reference + 1};
	expect("cross-format validation reports insufficient evidence",
		send(h, MessageType::ShaderArtifact, 118, upload) && receive_as(h, MessageType::ShaderArtifact, 118, &ack) &&
		send(h, MessageType::ShaderRule, 119, verify) && receive_as(h, MessageType::ShaderPage, 119, &page) &&
		page.total == 0 && page.incomplete && page.inconclusive == 1);
	ShaderQuery search;
	search.upload = upload.id;
	search.reference = compare.reference;
	search.scope = verify.scope;
	search.limit = 1;
	expect("search distinguishes unavailable comparisons from rejections",
		send(h, MessageType::ShaderArtifact, 123, upload) && receive_as(h, MessageType::ShaderArtifact, 123, &ack) &&
		send(h, MessageType::ShaderQuery, 124, search) && receive_as(h, MessageType::ShaderPage, 124, &page) &&
		!page.generation && page.total == 0 && page.incomplete && page.inconclusive == 1);
	for (uint8_t mode : {0, 1}) {
		ShaderRule rule;
		rule.include = {original};
		rule.mode = mode;
		if (!send(h, MessageType::ShaderRule, 107, rule) || !receive_as(h, MessageType::ShaderPage, 107, &page))
			return false;
		ShaderArtifact draft{page.artifact, page.size};
		if (!send(h, MessageType::ShaderArtifact, 108, draft) || !receive_as(h, MessageType::ShaderArtifact, 108, &record))
			return false;
		std::string text(record.data.begin(), record.data.end());
		if (!text.contains(mode ? "match_fingerprint = sff1-" : "match_fingerprint = sfp1-"))
			return false;
		rule.validate = true;
		rule.limit = 10;
		if (!send(h, MessageType::ShaderRule, 109, rule) || !receive_as(h, MessageType::ShaderPage, 109, &page) || page.expected != 1)
			return false;
		rule.exclude = {original};
		if (!send(h, MessageType::ShaderRule, 110, rule) || !error_reply(h, 110, "CONFLICTING_LABELS"))
			return false;
	}
	ShaderAnalysis end{2, 42};
	if (!send(h, MessageType::ShaderQuery, 116, inspect) || !receive_as(h, MessageType::ShaderPage, 116, &page) ||
		!send(h, MessageType::ShaderAnalysis, 111, end) || !receive_as(h, MessageType::ShaderAnalysisState, 111, &state) || state.active)
		return false;
	read = {page.artifact, page.size};
	expect("collection end preserves another request's artifact", send(h, MessageType::ShaderArtifact, 117, read) &&
		receive_as(h, MessageType::ShaderArtifact, 117, &record) && record.data.size() == page.size);
	ShaderAnalysis cancel{3, 42};
	expect("cancelled collection cannot establish complete coverage",
		send(h, MessageType::ShaderAnalysis, 120, begin) && receive_as(h, MessageType::ShaderAnalysisState, 120, &state) &&
		send(h, MessageType::ShaderAnalysis, 121, cancel) && receive_as(h, MessageType::ShaderAnalysisState, 121, &state) &&
		send(h, MessageType::ShaderQuery, 122, inspect) && receive_as(h, MessageType::ShaderPage, 122, &page) && page.incomplete);
	return true;
}

static DWORD WINAPI client(LPVOID)
{
	HANDLE h = INVALID_HANDLE_VALUE;
	DWORD error = 0;

	for (int i = 0; i < 500 && h == INVALID_HANDLE_VALUE; i++) {
		h = open_pipe(&error);
		if (h == INVALID_HANDLE_VALUE)
			Sleep(10);
	}
	expect("the pipe is there after the first Present", h != INVALID_HANDLE_VALUE);
	if (h == INVALID_HANDLE_VALUE) {
		client_done = true;
		return 0;
	}
	ULONG server = 0;
	expect("the pipe's server is this process", GetNamedPipeServerProcessId(h, &server) && server == GetCurrentProcessId());

	Hello hello;
	hello.client = "channel harness";
	hello.min_version = 1;
	hello.max_version = 1;
	HelloReply info;
	bool ok = send(h, MessageType::Hello, 1, hello) && receive_as(h, MessageType::HelloReply, 1, &info);
	expect("HelloReply", ok);
	const uint64_t required = CAPABILITY_VARS | CAPABILITY_OVERLAY | CAPABILITY_TOGGLE_LOCK | CAPABILITY_TRIGGER_BINDING;
	expect("HelloReply: version 1, this process, D3D11, VARS, OVERLAY and TOGGLE_LOCK", info.version == 1
		&& info.pid == GetCurrentProcessId() && info.render_api == RENDER_D3D11
		&& (info.capabilities & required) == required);
	expect("HelloReply: the importer folder is the run folder", !_stricmp(info.importer_folder.c_str(), run_folder.c_str()));
	printf("  DLL version %s, exe %s\n", info.dll_version.c_str(), info.exe_path.c_str());
	if (shader_hash) {
		expect("late collection, external record comparison and selector validation", (info.capabilities & CAPABILITY_SHADER_ANALYSIS) && check_shader_analysis(h));
		CloseHandle(h);
		client_done = true;
		return 0;
	}
	if (srgb_back_buffer) {
		hold_present = 0;
		check_overlay_srgb(h);
		CloseHandle(h);
		client_done = true;
		return 0;
	}

	DWORD second_error;
	HANDLE second = open_pipe(&second_error);
	expect("a second client is refused", second == INVALID_HANDLE_VALUE && second_error == ERROR_PIPE_BUSY);
	if (second != INVALID_HANDLE_VALUE)
		CloseHandle(second);

	Ping ping;
	ping.nonce = 0x1122334455667788ull;
	Pong pong;
	expect("Ping is answered with its nonce", send(h, MessageType::Ping, 2, ping) && receive_as(h, MessageType::Pong, 2, &pong)
		&& pong.nonce == ping.nonce);

	check_reload_order(h);

	GetVars get;
	get.names = { TEST_VARIABLE, "$\\global\\missing" };
	VarsReply vars;
	ok = send(h, MessageType::GetVars, 3, get) && receive_as(h, MessageType::VarsReply, 3, &vars);
	expect("GetVars: the mod's variable and a missing one", ok && vars.values.size() == 2 && vars.values[0].exists
		&& vars.values[0].value == 2 && !vars.values[1].exists);
	SetVars set;
	set.vars = { { TEST_VARIABLE, 5 }, { "$\\global\\missing", 1 } };
	VarsApplied applied;
	ok = send(h, MessageType::SetVars, 4, set) && receive_as(h, MessageType::VarsApplied, 4, &applied);
	expect("SetVars: applied, the missing one not created", ok && applied.values.size() == 2 && applied.values[0].exists
		&& applied.values[0].value == 5 && !applied.values[1].exists && applied.frame > 0);
	ok = send(h, MessageType::GetVars, 5, get) && receive_as(h, MessageType::VarsReply, 5, &vars);
	expect("GetVars after SetVars", ok && vars.values.size() == 2 && vars.values[0].value == 5);

	PickArm arm;
	arm.cursor = 1;
	arm.x = arm.y = 0.5f;
	expect("PickArm is refused as UNSUPPORTED", send(h, MessageType::PickArm, 6, arm) && error_reply(h, 6, "UNSUPPORTED"));

	check_analysis(h);
	check_profile(h);
	check_trials(h);
	check_reconnect(&h);
	check_reply_backpressure(h);
	check_variable_limits(h);
	if (check_overlay_backlog(h))
		check_overlay(&h);

	CloseHandle(h);
	client_done = true;
	return 0;
}

static HWND create_secondary(IDXGISwapChain *swap, CreateFn create, IDXGISwapChain **secondary, ID3D11Device **device)
{
	HWND other = CreateWindowW(L"channel-harness", L"secondary", WS_OVERLAPPEDWINDOW, 40, 40,
		WIDTH, HEIGHT, NULL, NULL, GetModuleHandleW(NULL), NULL);
	DXGI_SWAP_CHAIN_DESC desc;
	CHECK(swap->GetDesc(&desc));
	desc.OutputWindow = other;
	CHECK(create(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION,
		&desc, secondary, device, NULL, NULL));
	return other;
}

static ID3DBlob *analysis_vertex_shader()
{
	const char source[] = "Texture3D<float4> t; float4 main(uint i:SV_VertexID):SV_Position { return t.Load(int4(i,0,0,0)); }";
	ID3DBlob *blob;
	CHECK(D3DCompile(source, sizeof(source) - 1, NULL, NULL, NULL, "main", "vs_5_0", 0, 0, &blob, NULL));
	return blob;
}

static void present_analysis_scene(IDXGISwapChain *swap, CreateFn create, ID3D11Device *dev, ID3D11DeviceContext *ctx)
{
	IDXGISwapChain *secondary;
	ID3D11Device *device;
	HWND other = create_secondary(swap, create, &secondary, &device);
	D3D11_TEXTURE3D_DESC desc = { 4, 4, 4, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
	ID3D11Texture3D *volume;
	ID3D11ShaderResourceView *view;
	CHECK(dev->CreateTexture3D(&desc, NULL, &volume));
	CHECK(dev->CreateShaderResourceView(volume, NULL, &view));
	volume->Release();
	D3D11_BUFFER_DESC buffer_desc{128, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE};
	ID3D11Buffer *buffer;
	CHECK(dev->CreateBuffer(&buffer_desc, nullptr, &buffer));
	D3D11_SHADER_RESOURCE_VIEW_DESC srv{DXGI_FORMAT_R32_UINT, D3D11_SRV_DIMENSION_BUFFER};
	srv.Buffer.FirstElement = 8;
	srv.Buffer.NumElements = 16;
	ID3D11ShaderResourceView *input;
	CHECK(dev->CreateShaderResourceView(buffer, &srv, &input));
	buffer->Release();
	ID3DBlob *blob = analysis_vertex_shader();
	ID3D11VertexShader *vs, *other_vs;
	CHECK(dev->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), NULL, &vs));
	CHECK(device->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), NULL, &other_vs));
	blob->Release();
	ID3D11DeviceContext *other_context;
	device->GetImmediateContext(&other_context);
	other_context->VSSetShader(other_vs, NULL, 0);
	other_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ID3D11DeviceContext1 *extended;
	CHECK(ctx->QueryInterface(IID_PPV_ARGS(&extended)));
	ID3D11Buffer *constants;
	D3D11_BUFFER_DESC cb = {768, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
	CHECK(dev->CreateBuffer(&cb, nullptr, &constants));
	UINT first = 16, length = 16;
	extended->VSSetConstantBuffers1(0, 1, &constants, &first, &length);
	while (analysis_scene && !client_done && GetTickCount() - launch_tick < 120000) {
		if (analysis_scene == TWO_SWAP_CHAINS) {
			CHECK(secondary->Present(0, 0));
			other_context->Draw(3, 0);
		}
		ctx->VSSetShader(vs, NULL, 0);
		ctx->VSSetShaderResources(0, 1, &view);
		ID3D11ShaderResourceView *range = analysis_scene == TWO_SWAP_CHAINS ? input : nullptr;
		ctx->VSSetShaderResources(1, 1, &range);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx->Draw(3, 0);
		CHECK(swap->Present(0, 0));
		InterlockedIncrement(&analysis_frames);
	}
	constants->Release();
	extended->Release();
	ctx->ClearState();
	other_context->ClearState();
	other_context->Release();
	other_vs->Release();
	vs->Release();
	input->Release();
	view->Release();
	secondary->Release();
	device->Release();
	DestroyWindow(other);
}

static void check_raw_mouse()
{
	MouseCapture capture;
	std::vector<MouseRegion> regions = {
		{MouseRegion::MOVE, 0, 0, 0.5f, 1},
		{MouseRegion::WHEEL, 0, 0, 0.5f, 1, {1, 0}},
		{VK_LBUTTON, 0, 0, 0.5f, 1}
	};
	capture.publish(regions);
	RECT client = {0, 0, 100, 100};
	POINT inside = {10, 50}, outside = {90, 50};
	RAWMOUSE mouse = {};
	mouse.lLastX = 1;
	expect("a raw motion packet needs no button flags",
		capture.raw(mouse, inside, client, false) && !capture.raw(mouse, outside, client, false));
	mouse.lLastX = 0;
	mouse.usButtonFlags = RI_MOUSE_WHEEL;
	mouse.usButtonData = WHEEL_DELTA;
	expect("legacy and raw delivery count the same wheel step once",
		capture.raw(mouse, inside, client, false) && capture.wheel(inside, client, WHEEL_DELTA)
		&& capture.pending.size() == 1 && capture.pending.front().delta == WHEEL_DELTA);
	mouse.usButtonData = (USHORT)-60;
	expect("raw-only wheel input preserves the sign and partial step",
		capture.raw(mouse, inside, client, true) && capture.pending.size() == 1 && capture.pending.front().delta == 60);
	mouse.usButtonFlags = RI_MOUSE_LEFT_BUTTON_DOWN;
	expect("the game receives a raw press outside", !capture.raw(mouse, outside, client, true));
	mouse.lLastX = 3;
	mouse.usButtonFlags = 0;
	expect("the raw drag stays with the game inside", !capture.raw(mouse, inside, client, true));
	mouse.usButtonFlags = RI_MOUSE_WHEEL | RI_MOUSE_LEFT_BUTTON_UP;
	expect("a raw wheel packet cannot swallow the game's release",
		!capture.raw(mouse, inside, client, true));
	mouse.usButtonFlags = RI_MOUSE_LEFT_BUTTON_DOWN;
	expect("a new raw drag starts inside", capture.raw(mouse, inside, client, true));
	mouse.usButtonFlags = 0;
	expect("raw motion stays captured outside", capture.raw(mouse, outside, client, true));
	mouse.usButtonFlags = RI_MOUSE_LEFT_BUTTON_UP;
	expect("the mod keeps its raw release", capture.raw(mouse, outside, client, true));
	mouse.usButtonFlags = 0;
	expect("raw motion returns to the game after release", !capture.raw(mouse, outside, client, true));

	regions = {{VK_LBUTTON, 0, 0, 0.5f, 1}, {MouseRegion::MOVE, 0.5f, 0, 1, 1}};
	capture.publish(regions);
	mouse.usButtonFlags = RI_MOUSE_LEFT_BUTTON_DOWN;
	expect("a separate MOVE region preserves a raw click with motion", capture.raw(mouse, inside, client, true));
	mouse.usButtonFlags = RI_MOUSE_LEFT_BUTTON_UP;
	expect("the raw release with motion stays captured", capture.raw(mouse, inside, client, true));
	capture.clear();
	mouse = {};
	mouse.usButtonFlags = RI_MOUSE_LEFT_BUTTON_DOWN;
	expect("a web click filters its raw duplicate", capture.raw(mouse, inside, client, false, true));
	mouse.usButtonFlags = 0;
	mouse.lLastX = 1;
	expect("a web drag keeps raw motion outside the panel", capture.raw(mouse, outside, client, false));
	mouse.usButtonFlags = RI_MOUSE_LEFT_BUTTON_UP;
	expect("a closed web panel still owns the raw release", capture.raw(mouse, outside, client, false));
	mouse.usButtonFlags = RI_MOUSE_RIGHT_BUTTON_DOWN;
	expect("a web panel preserves the game's right button", !capture.raw(mouse, inside, client, false, true));
	mouse.usButtonFlags = 0;
	expect("the game keeps raw right-drag motion across the web panel",
		!capture.raw(mouse, inside, client, false, true) && !capture.raw(mouse, outside, client, false));
	mouse.usButtonFlags = RI_MOUSE_RIGHT_BUTTON_UP;
	expect("a web panel preserves the game's right release", !capture.raw(mouse, inside, client, false, true));
	mouse.usButtonFlags = 0;
	expect("the web panel captures raw hover after release", capture.raw(mouse, inside, client, false, true));
}

static void check_mouse_regions(HWND window, IDXGISwapChain *swap, CreateFn create)
{
	IDXGISwapChain *secondary;
	ID3D11Device *device;
	HWND other = create_secondary(swap, create, &secondary, &device);

	RECT rect;
	GetClientRect(window, &rect);
	LPARAM inside = MAKELPARAM(rect.right / 2, rect.bottom / 2);
	LPARAM outside = MAKELPARAM(1, 1);
	CHECK(swap->Present(0, 0));
	expect("the last created window does not capture another window's menu",
		SendMessageW(other, WM_LBUTTONDOWN, MK_LBUTTON, inside) == (GAME_MOUSE | MK_LBUTTON)
		&& SendMessageW(other, WM_LBUTTONUP, 0, inside) == GAME_MOUSE);
	CHECK(secondary->Present(0, 0));
	expect("the secondary window captures its own panel",
		SendMessageW(other, WM_LBUTTONDOWN, MK_LBUTTON, inside) == 0
		&& SendMessageW(other, WM_LBUTTONUP, 0, inside) == 0);
	expect("a secondary Present preserves the primary panel",
		SendMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, inside) == 0
		&& SendMessageW(window, WM_LBUTTONUP, 0, inside) == 0);

	CHECK(swap->Present(0, 0));
	SendMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, inside);
	expect("the secondary window takes capture from the mod drag", SetCapture(other) == window);
	SendMessageW(other, WM_LBUTTONUP, 0, outside);
	ReleaseCapture();
	SendMessageW(window, WM_RBUTTONDOWN, MK_RBUTTON, outside);
	SendMessageW(window, WM_RBUTTONUP, 0, outside);
	expect("a release in another window does not restart the mod drag", !GetCapture());
	secondary->Release();
	device->Release();
	DestroyWindow(other);

	expect("the game keeps a drag starting outside the panel",
		SendMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, outside) == (GAME_MOUSE | MK_LBUTTON)
		&& SendMessageW(window, WM_LBUTTONUP, 0, inside) == GAME_MOUSE);
	expect("a second region captures only its selected button",
		SendMessageW(window, WM_MBUTTONDBLCLK, MK_MBUTTON, outside) == 0
		&& SendMessageW(window, WM_MBUTTONUP, 0, inside) == 0);
	expect("the mod keeps capture when the game's drag ends first",
		SendMessageW(window, WM_RBUTTONDOWN, MK_RBUTTON, outside) == (GAME_MOUSE | MK_RBUTTON)
		&& SendMessageW(window, WM_LBUTTONDOWN, MK_RBUTTON | MK_LBUTTON, inside) == 0
		&& SendMessageW(window, WM_RBUTTONUP, MK_LBUTTON, outside) == GAME_MOUSE
		&& GetCapture() == window);
	expect("the mod releases capture at the end of its drag",
		SendMessageW(window, WM_LBUTTONUP, 0, outside) == 0 && !GetCapture());
	expect("the panel captures the press and hides its held state from moves",
		SendMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, inside) == 0
		&& SendMessageW(window, WM_MOUSEMOVE, MK_LBUTTON | MK_SHIFT, outside) == (GAME_MOUSE | MK_SHIFT));
	expect("other buttons still reach the game",
		SendMessageW(window, WM_RBUTTONDOWN, MK_RBUTTON | MK_LBUTTON, inside) == (GAME_MOUSE | MK_RBUTTON)
		&& SendMessageW(window, WM_RBUTTONUP, MK_LBUTTON, inside) == GAME_MOUSE);
	CHECK(swap->Present(0, 0));
	expect("a closed panel keeps the release of its drag outside",
		SendMessageW(window, WM_LBUTTONUP, 0, outside) == 0);
	expect("the next click at the former panel reaches the game",
		SendMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, inside) == (GAME_MOUSE | MK_LBUTTON)
		&& SendMessageW(window, WM_LBUTTONUP, 0, inside) == GAME_MOUSE);

	CHECK(swap->Present(0, 0));
	expect("motion is blocked only inside the panel",
		SendMessageW(window, WM_MOUSEMOVE, 0, inside) == 0
		&& SendMessageW(window, WM_MOUSEMOVE, 0, outside) == GAME_MOUSE);
	expect("MOVE alone preserves clicks and keeps a drag outside the panel",
		SendMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, inside) == (GAME_MOUSE | MK_LBUTTON)
		&& SendMessageW(window, WM_MOUSEMOVE, MK_LBUTTON, outside) == 0
		&& SendMessageW(window, WM_LBUTTONUP, 0, outside) == GAME_MOUSE
		&& SendMessageW(window, WM_MOUSEMOVE, 0, outside) == GAME_MOUSE);
	expect("the game keeps motion across the panel until the last button goes up",
		SendMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, outside) == (GAME_MOUSE | MK_LBUTTON)
		&& SendMessageW(window, WM_MBUTTONDOWN, MK_LBUTTON | MK_MBUTTON, inside) == (GAME_MOUSE | MK_LBUTTON | MK_MBUTTON)
		&& SendMessageW(window, WM_LBUTTONUP, MK_MBUTTON, inside) == (GAME_MOUSE | MK_MBUTTON)
		&& SendMessageW(window, WM_MOUSEMOVE, MK_MBUTTON, inside) == (GAME_MOUSE | MK_MBUTTON)
		&& SendMessageW(window, WM_MBUTTONUP, 0, inside) == GAME_MOUSE
		&& SendMessageW(window, WM_MOUSEMOVE, 0, inside) == 0);

	POINT center = { rect.right / 2, rect.bottom / 2 }, corner = { 1, 1 };
	ClientToScreen(window, &center);
	ClientToScreen(window, &corner);
	auto wheel = [&](POINT point, int delta) {
		return SendMessageW(window, WM_MOUSEWHEEL, MAKEWPARAM(0, delta), MAKELPARAM(point.x, point.y));
	};
	expect("only vertical wheel events over the panel are captured",
		wheel(corner, 120) == GAME_MOUSE
		&& SendMessageW(window, WM_MOUSEHWHEEL, MAKEWPARAM(0, 120), MAKELPARAM(center.x, center.y)) == GAME_MOUSE
		&& wheel(center, 120) == 0 && wheel(center, 60) == 0 && wheel(center, -30) == 0);
	CHECK(swap->Present(0, 0));
	expect("the last registered panel alone receives 1.25 steps after changing order",
		SendMessageW(window, WM_LBUTTONDOWN, MK_LBUTTON, outside) == 0
		&& SendMessageW(window, WM_LBUTTONUP, 0, outside) == 0);
	CHECK(swap->Present(0, 0));
	expect("an idle frame clears the wheel output",
		SendMessageW(window, WM_MBUTTONDOWN, MK_MBUTTON, outside) == 0
		&& SendMessageW(window, WM_MBUTTONUP, 0, outside) == 0);
	wheel(center, -120);
	SendMessageW(window, WM_KILLFOCUS, 0, 0);
	CHECK(swap->Present(0, 0));
	expect("focus loss discards unclaimed wheel input",
		SendMessageW(window, WM_MBUTTONDOWN, MK_MBUTTON, outside) == 0
		&& SendMessageW(window, WM_MBUTTONUP, 0, outside) == 0);

	POINT bottom_right = { rect.right - 1, rect.bottom - 1 };
	ClientToScreen(window, &bottom_right);
	wheel(bottom_right, 120);
	CHECK(swap->Present(0, 0));
	std::string settings = run_folder + "\\d3dx_user.ini";
	ULONGLONG deadline = GetTickCount64() + 2000;
	while (GetFileAttributesA(settings.c_str()) == INVALID_FILE_ATTRIBUTES && GetTickCount64() < deadline)
		Sleep(5);
	expect("a persistent wheel output triggers autosave",
		GetPrivateProfileIntA("Constants", PERSIST_VARIABLE, 0, settings.c_str()) == 1);
}

static void write_mod_ini(const std::string &folder)
{
	std::string dir = folder + "\\Mods\\channel";
	CreateDirectoryA((folder + "\\Mods").c_str(), NULL);
	CreateDirectoryA(dir.c_str(), NULL);
	FILE *f = fopen((dir + "\\mod.ini").c_str(), "w");
	if (!f) {
		printf("cannot write %s\\mod.ini\n", dir.c_str());
		exit(1);
	}
	if (mouse_test) {
		fprintf(f, "[Constants]\nglobal $frames = 3\nglobal $x = 0.25\n"
			"global $id = 0\nglobal $delta = 0\nglobal $first = 0\nglobal $second = 0\nglobal persist $preview = 0\n"
			"[Present]\nif $frames > 0\nrun = CommandListPanel\nelse if $frames < 0\n"
			"capture_mouse = MOVE, $x, $x, 0.5, 0.5\n"
			"capture_mouse = WHEEL, 0.75, 0.75, 0.25, 0.25, $preview\n"
			"$id = $frames == -1\nrun = CommandListWheel\n$first = $delta\n"
			"$id = 1 - $id\nrun = CommandListWheel\n$second = $delta\n"
			"if $first == 1.25 && $second == 0\ncapture_mouse = VK_LBUTTON, 0, 0, $x, $x\nendif\n"
			"if $first == 0 && $second == 0\ncapture_mouse = VK_MBUTTON, 0, 0, $x, $x\nendif\n"
			"endif\n$frames = $frames - 1\n"
			"[CommandListWheel]\ncapture_mouse = WHEEL, $x, $x, 0.5, 0.5, $delta, $id\n"
			"[CommandListPanel]\ncapture_mouse = VK_LBUTTON, $x, 0.25, 1 - 2 * $x, 0.5\n"
			"capture_mouse = VK_MBUTTON, 0, 0, $x, $x\n");
		fclose(f);
		return;
	}
	fprintf(f, "[Constants]\nglobal $test = 2\nglobal persist $preview = 3\nglobal persist $other = 1\n");
	for (unsigned i = 0; i < 256; i++)
		fprintf(f, "global $pressure%u = 0\n", i);
	ID3DBlob *blob = analysis_vertex_shader();
	fprintf(f, "global $trace = 0\nglobal $trace_second = 0\n[ShaderOverrideAnalysis]\nhash = %016llx\n"
		"if $trace >= 0\nrun = CommandListObserved\nendif\n[CommandListObserved]\n"
		"$trace = 7\n$trace_second = 13\nps-t0 = null\nif $trace == 7\nps-t1 = null\nendif\nps-t[2:3] = null\n",
		fnv_64_buf(blob->GetBufferPointer(), blob->GetBufferSize()));
	fprintf(f, "[KeyLogicalCycle]\nkey = F3\ntype = cycle\nsmart = false\nwrap = false\n$test = 5, 6\n"
		"[Present]\nif $other == 9\npreset = PresetOverlap\nendif\n[PresetOverlap]\n$preview = 9\n"
		"[KeyLogicalHold]\nkey = F4\ntype = hold\nrelease_transition = 200\n$preview = 7\n"
		"[KeySparse]\nkey = F6\ntype = cycle\ncondition = 1, 0, 1\n$test = 0, 1, 2\n$preview = 0,,2\n"
		"[KeyFade]\nkey = F5\ntype = toggle\nx100 = 1\ntransition = 1500\n");
	blob->Release();
	fclose(f);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		printf("channel.exe <run folder> [idle <seconds> | srgb | mouse | shaders]\n");
		return 1;
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	char full[MAX_PATH];
	GetFullPathNameA(argv[1], MAX_PATH, full, NULL);
	run_folder = full;
	while (!run_folder.empty() && run_folder.back() == '\\')
		run_folder.pop_back();
	DWORD idle_ms = argc > 3 && !strcmp(argv[2], "idle") ? (DWORD)(atof(argv[3]) * 1000) : 0;
	srgb_back_buffer = argc > 2 && !strcmp(argv[2], "srgb");
	mouse_test = argc > 2 && !strcmp(argv[2], "mouse");
	write_mod_ini(run_folder);
	reload_delay_ms = GetPrivateProfileIntA("System", "config_initialization_delay", 0,
			(run_folder + "\\d3dx.ini").c_str()) * 1000;
	if (idle_ms)
		hold_present = 0;

	launch_tick = GetTickCount();
	HMODULE lib = LoadLibraryA((run_folder + "\\d3d11.dll").c_str());
	if (!lib) {
		printf("cannot load the DLL: %lu\n", GetLastError());
		return 1;
	}
	CreateFn create = (CreateFn)GetProcAddress(lib, "D3D11CreateDeviceAndSwapChain");

	WNDCLASSW wc = {};
	wc.lpfnWndProc = harness_proc;
	wc.hInstance = GetModuleHandleW(NULL);
	wc.lpszClassName = L"channel-harness";
	RegisterClassW(&wc);
	HWND window = CreateWindowW(wc.lpszClassName, L"channel-harness", WS_OVERLAPPEDWINDOW, 40, 40,
			WIDTH, HEIGHT, NULL, NULL, wc.hInstance, NULL);
	harness_window = window;
	show_harness_window(window);

	DXGI_SWAP_CHAIN_DESC scd = {};
	scd.BufferDesc.Width = WIDTH;
	scd.BufferDesc.Height = HEIGHT;
	scd.BufferDesc.Format = srgb_back_buffer ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
	scd.SampleDesc.Count = 1;
	scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	// One buffer that keeps what was presented, for read_pixel()
	scd.BufferCount = 1;
	scd.OutputWindow = window;
	scd.Windowed = TRUE;
	scd.SwapEffect = DXGI_SWAP_EFFECT_SEQUENTIAL;
	D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
	IDXGISwapChain *swap;
	ID3D11Device *dev;
	ID3D11DeviceContext *ctx;
	CHECK(create(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, &level, 1, D3D11_SDK_VERSION, &scd, &swap, &dev, NULL, &ctx));
	ID3D11Texture2D *back;
	ID3D11RenderTargetView *rtv;
	CHECK(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back));
	CHECK(dev->CreateRenderTargetView(back, NULL, &rtv));
	back->Release();
	ID3D11Texture2D *staging;
	D3D11_TEXTURE2D_DESC staging_desc = { 1, 1, 1, 1, scd.BufferDesc.Format, { 1, 0 }, D3D11_USAGE_STAGING, 0,
		D3D11_CPU_ACCESS_READ, 0 };
	CHECK(dev->CreateTexture2D(&staging_desc, NULL, &staging));
	ID3D11Predicate *predicate = NULL;
	if (srgb_back_buffer) {
		// Matches the output of SpriteBatch's vertex shader
		static const char gs_hlsl[] =
			"struct V { float4 color : COLOR0; float2 tex : TEXCOORD0; float4 pos : SV_Position; };\n"
			"[maxvertexcount(3)] void main(triangle V v[3], inout TriangleStream<V> s) {}\n";
		ID3DBlob *blob;
		CHECK(D3DCompile(gs_hlsl, sizeof(gs_hlsl) - 1, "present_gs", NULL, NULL, "main", "gs_4_0", 0, 0, &blob, NULL));
		CHECK(dev->CreateGeometryShader(blob->GetBufferPointer(), blob->GetBufferSize(), NULL, &present_gs));
		blob->Release();
	}

	ID3D11PixelShader *original = nullptr;
	if (argc > 2 && !strcmp(argv[2], "shaders")) {
		const char source[] = "Texture2D t; SamplerState s; float4 main(float2 uv:TEXCOORD):SV_Target { float4 a=t.Sample(s,uv); float4 b=t.Sample(s,uv*2); return saturate(a*b+uv.x)*uv.y+sqrt(abs(a)); }";
		ID3DBlob *blob;
		CHECK(D3DCompile(source, sizeof(source) - 1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &blob, nullptr));
		CHECK(dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &original));
		shader_hash = fnv_64_buf(blob->GetBufferPointer(), blob->GetBufferSize());
		blob->Release();
	}
	if (mouse_test) {
		check_raw_mouse();
		check_mouse_regions(window, swap, create);
		client_done = true;
	} else if (!idle_ms)
		CloseHandle(CreateThread(NULL, 0, client, NULL, 0, NULL));
	DWORD start = GetTickCount();
	const float color[4] = { 0.1f, 0.2f, 0.3f, 1 };
	for (;;) {
		if (idle_ms ? GetTickCount() - start >= idle_ms : client_done)
			break;
		if (!idle_ms && GetTickCount() - start > 120000) {
			expect("the client finishes within two minutes", false);
			break;
		}
		MSG msg;
		while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
			// Key repeats only unless translate_presses: other posted keys
			// carry characters of their own
			if (msg.message == WM_KEYDOWN && (translate_presses || (msg.lParam & (1 << 30))))
				TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		if (hold_present && frames_presented) {
			InterlockedExchange(&present_held, 1);
			Sleep(1);
			continue;
		}
		if (analysis_scene)
			present_analysis_scene(swap, create, dev, ctx);
		ctx->OMSetRenderTargets(1, &rtv, NULL);
		ctx->ClearRenderTargetView(rtv, color);
		if (InterlockedExchange(&hide_window_cursor, 0))
			SetCursor(NULL);
		if (present_predicated) {
			// Nothing drawn: the predicate is FALSE, and rendering is skipped
			if (!predicate) {
				D3D11_QUERY_DESC qd = { D3D11_QUERY_OCCLUSION_PREDICATE, 0 };
				CHECK(dev->CreatePredicate(&qd, &predicate));
			}
			ctx->Begin(predicate);
			ctx->End(predicate);
			while (ctx->GetData(predicate, NULL, 0, 0) == S_FALSE)
				Sleep(0);
			ctx->SetPredication(predicate, FALSE);
		}
		ctx->GSSetShader(present_gs, NULL, 0);
		swap->Present(0, 0);
		if (present_gs) {
			ID3D11GeometryShader *bound;
			ctx->GSGetShader(&bound, NULL, NULL);
			if (bound != present_gs)
				present_gs_lost = 1;
			if (bound)
				bound->Release();
		}
		ctx->SetPredication(NULL, FALSE);
		window_cursor = GetCursor();
		if (readback_pending) {
			D3D11_BOX box = { (UINT)readback_x, (UINT)readback_y, 0, (UINT)readback_x + 1, (UINT)readback_y + 1, 1 };
			D3D11_MAPPED_SUBRESOURCE mapped;
			CHECK(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back));
			ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, back, 0, &box);
			back->Release();
			CHECK(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped));
			readback_pixel = *(uint32_t*)mapped.pData;
			ctx->Unmap(staging, 0);
			InterlockedExchange(&readback_pending, 0);
		}
		if (!frames_presented)
			first_present_ms = GetTickCount() - launch_tick;
		InterlockedIncrement(&frames_presented);
		Sleep(5);
	}
	if (predicate)
		predicate->Release();
	if (original) original->Release();
	staging->Release();
	rtv->Release();
	ctx->Release();
	swap->Release();
	dev->Release();
	DestroyWindow(window);

	printf("%ld failures\n", failures);
	return failures ? 2 : 0;
}
