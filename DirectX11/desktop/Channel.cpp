#include "Channel.h"
#include "GpuFault.h"
#include "Analysis.h"
#include "Profile.h"
#include "RenderDiagnostics.h"
#include "ShaderAnalysis.h"

#include <windows.h>
#include <sddl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "../../LongPath.h"
#include "DesktopOverlay.h"

#include "../CommandList.h"
#include "../globals.h"
#include "../HackerDXGI.h"
#include "../IniHandler.h"
#include "../log.h"
#include "../lock.h"
#include "../Overlay.h"
#include "../Override.h"
#include "version.h"

#pragma comment(lib, "advapi32.lib")

using namespace DesktopProtocol;

bool desktop_channel_enabled;

namespace {

const size_t MAX_INBOUND = 16;
const size_t MAX_REPLIES = 64;
const size_t MAX_EVENTS = 32;
const size_t MAX_INPUTS = 1024;
const DWORD PIPE_BUFFER = 64 * 1024;
const DWORD WRITE_TIMEOUT_MS = 5000;

// A request the render thread carries out at the next Present
struct Inbound {
	uint32_t connection;
	MessageType type;
	uint32_t request_id;
	GetVars get_vars;
	SetVars set_vars;
	BeginTrial begin_trial;
	EndTrial end_trial;
	ULONGLONG trial_deadline = 0;
	Hunt hunt;
	Analyse analyse;
	Profile profile;
	RenderDiagnostics diagnostics;
	ULONGLONG control_deadline = 0;
	SetToggleLock set_toggle_lock;
	GetActiveMods get_active_mods;
	GetKeyBindings get_key_bindings;
	TriggerBinding trigger{};
	WatchVars watch_vars;
	DesktopProtocol::ReloadConfig reload_config;
	OverlaySetTexture set_texture;
	OverlayCapture capture;
};

// Shared by the render thread and the pipe thread. The render thread mostly
// only tries to take the lock, and the pipe thread holds it for no more than
// moving queue entries.
SRWLOCK queue_lock = SRWLOCK_INIT;
std::deque<Inbound> inbound;
// What a full input queue gives up first: moves, then wheel turns, characters
// and presses. A lost release leaves a key or button held on the client, so
// one is dropped only when the queue holds nothing else, and the capture ends.
enum InputRank : uint8_t { RANK_NONE, RANK_MOVE, RANK_DATA, RANK_RELEASE };
struct Queued {
	DesktopSend kind;
	std::vector<uint8_t> frame;
	InputRank rank;
};
// Replies and events in the order the render thread made them, so that an
// event is not overtaken by replies to requests carried out after it
std::deque<Queued> out_queue;
size_t queued_events;
bool lost_events;
size_t queued_inputs;
uint32_t queue_connection;
// The connection that captures input. Checked when an input is queued, so that
// no input follows the capture's end in out_queue.
uint32_t input_connection;
// One per accepted request until its reply leaves out_queue, whether the
// request is still in inbound, in render-thread work, or its reply in pending
// or out_queue. Every REPLY in out_queue must hold one.
size_t reserved_replies;

std::atomic<uint32_t> connection_id;
HANDLE wake_event;
HANDLE pipe = INVALID_HANDLE_VALUE;
HelloReply hello_info;

// Separate swap chains can present on different threads. The pipe thread
// never takes this lock.
std::mutex frame_lock;
bool started;
uint8_t started_api;
HackerSwapChain *driving_swap_chain;
// Presents of other swap chains since the driving one last presented. Its
// last Release may bypass HackerSwapChain, or it may stop presenting.
unsigned other_presents;
const unsigned TAKEOVER_PRESENTS = 120;
struct Outbound {
	DesktopSend kind;
	std::vector<uint8_t> frame;
	uint32_t connection;
};
std::vector<Outbound> pending;
size_t pending_events;
uint32_t pending_overflow;

struct DirectoryLess {
	bool operator()(const std::wstring &left, const std::wstring &right) const
	{
		return CompareStringOrdinal(left.data(), (int)left.size(), right.data(), (int)right.size(), TRUE) == CSTR_LESS_THAN;
	}
};

struct DirectoryId {
	ULONGLONG volume;
	std::array<BYTE, 16> file;
	bool operator==(const DirectoryId &) const = default;
};

struct DirectoryIdHash {
	size_t operator()(const DirectoryId &id) const
	{
		return std::hash<std::string_view>{}({ reinterpret_cast<const char *>(id.file.data()), id.file.size() })
			^ std::hash<ULONGLONG>{}(id.volume);
	}
};

struct LockedDirectory {
	std::string utf8;
	std::optional<DirectoryId> id;
};

struct LockedDirectories {
	std::map<std::wstring, LockedDirectory, DirectoryLess> paths;
	size_t reply_size = HEADER_SIZE + 2;
};

std::atomic<std::shared_ptr<const LockedDirectories>> locked_directories;

const size_t MAX_DIAGNOSTICS = 256;
const size_t MAX_CONFLICTS = 256;
const uint32_t DEFAULT_ACTIVE_WINDOW = 60;
const uint32_t MAX_ACTIVE_WINDOW = 600;

struct ActiveTrackingTable {
	std::vector<std::string> ini_paths;
	std::unique_ptr<std::atomic<uint64_t>[]> last_frame;
	std::unique_ptr<std::atomic<uint32_t>[]> hit_count;
	size_t count = 0;
};

struct ConflictKey {
	uint8_t kind = 0;
	uint64_t hash = 0;
	bool operator<(const ConflictKey &other) const
	{
		return kind != other.kind ? kind < other.kind : hash < other.hash;
	}
};

struct ConflictEntry {
	uint64_t last_frame = 0;
	std::vector<uint32_t> ini_ids;
};

struct KeyBindingEntry {
	std::string section;
	std::string ini_path;
	uint32_t ini_id = 0;
	uint8_t kind = 0;
	std::vector<std::string> keys;
	std::vector<std::string> back_keys;
	std::shared_ptr<std::vector<std::wstring>> lock_dirs;
	std::shared_ptr<KeyOverrideBase> listener;
};

struct ParseContext {
	std::wstring ini_path;
	std::wstring section;
	uint32_t line = 0;
};

thread_local ParseContext tls_parse_context;

SRWLOCK state_lock = SRWLOCK_INIT;
thread_local bool capturing_diagnostics = false;
ULONGLONG config_load_start_ms = 0;
uint64_t diagnostics_reload_frame = 0;
uint32_t diagnostics_load_duration_ms = 0;
uint32_t diagnostics_loaded_inis = 0;
std::vector<Diagnostic> diagnostics_list;

std::vector<std::string> building_ini_paths;
std::unordered_map<std::wstring, uint32_t> building_ini_ids;
std::atomic<std::shared_ptr<ActiveTrackingTable>> active_table;
std::vector<KeyBindingEntry> key_binding_entries;

SRWLOCK conflict_lock = SRWLOCK_INIT;
std::map<ConflictKey, ConflictEntry> active_conflicts;

// The config lock keeps these pointers valid until the next config generation.
std::unordered_map<CommandListVariable*, std::shared_ptr<const DesktopKeySource>> completed_key_transitions;

struct WatchedVarEntry {
	CommandListVariable *var = NULL;
	std::string name;
	float last_value = 0;
};
uint8_t watch_mode = WATCH_OFF;
std::vector<std::string> watch_explicit_names;
bool additional_watch;
std::vector<std::string> additional_names;
std::vector<WatchedVarEntry> watched_vars;
uint64_t config_generation = 0;

struct PendingTrigger {
	uint32_t connection, request_id;
	ULONGLONG deadline;
	TriggerBinding request;
};
std::optional<PendingTrigger> pending_trigger;
struct CompletedTrigger {
	uint64_t operation;
	uint64_t id;
	BindingTriggered reply;
};
std::deque<CompletedTrigger> triggered_operations;
struct HeldBinding {
	uint32_t connection;
	uint64_t id;
	ULONGLONG deadline;
	std::shared_ptr<KeyOverride> listener;
};
HeldBinding held{};

bool transitioning(const KeyOverrideBase &listener)
{
	for (const auto &[param, transition] : CurrentTransition.params)
		if (transition.time > 0 && transition.key == listener.desktop_source)
			return true;
	for (const auto &[var, transition] : CurrentTransition.vars)
		if (transition.time > 0 && transition.key == listener.desktop_source)
			return true;
	return false;
}
uint64_t watch_built_generation = 0;

// Moves what the render thread queued to the pipe thread, unless that thread
// holds the lock right now and wait is false, in which case it is tried again
// next time
void flush_pending(bool wait = false)
{
	if (pending.empty() && !pending_overflow)
		return;
	if (wait)
		AcquireSRWLockExclusive(&queue_lock);
	else if (!TryAcquireSRWLockExclusive(&queue_lock))
		return;
	if (queue_connection && connection_id.load() == queue_connection) {
		if (pending_overflow == queue_connection)
			lost_events = true;
		for (auto &p : pending) {
			if (p.connection != queue_connection)
				continue;
			if (p.kind == DesktopSend::EVENT) {
				if (queued_events < MAX_EVENTS)
					queued_events++;
				else {
					lost_events = true;
					out_queue.erase(std::find_if(out_queue.begin(), out_queue.end(),
						[](const Queued &q) { return q.kind == DesktopSend::EVENT; }));
				}
			} else if (p.kind == DesktopSend::INPUT) {
				queued_inputs++;
			}
			// The render thread queues no input but the end of a capture
			out_queue.push_back({ p.kind, std::move(p.frame), p.kind == DesktopSend::INPUT ? RANK_RELEASE : RANK_NONE });
		}
	}
	ReleaseSRWLockExclusive(&queue_lock);
	pending.clear();
	pending_events = 0;
	pending_overflow = 0;
	SetEvent(wake_event);
}

CommandListVariable* find_variable(const std::string &name)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, name.data(), (int)name.size(), NULL, 0);
	std::wstring wide(n, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, name.data(), (int)name.size(), &wide[0], n);
	for (wchar_t &c : wide)
		c = ascii_tolower(c);
	auto found = command_list_globals.find(wide);
	return found == command_list_globals.end() ? NULL : &found->second;
}

void get_vars(const Inbound &in)
{
	VarsReply reply;
	for (const std::string &name : in.get_vars.names) {
		Var v;
		v.name = name;
		if (CommandListVariable *var = find_variable(name)) {
			v.exists = true;
			v.value = var->fval;
		}
		reply.values.push_back(v);
	}
	DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::VarsReply, in.request_id, reply, in.connection);
}

struct TrialValue {
	float original;
	float assigned;
	bool superseded = false;
};

TrialState trial;
uint32_t trial_connection;
std::unordered_map<CommandListVariable*, TrialValue> trial_values;
ULONGLONG trial_deadline;

void desktop_write(CommandListVariable *var, float value, VarChanged &changes)
{
	LogVariableWrite(&var->fval);
	var->fval = value;
	for (auto &w : watched_vars) {
		if (w.var == var) {
			if (additional_watch && w.last_value != value)
				changes.changes.push_back({ w.name, w.last_value, value });
			w.last_value = value;
			break;
		}
	}
}

void notify_writes(VarChanged &changes, uint32_t connection)
{
	if (connection && !changes.changes.empty())
		DesktopChannelQueueMessage(DesktopSend::EVENT, MessageType::VarChanged, 0, changes, connection);
}

void finish_trial(uint8_t status, uint32_t connection)
{
	if (trial.status != TRIAL_ACTIVE)
		return;
	VarChanged changes{ G->frame_no, VAR_CHANGE_DESKTOP };
	for (auto &[var, value] : trial_values) {
		if (value.superseded || var->fval != value.assigned || CurrentTransition.vars.count(var))
			trial.preserved.push_back(DesktopUtf8(var->name.c_str(), var->name.size()));
		else
			desktop_write(var, value.original, changes);
	}
	trial_values.clear();
	trial.status = status;
	trial.frame = G->frame_no;
	if (connection) {
		notify_writes(changes, connection);
		Event event{ EVENT_TRIAL_ENDED, trial.frame };
		DesktopChannelQueueMessage(DesktopSend::EVENT, MessageType::Event, 0, event, connection);
	}
}

void begin_trial(const Inbound &in)
{
	auto &request = in.begin_trial;
	if (trial.status == TRIAL_ACTIVE || G->gReloadConfigPending || held.id || pending_trigger)
		return DesktopChannelQueueError(in.request_id, "BUSY", "variable trial or reload", in.connection);
	if (GetTickCount64() >= in.trial_deadline)
		return DesktopChannelQueueError(in.request_id, "EXPIRED", "trial deadline", in.connection);

	// Resolve the entire batch before the first write. No partial preview is observable.
	for (auto &a : request.vars) {
		auto *var = find_variable(a.name);
		if (!var || (var->flags & VariableFlags::LOCKED) || CurrentTransition.vars.count(var) || OverrideSave.vars.count(var)
				|| !std::isfinite(a.value) || !std::isfinite(var->fval)
				|| !trial_values.emplace(var, TrialValue{ var->fval, a.value }).second) {
			trial_values.clear();
			return DesktopChannelQueueError(in.request_id, "INVALID_VARIABLE", a.name, in.connection);
		}
	}
	trial = { request.id, G->frame_no, TRIAL_ACTIVE };
	trial_connection = in.connection;
	trial_deadline = in.trial_deadline;
	VarChanged changes{ G->frame_no, VAR_CHANGE_DESKTOP };
	for (auto &[var, value] : trial_values)
		desktop_write(var, value.assigned, changes);
	notify_writes(changes, in.connection);
	DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::TrialState, in.request_id, trial, in.connection);
}

void end_trial(const Inbound &in)
{
	if (!trial.id || in.end_trial.id != trial.id)
		return DesktopChannelQueueError(in.request_id, "UNKNOWN_TRIAL", "", in.connection);
	finish_trial(TRIAL_ENDED, in.connection);
	DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::TrialState, in.request_id, trial, in.connection);
}

void set_vars(const Inbound &in)
{
	VarChanged changes{ G->frame_no, VAR_CHANGE_DESKTOP };
	VarsApplied applied;
	applied.frame = G->frame_no;
	for (const Assign &a : in.set_vars.vars) {
		Var v;
		v.name = a.name;
		if (CommandListVariable *var = find_variable(a.name)) {
			// A locked variable is not assigned to from an ini either
			auto preview = trial_values.find(var);
			if (!(var->flags & VariableFlags::LOCKED) && (var->fval != a.value || preview != trial_values.end())) {
				if (preview != trial_values.end())
					preview->second.superseded = true;
				desktop_write(var, a.value, changes);
				if (var->flags & VariableFlags::PERSIST)
					G->user_config_dirty = true;
			}
			v.exists = true;
			v.value = var->fval;
		}
		applied.values.push_back(v);
	}
	notify_writes(changes, in.connection);
	DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::VarsApplied, in.request_id, applied, in.connection);
}

uint32_t clamp_window(uint32_t window_frames)
{
	if (window_frames == 0)
		return DEFAULT_ACTIVE_WINDOW;
	return min(window_frames, MAX_ACTIVE_WINDOW);
}

void rebuild_watched_vars()
{
	watched_vars.clear();
	watch_built_generation = config_generation;
	if (watch_mode == WATCH_OFF && !additional_watch)
		return;
	std::unordered_map<CommandListVariable*, bool> seen;
	auto add_var = [&](CommandListVariable *var, const std::string &name) {
		if (!var || !seen.emplace(var, true).second)
			return;
		watched_vars.push_back({ var, name, var->fval });
	};
	if (watch_mode == WATCH_KEY_BOUND || additional_watch) {
		std::vector<std::shared_ptr<KeyOverrideBase>> listeners;
		AcquireSRWLockShared(&state_lock);
		listeners.reserve(key_binding_entries.size());
		for (const auto &entry : key_binding_entries) {
			if (entry.listener)
				listeners.push_back(entry.listener);
		}
		ReleaseSRWLockShared(&state_lock);
		std::vector<CommandListVariable*> vars;
		for (const auto &listener : listeners) {
			vars.clear();
			listener->CollectVars(vars);
			for (CommandListVariable *var : vars) {
				if (var)
					add_var(var, DesktopUtf8(var->name.c_str(), var->name.size()));
			}
		}
	}
	if (watch_mode == WATCH_EXPLICIT) {
		for (const std::string &name : watch_explicit_names) {
			if (CommandListVariable *var = find_variable(name))
				add_var(var, name);
		}
	}
	for (const std::string &name : additional_names)
		add_var(find_variable(name), name);
}

void check_watched_vars(uint32_t connection)
{
	if (!connection || (watch_mode == WATCH_OFF && !additional_watch))
		return;
	if (config_generation != watch_built_generation) {
		rebuild_watched_vars();
		return;
	}
	if (watched_vars.empty())
		return;
	VarChanged key_msg;
	key_msg.frame = G->frame_no;
	key_msg.source = VAR_CHANGE_KEY;
	VarChanged script_msg;
	script_msg.frame = G->frame_no;
	script_msg.source = VAR_CHANGE_SCRIPT;
	for (WatchedVarEntry &entry : watched_vars) {
		if (!entry.var)
			continue;
		float current = entry.var->fval;
		if (current == entry.last_value || (std::isnan(current) && std::isnan(entry.last_value)))
			continue;
		auto tr = CurrentTransition.vars.find(entry.var);
		if (tr != CurrentTransition.vars.end() && tr->second.time > 0)
			continue;
		VarChange change;
		change.name = entry.name;
		change.old_value = entry.last_value;
		change.new_value = current;
		entry.last_value = current;

		auto key = completed_key_transitions.find(entry.var);
		if (key != completed_key_transitions.end()) {
			change.ini_path = key->second->ini_path;
			change.key_section = key->second->section;
			const auto &cycle_maxima = key->second->cycle_maxima;
			if (auto maximum = cycle_maxima.find(entry.var); maximum != cycle_maxima.end()) {
				change.has_cycle_max = true;
				change.cycle_max = maximum->second;
			}
			key_msg.changes.push_back(std::move(change));
		} else {
			script_msg.changes.push_back(std::move(change));
		}
	}
	if (!key_msg.changes.empty())
		DesktopChannelQueueMessage(DesktopSend::EVENT, MessageType::VarChanged, 0, key_msg, connection);
	if (!script_msg.changes.empty())
		DesktopChannelQueueMessage(DesktopSend::EVENT, MessageType::VarChanged, 0, script_msg, connection);
}

void get_active_mods(const Inbound &in)
{
	ActiveModsReply reply;
	reply.frame = G->frame_no;
	uint32_t window = clamp_window(in.get_active_mods.window_frames);
	uint64_t min_frame = reply.frame > window ? reply.frame - window : 0;

	auto table = active_table.load();
	if (table) {
		for (size_t i = 0; i < table->count; i++) {
			uint64_t last = table->last_frame[i].load(std::memory_order_relaxed);
			if (last == 0 || last < min_frame)
				continue;
			ActiveMod item;
			item.ini_path = table->ini_paths[i];
			item.last_frame = last;
			item.hit_count = table->hit_count[i].load(std::memory_order_relaxed);
			reply.mods.push_back(std::move(item));
		}
		std::sort(reply.mods.begin(), reply.mods.end(), [](const ActiveMod &a, const ActiveMod &b) {
			if (a.last_frame != b.last_frame)
				return a.last_frame > b.last_frame;
			return a.ini_path < b.ini_path;
		});

		AcquireSRWLockShared(&conflict_lock);
		for (const auto &kv : active_conflicts) {
			if (kv.second.last_frame == 0 || kv.second.last_frame < min_frame)
				continue;
			ActiveConflict c;
			c.kind = kv.first.kind;
			c.hash = kv.first.hash;
			c.last_frame = kv.second.last_frame;
			for (uint32_t id : kv.second.ini_ids) {
				if (id > 0 && id <= table->count)
					c.ini_paths.push_back(table->ini_paths[id - 1]);
			}
			if (c.ini_paths.size() >= 2)
				reply.conflicts.push_back(std::move(c));
		}
		ReleaseSRWLockShared(&conflict_lock);
	}
	DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::ActiveModsReply, in.request_id, reply, in.connection);
}

void get_key_bindings(HackerDevice *device, const Inbound &in)
{
	SweepBindingsReply reply;
	bool extended = in.type != MessageType::GetKeyBindings;
	reply.frame = G->frame_no;
	bool active_only = in.get_key_bindings.active_only;
	uint32_t window = clamp_window(in.get_key_bindings.window_frames);
	uint64_t min_frame = reply.frame > window ? reply.frame - window : 0;

	auto table = active_table.load();
	std::vector<KeyBindingEntry> snapshot;
	AcquireSRWLockShared(&state_lock);
	snapshot = key_binding_entries;
	ReleaseSRWLockShared(&state_lock);

	size_t approx_bytes = HEADER_SIZE + 10;
	for (const KeyBindingEntry &entry : snapshot) {
		if (!entry.listener)
			continue;
		bool ini_active = false;
		if (table && entry.ini_id > 0 && entry.ini_id <= table->count) {
			uint64_t last = table->last_frame[entry.ini_id - 1].load(std::memory_order_relaxed);
			ini_active = last != 0 && last >= min_frame;
		}
		auto info = entry.listener->DescribeForDesktop(device);
		if (active_only && !ini_active && !info.condition_met)
			continue;

		KeyBinding out;
		if (extended) {
			out.id = (config_generation << 32) | (&entry - snapshot.data() + 1);
			out.transitioning = transitioning(*entry.listener);
		}
		out.section = entry.section;
		out.ini_path = entry.ini_path;
		out.kind = entry.kind;
		out.active = info.active;
		out.condition_met = info.condition_met;
		out.conditional = info.conditional;
		out.toggle_locked = entry.lock_dirs && DesktopToggleLocked(*entry.lock_dirs);
		out.keys = entry.keys;
		out.back_keys = entry.back_keys;
		if (out.keys.size() > 255)
			out.keys.resize(255);
		if (out.back_keys.size() > 255)
			out.back_keys.resize(255);
		out.current_index = info.current_index;
		auto &var_infos = info.vars;
		for (size_t i = 0; i < var_infos.size() && i < 255; i++) {
			KeyBindingVar kv;
			kv.name = DesktopUtf8(var_infos[i].name.c_str(), var_infos[i].name.size());
			kv.current_value = var_infos[i].current_value;
			kv.cycle_values = std::move(var_infos[i].cycle_values);
			if (kv.cycle_values.size() > 1024)
				kv.cycle_values.resize(1024);
			out.vars.push_back(std::move(kv));
		}

		size_t item_bytes = 32 + out.section.size() + out.ini_path.size();
		for (const auto &k : out.keys) item_bytes += 2 + k.size();
		for (const auto &k : out.back_keys) item_bytes += 2 + k.size();
		for (const auto &v : out.vars) item_bytes += 8 + v.name.size() + v.cycle_values.size() * 4;
		if (approx_bytes + item_bytes > MAX_FRAME_SIZE - 4096 || reply.bindings.size() >= UINT16_MAX)
			break;
		approx_bytes += item_bytes;
		reply.bindings.push_back(std::move(out));
	}
	if (in.type == MessageType::GetSweepBindings)
		DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::SweepBindingsReply, in.request_id, reply, in.connection);
	else if (extended)
		DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::TriggerBindingsReply, in.request_id, static_cast<TriggerBindingsReply&>(reply), in.connection);
	else
		DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::KeyBindingsReply, in.request_id, static_cast<KeyBindingsReply&>(reply), in.connection);
}

void handle_watch_vars(const Inbound &in)
{
	check_watched_vars(in.connection);
	if (in.watch_vars.mode == WATCH_ADDITIONAL || in.watch_vars.mode == WATCH_CLEAR_ADDITIONAL) {
		additional_watch = in.watch_vars.mode == WATCH_ADDITIONAL;
		additional_names = in.watch_vars.names;
	} else {
		watch_mode = in.watch_vars.mode;
		watch_explicit_names = in.watch_vars.names;
	}
	completed_key_transitions.clear();
	rebuild_watched_vars();
	WatchVarsReply reply;
	reply.mode = in.watch_vars.mode;
	reply.watched_count = (uint32_t)watched_vars.size();
	DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::WatchVarsReply, in.request_id, reply, in.connection);
}

void handle_reload_config(const Inbound &in)
{
	G->gWipeUserConfig = !!(in.reload_config.flags & RELOAD_FLAG_WIPE_USER_CONFIG);
	G->gReloadConfigPending = true;
	ReloadQueued reply;
	reply.frame = G->frame_no;
	DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::ReloadQueued, in.request_id, reply, in.connection);
}

void copy_diagnostics(DiagnosticsReply &reply, size_t limit)
{
	reply.reload_frame = diagnostics_reload_frame;
	reply.load_duration_ms = diagnostics_load_duration_ms;
	reply.loaded_inis = diagnostics_loaded_inis;
	size_t approx_bytes = HEADER_SIZE + 18;
	for (const Diagnostic &d : diagnostics_list) {
		size_t item_bytes = 11 + d.ini_path.size() + d.section.size() + d.message.size();
		if (approx_bytes + item_bytes > limit)
			break;
		approx_bytes += item_bytes;
		reply.diagnostics.push_back(d);
	}
}

void get_diagnostics(const Inbound &in)
{
	DiagnosticsReply reply;
	AcquireSRWLockShared(&state_lock);
	copy_diagnostics(reply, MAX_FRAME_SIZE - 4096);
	ReleaseSRWLockShared(&state_lock);
	DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::DiagnosticsReply, in.request_id, reply, in.connection);
}

std::optional<DirectoryId> directory_id(const std::wstring &relative)
{
	if (migoto_directory().empty())
		return {};
	auto path = long_path_for_open(migoto_directory() + relative);
	HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
		FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (handle == INVALID_HANDLE_VALUE)
		return {};
	FILE_ID_INFO info;
	bool ok = GetFileInformationByHandleEx(handle, FileIdInfo, &info, sizeof(info));
	CloseHandle(handle);
	if (!ok)
		return {};
	return DirectoryId{ info.VolumeSerialNumber, std::to_array(info.FileId.Identifier) };
}

std::wstring disabled_directory(const std::wstring &path, const DirectoryId &id)
{
	// Desktop can disable either the mod itself or a containing group.
	for (size_t end = path.size(); end != std::wstring::npos; ) {
		end = path.rfind(L'\\', end - 1);
		for (const auto *prefix : { L"DISABLED ", L"DISABLED_" }) {
			auto candidate = path;
			candidate.insert(end == std::wstring::npos ? 0 : end + 1, prefix);
			if (directory_id(candidate) == id)
				return candidate;
		}
	}
	return {};
}

void reconcile_toggle_locks()
{
	auto current = locked_directories.load();
	if (!current)
		return;

	std::map<std::wstring, DirectoryId, DirectoryLess> disabled;
	std::unordered_map<DirectoryId, const std::wstring *, DirectoryIdHash> moved;
	std::vector<std::optional<DirectoryId>> observed;
	observed.reserve(current->paths.size());
	bool update_identity = false;
	for (const auto &[path, lock] : current->paths) {
		auto id = directory_id(path);
		observed.push_back(id);
		if (id == lock.id)
			continue;
		if (id)
			update_identity = true;
		if (!lock.id)
			continue;
		if (!id) {
			auto candidate = disabled_directory(path, *lock.id);
			if (!candidate.empty()) {
				disabled.emplace(std::move(candidate), *lock.id);
				continue;
			}
		}
		moved.emplace(*lock.id, nullptr);
	}

	// Custom include rules may still load bindings under a DISABLED folder.
	if (!disabled.empty()) {
		for (const auto &entry : key_binding_entries) {
			if (!entry.lock_dirs)
				continue;
			for (const auto &path : *entry.lock_dirs) {
				auto it = disabled.find(path);
				if (it != disabled.end())
					moved.emplace(it->second, nullptr);
			}
		}
	}
	if (moved.empty() && !update_identity)
		return;

	if (!moved.empty()) {
		std::unordered_set<std::wstring_view> seen;
		for (const auto &entry : key_binding_entries) {
			if (!entry.lock_dirs)
				continue;
			for (const auto &path : *entry.lock_dirs) {
				if (!seen.insert(path).second)
					continue;
				auto id = directory_id(path);
				if (!id)
					continue;
				auto match = moved.find(*id);
				if (match == moved.end())
					continue;
				auto previous = match->second;
				if (!previous)
					match->second = &path;
				else if (DirectoryLess{}(*previous, path) || DirectoryLess{}(path, *previous))
					moved.erase(match);
			}
		}
	}

	auto next = std::make_shared<LockedDirectories>();
	size_t index = 0;
	for (const auto &[path, lock] : current->paths) {
		const auto &id = observed[index++];
		auto match = lock.id ? moved.find(*lock.id) : moved.end();
		const auto *destination = match == moved.end() ? nullptr : match->second;
		// An absent mod can be disabled for several reloads. Keep its identity.
		auto [it, inserted] = next->paths.try_emplace(destination ? *destination : path,
			destination ? LockedDirectory{ DesktopUtf8(destination->c_str()), lock.id }
			            : LockedDirectory{ lock.utf8, id ? id : lock.id });
		if (!inserted)
			continue;
		size_t length = it->second.utf8.size();
		next->reply_size += 2 + length;
		if (!length || length > UINT16_MAX || next->reply_size > MAX_FRAME_SIZE) {
			LogInfo("Desktop channel: relocated toggle locks exceed protocol limits\n");
			return;
		}
	}
	locked_directories.store(std::move(next));
}

void get_toggle_locks(const Inbound &in)
{
	ToggleLocks reply;
	if (auto current = locked_directories.load()) {
		reply.directories.reserve(current->paths.size());
		for (const auto &path : current->paths)
			reply.directories.push_back(path.second.utf8);
	}
	DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::ToggleLocks, in.request_id, reply, in.connection);
}

void set_toggle_lock(const Inbound &in)
{
	const auto &request = in.set_toggle_lock;
	const auto &path = request.directory;
	if (path.empty() || path.find_first_of(":/") != std::string::npos || path.find('\0') != std::string::npos) {
		DesktopChannelQueueError(in.request_id, "INVALID_DIRECTORY", "", in.connection);
		return;
	}
	for (size_t start = 0; ; ) {
		size_t separator = path.find('\\', start);
		size_t length = separator == std::string::npos ? std::string_view::npos : separator - start;
		std::string_view component = std::string_view(path).substr(start, length);
		if (component.empty() || component == "." || component == "..") {
			DesktopChannelQueueError(in.request_id, "INVALID_DIRECTORY", "", in.connection);
			return;
		}
		if (separator == std::string::npos)
			break;
		start = separator + 1;
	}

	const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), (int)path.size(), NULL, 0);
	if (!size) {
		DesktopChannelQueueError(in.request_id, "INVALID_DIRECTORY", "", in.connection);
		return;
	}
	std::wstring directory(size, L'\0');
	MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(), (int)path.size(), directory.data(), size);
	auto current = locked_directories.load();
	const bool locked = current && current->paths.find(directory) != current->paths.end();
	if (locked != request.locked) {
		auto next = current ? std::make_shared<LockedDirectories>(*current) : std::make_shared<LockedDirectories>();
		if (request.locked) {
			next->reply_size += 2 + path.size();
			if (next->reply_size > MAX_FRAME_SIZE || next->paths.size() == UINT16_MAX) {
				DesktopChannelQueueError(in.request_id, "RESPONSE_TOO_LARGE", "toggle locks", in.connection);
				return;
			}
			auto id = directory_id(directory);
			next->paths.emplace(std::move(directory), LockedDirectory{ path, id });
		} else {
			auto found = next->paths.find(directory);
			next->reply_size -= 2 + found->second.utf8.size();
			next->paths.erase(found);
		}
		std::shared_ptr<const LockedDirectories> snapshot;
		if (!next->paths.empty())
			snapshot = std::move(next);
		locked_directories.store(std::move(snapshot));
	}
	ToggleLockApplied reply = request;
	DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::ToggleLockApplied, in.request_id, reply, in.connection);
}

// ----------------------------------------------------------- the pipe thread

HANDLE read_event, write_event, connect_event;

bool write_frame(const std::vector<uint8_t> &frame)
{
	OVERLAPPED ov = {};
	DWORD written = 0;

	ov.hEvent = write_event;
	if (!WriteFile(pipe, frame.data(), (DWORD)frame.size(), NULL, &ov) && GetLastError() != ERROR_IO_PENDING)
		return false;
	// A client that stops reading costs the connection, not this thread
	if (WaitForSingleObject(write_event, WRITE_TIMEOUT_MS) != WAIT_OBJECT_0) {
		CancelIoEx(pipe, &ov);
		GetOverlappedResult(pipe, &ov, &written, TRUE);
		return false;
	}
	return GetOverlappedResult(pipe, &ov, &written, FALSE) && written == frame.size();
}

template <class M> bool write_message(MessageType type, uint32_t request_id, M &message)
{
	std::vector<uint8_t> frame;
	return EncodeFrame(type, request_id, message, &frame) && write_frame(frame);
}

bool write_error(uint32_t request_id, const char *code, const std::string &detail)
{
	Error e;
	e.code = code;
	e.detail = detail;
	return write_message(MessageType::Error, request_id, e);
}

bool queue_inbound(Inbound &&in, uint32_t *superseded)
{
	bool queued = false;
	AcquireSRWLockExclusive(&queue_lock);
	if (in.connection == queue_connection) {
		if (in.type == MessageType::OverlaySetTexture || in.type == MessageType::OverlayCapture) {
			// Present may stop for longer than the client's request timeout.
			auto pending = std::find_if(inbound.begin(), inbound.end(),
				[&](const Inbound &entry) { return entry.type == in.type; });
			if (pending != inbound.end()) {
				*superseded = pending->request_id;
				inbound.erase(pending);
				reserved_replies--;
			}
		}
		if (inbound.size() < MAX_INBOUND && reserved_replies < MAX_REPLIES) {
			inbound.push_back(std::move(in));
			reserved_replies++;
			queued = true;
		}
	}
	ReleaseSRWLockExclusive(&queue_lock);
	return queued;
}

template <class M> bool decode(const FrameHeader &h, const uint8_t *payload, M *m)
{
	return DecodePayload(payload, h.payload_size, m);
}

// False closes the connection
bool handle_frame(uint32_t connection, const FrameHeader &h, const uint8_t *payload, bool *hello_done)
{
	MessageType type = (MessageType)h.type;

	if (!*hello_done) {
		Hello hello;
		if (type != MessageType::Hello)
			return write_error(h.request_id, "NOT_READY", "");
		if (!decode(h, payload, &hello)) {
			write_error(h.request_id, "MALFORMED", "Hello");
			return false;
		}
		uint16_t version = min(hello.max_version, VERSION);
		if (hello.min_version > VERSION || hello.max_version < VERSION) {
			write_error(h.request_id, "UNSUPPORTED_VERSION", std::to_string(VERSION) + "-" + std::to_string(VERSION));
			return false;
		}
		HelloReply reply = hello_info;
		reply.version = version;
		if (!write_message(MessageType::HelloReply, h.request_id, reply))
			return false;
		OverlaySurface surface;
		if ((hello_info.capabilities & CAPABILITY_OVERLAY) && DesktopOverlaySurface(&surface)
				&& !write_message(MessageType::OverlaySurface, 0, surface))
			return false;
		LogInfo("Desktop channel: %s connected\n", hello.client.c_str());
		*hello_done = true;
		return true;
	}

	Inbound in = {};
	in.connection = connection;
	in.type = type;
	in.request_id = h.request_id;

	switch (type) {
	case MessageType::ShaderCancelRequest: {
		ShaderCancelRequest cancel;
		if (!decode(h, payload, &cancel) || !cancel.target)
			return write_error(h.request_id, "MALFORMED", "ShaderCancelRequest");
		DesktopShaders::CancelRequest(cancel.target);
		return true;
	}
	case MessageType::ShaderAnalysis:
	case MessageType::ShaderQuery:
	case MessageType::ShaderCompare:
	case MessageType::ShaderRule:
	case MessageType::ShaderArtifact: {
		AcquireSRWLockExclusive(&queue_lock);
		const bool accepted = reserved_replies < MAX_REPLIES;
		if (accepted)
			++reserved_replies;
		ReleaseSRWLockExclusive(&queue_lock);
		if (accepted) {
			if (DesktopShaders::Submit(connection, h, payload, [](uint32_t id, std::vector<uint8_t> frame) {
				AcquireSRWLockExclusive(&queue_lock);
				if (id == queue_connection)
					out_queue.push_back({DesktopSend::REPLY, std::move(frame), RANK_NONE});
				ReleaseSRWLockExclusive(&queue_lock);
				SetEvent(wake_event);
			}))
				return true;
			AcquireSRWLockExclusive(&queue_lock);
			--reserved_replies;
			ReleaseSRWLockExclusive(&queue_lock);
		}
		return write_error(h.request_id, "BUSY", "ShaderAnalysis");
	}
	case MessageType::Ping: {
		Ping ping;
		if (!decode(h, payload, &ping)) {
			write_error(h.request_id, "MALFORMED", "Ping");
			return false;
		}
		Pong pong;
		pong.nonce = ping.nonce;
		return write_message(MessageType::Pong, h.request_id, pong);
	}
	case MessageType::GetVars:
		if (!decode(h, payload, &in.get_vars)) {
			write_error(h.request_id, "MALFORMED", "GetVars");
			return false;
		}
		// VarsReply adds an exists byte and f32 to each requested name.
		if (HEADER_SIZE + h.payload_size + in.get_vars.names.size() * 5 > MAX_FRAME_SIZE)
			return write_error(h.request_id, "RESPONSE_TOO_LARGE", "request fewer variables");
		break;
	case MessageType::SetVars:
		if (!decode(h, payload, &in.set_vars)) {
			write_error(h.request_id, "MALFORMED", "SetVars");
			return false;
		}
		// VarsApplied adds a frame number and an exists byte per assignment.
		if (HEADER_SIZE + h.payload_size + 8 + in.set_vars.vars.size() > MAX_FRAME_SIZE)
			return write_error(h.request_id, "RESPONSE_TOO_LARGE", "request fewer variables");
		break;
	case MessageType::BeginTrial: {
		auto &trial_request = in.begin_trial;
		if (!decode(h, payload, &trial_request) || !trial_request.id || trial_request.vars.empty()
				|| trial_request.vars.size() > 128 || trial_request.duration_ms < 100 || trial_request.duration_ms > 300000
				|| std::any_of(trial_request.vars.begin(), trial_request.vars.end(),
					[](const Assign &a) { return a.name.empty() || a.name.size() > 1024; }))
			return write_error(h.request_id, "MALFORMED", "BeginTrial");
		in.trial_deadline = GetTickCount64() + trial_request.duration_ms;
		break;
	}
	case MessageType::EndTrial:
		if (!decode(h, payload, &in.end_trial))
			return write_error(h.request_id, "MALFORMED", "EndTrial");
		break;
	case MessageType::Hunt:
		if (!decode(h, payload, &in.hunt) || in.hunt.action > HUNT_CLEAR || in.hunt.kind > HUNT_RT
				|| in.hunt.limit > 256 || (in.hunt.action != HUNT_QUERY && !in.hunt.id))
			return write_error(h.request_id, "MALFORMED", "Hunt");
		in.control_deadline = GetTickCount64() + 7000;
		break;
	case MessageType::RenderDiagnostics:
		if (!decode(h, payload, &in.diagnostics) || !in.diagnostics.id || in.diagnostics.action > DIAG_CANCEL)
			return write_error(h.request_id, "MALFORMED", "RenderDiagnostics");
		in.control_deadline = GetTickCount64() + 7000;
		break;
	case MessageType::Profile:
		if (!decode(h, payload, &in.profile) || in.profile.action > PROFILE_CANCEL
				|| !in.profile.id || in.profile.limit > 512)
			return write_error(h.request_id, "MALFORMED", "Profile");
		in.control_deadline = GetTickCount64() + 7000;
		break;
	case MessageType::Analyse:
		if (!decode(h, payload, &in.analyse) || in.analyse.action > ANALYSIS_CANCEL
				|| (in.analyse.action != ANALYSIS_QUERY && !in.analyse.id))
			return write_error(h.request_id, "MALFORMED", "Analyse");
		in.control_deadline = GetTickCount64() + 7000;
		break;
	case MessageType::GetToggleLocks: {
		GetToggleLocks request;
		if (!decode(h, payload, &request)) {
			write_error(h.request_id, "MALFORMED", "GetToggleLocks");
			return false;
		}
		break;
	}
	case MessageType::SetToggleLock:
		if (!decode(h, payload, &in.set_toggle_lock)) {
			write_error(h.request_id, "MALFORMED", "SetToggleLock");
			return false;
		}
		break;
	case MessageType::GetActiveMods:
		if (!decode(h, payload, &in.get_active_mods)) {
			write_error(h.request_id, "MALFORMED", "GetActiveMods");
			return false;
		}
		break;
	case MessageType::TriggerBinding:
		if (!decode(h, payload, &in.trigger) || !in.trigger.operation || !in.trigger.id
				|| (in.trigger.action == BINDING_HOLD ? !in.trigger.hold_ms || in.trigger.hold_ms > 5000 : in.trigger.hold_ms != 0))
			return write_error(h.request_id, "MALFORMED", "TriggerBinding");
		in.control_deadline = GetTickCount64() + 7000;
		break;
	case MessageType::GetSweepBindings:
	case MessageType::GetTriggerBindings:
	case MessageType::GetKeyBindings:
		if (!decode(h, payload, &in.get_key_bindings)) {
			write_error(h.request_id, "MALFORMED", "GetKeyBindings");
			return false;
		}
		break;
	case MessageType::WatchVars:
		if (!decode(h, payload, &in.watch_vars) || in.watch_vars.mode > WATCH_CLEAR_ADDITIONAL
				|| (in.watch_vars.mode == WATCH_ADDITIONAL && (in.watch_vars.names.size() > 512
					|| std::any_of(in.watch_vars.names.begin(), in.watch_vars.names.end(),
						[](const std::string &name) { return name.empty() || name.size() > 1024; })))
				|| (in.watch_vars.mode == WATCH_CLEAR_ADDITIONAL && !in.watch_vars.names.empty())) {
			write_error(h.request_id, "MALFORMED", "WatchVars");
			return false;
		}
		break;
	case MessageType::ReloadConfig:
		if (!decode(h, payload, &in.reload_config)) {
			write_error(h.request_id, "MALFORMED", "ReloadConfig");
			return false;
		}
		break;
	case MessageType::GetDiagnostics: {
		GetDiagnostics request;
		if (!decode(h, payload, &request)) {
			write_error(h.request_id, "MALFORMED", "GetDiagnostics");
			return false;
		}
		break;
	}
	case MessageType::PickArm:
		return write_error(h.request_id, "UNSUPPORTED", "picking is not available");
	case MessageType::OverlaySetTexture:
		if (!decode(h, payload, &in.set_texture) || in.set_texture.kind > OVERLAY_SECTION) {
			write_error(h.request_id, "MALFORMED", "OverlaySetTexture");
			return false;
		}
		if (!(hello_info.capabilities & CAPABILITY_OVERLAY))
			return write_error(h.request_id, "UNSUPPORTED", "the overlay needs D3D11");
		break;
	case MessageType::OverlayFrame: {
		OverlayFrame frame;
		if (!decode(h, payload, &frame)) {
			write_error(h.request_id, "MALFORMED", "OverlayFrame");
			return false;
		}
		// No reply, not even an error
		if (hello_info.capabilities & CAPABILITY_OVERLAY)
			DesktopOverlayNoteFrame(frame.seq);
		return true;
	}
	case MessageType::OverlayCapture:
		if (!decode(h, payload, &in.capture)) {
			write_error(h.request_id, "MALFORMED", "OverlayCapture");
			return false;
		}
		if (!(hello_info.capabilities & CAPABILITY_OVERLAY))
			return write_error(h.request_id, "UNSUPPORTED", "the overlay needs D3D11");
		break;
	default:
		// Pong, Error, and types of later revisions
		return true;
	}
	uint32_t superseded = 0;
	if (!queue_inbound(std::move(in), &superseded))
		return write_error(h.request_id, "BUSY", "");
	return !superseded || write_error(superseded, "SUPERSEDED", "newer overlay state queued");
}

bool handle_input(uint32_t connection, std::vector<uint8_t> &input, bool *hello_done)
{
	size_t used = 0;
	bool keep = true;

	while (keep && input.size() - used >= HEADER_SIZE) {
		FrameHeader h;
		if (!ParseHeader(input.data() + used, &h)) {
			write_error(0, "MALFORMED", "frame header");
			return false;
		}
		if (input.size() - used - HEADER_SIZE < h.payload_size)
			break;
		keep = handle_frame(connection, h, input.data() + used + HEADER_SIZE, hello_done);
		used += HEADER_SIZE + h.payload_size;
	}
	input.erase(input.begin(), input.begin() + used);
	return keep;
}

// Sends what the render thread queued. Before the handshake there is nothing
// the client asked for, and nothing it would accept, so it is dropped.
bool send_queued(bool hello_done)
{
	std::deque<Queued> out;

	AcquireSRWLockExclusive(&queue_lock);
	reserved_replies -= out_queue.size() - queued_events - queued_inputs;
	bool overflow = std::exchange(lost_events, false);
	queued_events = 0;
	queued_inputs = 0;
	out.swap(out_queue);
	ReleaseSRWLockExclusive(&queue_lock);

	if (!hello_done)
		return true;
	if (overflow) {
		Event e{ EVENT_QUEUE_OVERFLOW, 0 };
		if (!write_message(MessageType::Event, 0, e))
			return false;
	}
	for (auto &q : out) {
		if (!write_frame(q.frame))
			return false;
	}
	return true;
}

void clear_queues(uint32_t connection)
{
	AcquireSRWLockExclusive(&queue_lock);
	inbound.clear();
	out_queue.clear();
	lost_events = false;
	queued_events = 0;
	queued_inputs = 0;
	reserved_replies = 0;
	queue_connection = connection;
	input_connection = 0;
	ReleaseSRWLockExclusive(&queue_lock);
}

void serve_connection(uint32_t connection)
{
	std::vector<uint8_t> input;
	static uint8_t chunk[PIPE_BUFFER];
	OVERLAPPED ov = {};
	bool hello_done = false, reading = false, refused = false;
	DWORD n;

	clear_queues(connection);
	connection_id = connection;
	ov.hEvent = read_event;

	for (;;) {
		if (!reading) {
			if (!ReadFile(pipe, chunk, sizeof(chunk), NULL, &ov) && GetLastError() != ERROR_IO_PENDING)
				break;
			reading = true;
		}
		HANDLE handles[2] = { read_event, wake_event };
		DWORD w = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
		if (w == WAIT_OBJECT_0) {
			reading = false;
			if (!GetOverlappedResult(pipe, &ov, &n, FALSE))
				break;
			input.insert(input.end(), chunk, chunk + n);
			if (!handle_input(connection, input, &hello_done)) {
				refused = true;
				break;
			}
		} else if (w == WAIT_OBJECT_0 + 1) {
			if (!send_queued(hello_done))
				break;
		} else {
			break;
		}
	}

	connection_id = 0;
	DesktopDiagnostics::Disconnect();
	DesktopShaders::Disconnect();
	// DisconnectNamedPipe drops what the client has not read yet, so the
	// Error that closed the connection waits up to a second for the client
	// to read it and close its end
	DWORD until = GetTickCount() + 1000;
	while (refused) {
		if (!reading) {
			if (!ReadFile(pipe, chunk, sizeof(chunk), NULL, &ov) && GetLastError() != ERROR_IO_PENDING)
				break;
			reading = true;
		}
		DWORD left = until - GetTickCount();
		if ((int)left <= 0 || WaitForSingleObject(read_event, left) != WAIT_OBJECT_0)
			break;
		reading = false;
		if (!GetOverlappedResult(pipe, &ov, &n, FALSE))
			break;
	}
	if (reading) {
		CancelIoEx(pipe, &ov);
		GetOverlappedResult(pipe, &ov, &n, TRUE);
	}
	clear_queues(0);
	LogInfo("Desktop channel: client disconnected\n");
}

// Read and write for the user the game runs as, at medium integrity, so that
// a desktop that is not elevated reaches a game that is
bool make_security(SECURITY_ATTRIBUTES *sa)
{
	HANDLE token;
	BYTE buffer[256];
	DWORD size;
	wchar_t *sid = NULL;
	bool ok = false;

	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
		return false;
	if (GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &size)
			&& ConvertSidToStringSidW(((TOKEN_USER*)buffer)->User.Sid, &sid)) {
		std::wstring sddl = L"D:P(A;;GRGW;;;" + std::wstring(sid) + L")S:(ML;;NW;;;ME)";
		ok = !!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
				&sa->lpSecurityDescriptor, NULL);
		LocalFree(sid);
	}
	CloseHandle(token);
	sa->nLength = sizeof(*sa);
	sa->bInheritHandle = FALSE;
	return ok;
}

DWORD WINAPI serve(LPVOID)
{
	SECURITY_ATTRIBUTES sa = {};
	wchar_t name[64];
	uint32_t connection = 0;

	if (!make_security(&sa)) {
		LogInfo("Desktop channel: no security descriptor for the pipe: %lu\n", GetLastError());
		return 0;
	}
	_snwprintf_s(name, _TRUNCATE, L"\\\\.\\pipe\\nahida-migoto-%lu", GetCurrentProcessId());
	// FILE_FLAG_FIRST_PIPE_INSTANCE: a pipe of this name some other process
	// made first is not ours to serve
	pipe = CreateNamedPipeW(name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
			PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
			1, PIPE_BUFFER, PIPE_BUFFER, 0, &sa);
	LocalFree(sa.lpSecurityDescriptor);
	if (pipe == INVALID_HANDLE_VALUE) {
		LogInfo("Desktop channel: cannot create %S: %lu\n", name, GetLastError());
		return 0;
	}
	LogInfo("Desktop channel: listening on %S\n", name);

	for (;;) {
		OVERLAPPED ov = {};
		DWORD n;
		ov.hEvent = connect_event;
		BOOL ok = ConnectNamedPipe(pipe, &ov);
		DWORD err = ok ? ERROR_SUCCESS : GetLastError();
		if (err == ERROR_IO_PENDING) {
			WaitForSingleObject(connect_event, INFINITE);
			ok = GetOverlappedResult(pipe, &ov, &n, FALSE);
			err = ok ? ERROR_SUCCESS : GetLastError();
		}
		if (err == ERROR_SUCCESS || err == ERROR_PIPE_CONNECTED)
			serve_connection(++connection);
		else
			Sleep(100);
		DisconnectNamedPipe(pipe);
	}
}

void start(uint8_t render_api)
{
	HMODULE self;

	started = true;
	started_api = render_api;

	hello_info.dll_version = VERSION_TAG_STR;
	hello_info.pid = GetCurrentProcessId();
	std::wstring exe(MAX_PATH, L'\0');
	exe.resize(GetModuleFileNameW(NULL, &exe[0], MAX_PATH));
	hello_info.exe_path = DesktopUtf8(exe.c_str());
	const auto &directory = migoto_directory();
	hello_info.importer_folder = DesktopUtf8(directory.c_str(), directory.empty() ? 0 : directory.size() - 1);
	hello_info.render_api = render_api;
	hello_info.capabilities = CAPABILITY_VARS | CAPABILITY_TOGGLE_LOCK | CAPABILITY_ACTIVE_MODS
		| CAPABILITY_KEY_BINDINGS | CAPABILITY_RELOAD | CAPABILITY_TRIAL | CAPABILITY_SHARED_WATCH
		| CAPABILITY_TRIGGER_BINDING | CAPABILITY_SWEEP_BINDINGS | CAPABILITY_BINDING_RESULT
		| CAPABILITY_HUNTING | CAPABILITY_ANALYSIS | CAPABILITY_PROFILE | CAPABILITY_SHADER_ANALYSIS
		| (render_api == RENDER_D3D12 ? CAPABILITY_RENDER_DIAGNOSTICS : 0)
		| CAPABILITY_LOD_DIAGNOSTICS
		| (render_api == RENDER_D3D11 ? CAPABILITY_OVERLAY : 0);

	wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
	read_event = CreateEventW(NULL, TRUE, FALSE, NULL);
	write_event = CreateEventW(NULL, TRUE, FALSE, NULL);
	connect_event = CreateEventW(NULL, TRUE, FALSE, NULL);
	if (!wake_event || !read_event || !write_event || !connect_event) {
		LogInfo("Desktop channel: CreateEvent failed: %lu\n", GetLastError());
		return;
	}
	// The thread runs until the process ends and is never waited for, so
	// the DLL must not be unloaded under it
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&serve, &self);
	HANDLE thread = CreateThread(NULL, 0, serve, NULL, 0, NULL);
	if (thread)
		CloseHandle(thread);
	else
		LogInfo("Desktop channel: CreateThread failed: %lu\n", GetLastError());
}

} // namespace

std::string DesktopUtf8(const wchar_t *text, size_t length)
{
	if (length == (size_t)-1)
		length = wcslen(text);
	// Well inside the wire limit for a string, cut at a whole character
	if (length > 16384) {
		length = 16384;
		if (IS_HIGH_SURROGATE(text[length - 1]))
			length--;
	}
	int n = WideCharToMultiByte(CP_UTF8, 0, text, (int)length, NULL, 0, NULL, NULL);
	std::string out(n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, text, (int)length, &out[0], n, NULL, NULL);
	return out;
}

void ParseDesktopSection()
{
	static bool loaded;
	bool channel;

	LogInfo("[Desktop]\n");
	channel = GetIniBool(L"Desktop", L"channel", false, NULL);
	// The pipe thread runs until the process ends once it has started
	if (!loaded)
		desktop_channel_enabled = channel;
	else if (channel != desktop_channel_enabled)
		LogOverlay(LOG_INFO, "[Desktop] channel takes effect at the next game start\n");
	loaded = true;
}

static void release_driving_swap_chain()
{
	if (DesktopAnalysis::Recording())
		DesktopAnalysis::CancelAnalysis();
	driving_swap_chain = nullptr;
	DesktopOverlaySwapChainReleased(connection_id.load());
}

std::wstring DesktopFaultDirectory(std::vector<unsigned char> &frame)
{
	if (!desktop_channel_enabled)
		return {};
	if (!TryAcquireSRWLockShared(&state_lock))
		return migoto_directory();
	DiagnosticsReply reply;
	copy_diagnostics(reply, 32 * 1024);
	ReleaseSRWLockShared(&state_lock);
	if (reply.loaded_inis || !reply.diagnostics.empty())
		EncodeFrame(MessageType::DiagnosticsReply, 0, reply, &frame);
	return migoto_directory();
}

bool DesktopChannelInput(HackerDevice *device)
{
	if (held.id && !held.listener->DesktopHeld())
		held = {};
	if (!pending_trigger && !held.id)
		return false;

	uint32_t connection = connection_id.load();
	ULONGLONG now = GetTickCount64();
	bool changed = false;
	if (held.id && (held.connection != connection || now >= held.deadline || G->gReloadConfigPending)) {
		held.listener->SetDesktopHold(device, false);
		held = {};
		changed = true;
	}
	if (!pending_trigger)
		return changed;
	auto in = *pending_trigger;
	pending_trigger.reset();
	if (!connection || connection != in.connection)
		return changed;

	const auto &request = in.request;
	auto reject = [&](const char *code) {
		std::lock_guard<std::mutex> lock(frame_lock);
		DesktopChannelQueueError(in.request_id, code, "TriggerBinding", connection);
		return changed;
	};
	if (now >= in.deadline)
		return reject("EXPIRED");
	auto completed = std::find_if(triggered_operations.begin(), triggered_operations.end(),
		[&](const CompletedTrigger &item) { return item.operation == request.operation; });
	if (request.action == BINDING_CHECK) {
		if (completed == triggered_operations.end() || completed->id != request.id)
			return reject("UNKNOWN_OPERATION");
		std::lock_guard<std::mutex> lock(frame_lock);
		DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::BindingTriggered, in.request_id, completed->reply, connection);
		return changed;
	}
	if (trial.status == TRIAL_ACTIVE || G->gReloadConfigPending || !device)
		return reject("BUSY");
	if (completed != triggered_operations.end())
		return reject("DUPLICATE_OPERATION");

	uint32_t index = static_cast<uint32_t>(request.id) - 1;
	KeyBindingEntry entry;
	AcquireSRWLockShared(&state_lock);
	if (request.id >> 32 == config_generation && index < key_binding_entries.size())
		entry = key_binding_entries[index];
	ReleaseSRWLockShared(&state_lock);
	if (!entry.listener)
		return reject("STALE_BINDING");

	bool release = request.action == BINDING_RELEASE;
	if (release && held.id != request.id)
		return reject("NOT_HELD");
	if (!release && held.id)
		return reject("BUSY");
	if (!release && entry.lock_dirs && DesktopToggleLocked(*entry.lock_dirs))
		return reject("LOCKED");

	BindingTriggered reply{};
	reply.frame = G->frame_no;
	auto &listener = *entry.listener;
	auto before = listener.DescribeForDesktop(device);
	reply.before = before.current_index;
	if (!release && request.expected_index != -2 && request.expected_index != reply.before)
		return reject("BINDING_CHANGED");
	if (!release && transitioning(listener))
		return reject("TRANSITION_PENDING");

	if (release) {
		held.listener->SetDesktopHold(device, false);
		held = {};
	} else if (entry.kind == KEY_CYCLE && request.action == BINDING_PREVIOUS) {
		auto &cycle = static_cast<KeyOverrideCycle&>(listener);
		if (!cycle.CanHandleBackEvent(device))
			return reject("CONDITION_OR_BOUNDARY");
		cycle.BackEvent(device);
	} else {
		if ((entry.kind == KEY_CYCLE && request.action != BINDING_NEXT)
				|| (entry.kind == KEY_HOLD && request.action != BINDING_HOLD)
				|| ((entry.kind == KEY_ACTIVATE || entry.kind == KEY_TOGGLE) && request.action != BINDING_PRESS))
			return reject("INVALID_ACTION");
		if (!listener.CanHandleDownEvent(device))
			return reject("CONDITION_OR_BOUNDARY");
		if (entry.kind == KEY_HOLD) {
			if (before.active)
				return reject("BUSY");
			held = { connection, request.id, now + request.hold_ms, std::static_pointer_cast<KeyOverride>(entry.listener) };
			held.listener->SetDesktopHold(device, true);
		} else
			listener.DownEvent(device);
	}
	reply.after = listener.DescribeForDesktop(device).current_index;
	reply.transitioning = transitioning(listener);
	triggered_operations.push_back({ request.operation, request.id, reply });
	if (triggered_operations.size() > 128)
		triggered_operations.pop_front();
	std::lock_guard<std::mutex> lock(frame_lock);
	DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::BindingTriggered, in.request_id, reply, connection);
	return true;
}

void DesktopChannelFrame(HackerDevice *device, HackerContext *hacker_context, uint8_t render_api,
	HackerSwapChain *swap_chain)
{
	CriticalSectionGuard(&G->mCriticalSection);
	std::lock_guard<std::mutex> lock(frame_lock);
	std::deque<Inbound> work;

	if (started && render_api != started_api)
		return;
	if (render_api == RENDER_D3D11) {
		if (!swap_chain)
			return;
		if (driving_swap_chain && driving_swap_chain != swap_chain) {
			if (++other_presents < TAKEOVER_PRESENTS)
				return;
			LogInfo("Desktop channel: swap chain %p takes over from %p\n", swap_chain, driving_swap_chain);
			release_driving_swap_chain();
		}
		other_presents = 0;
		driving_swap_chain = swap_chain;
		DesktopAnalysis::Advance();
	}
	if (!started)
		start(render_api);

	if (TryAcquireSRWLockExclusive(&queue_lock)) {
		work.swap(inbound);
		ReleaseSRWLockExclusive(&queue_lock);
	}
	// Read after the swap: a request in work was queued while connection_id
	// already held its connection. The overlay and the requests use this one
	// value, or the overlay would clear what a newer connection just set.
	uint32_t connection = connection_id.load();
	static uint32_t last_frame_connection = 0;
	if (connection != last_frame_connection) {
		triggered_operations.clear();
		finish_trial(TRIAL_ENDED, 0);
		trial = {};
		additional_watch = false;
		additional_names.clear();
		watch_mode = WATCH_OFF;
		watch_explicit_names.clear();
		watched_vars.clear();
		completed_key_transitions.clear();
		last_frame_connection = connection;
	}

	if (trial.status == TRIAL_ACTIVE) {
		for (auto &[var, value] : trial_values)
			if (var->fval != value.assigned)
				value.superseded = true;
		if (GetTickCount64() >= trial_deadline)
			finish_trial(TRIAL_EXPIRED, connection);
	}

	DesktopAnalysis::UpdateAnalysis(connection);
	DesktopAnalysis::UpdateHunting(connection);
	DesktopProfile::Advance(connection);
	DesktopDiagnostics::Advance();
	bool overlay = render_api == RENDER_D3D11 && device && hacker_context;
	if (overlay)
		DesktopOverlayBegin(device, hacker_context, swap_chain, connection);

	for (const Inbound &in : work) {
		if (in.connection != connection)
			continue;
		switch (in.type) {
		case MessageType::GetVars:
			get_vars(in);
			break;
		case MessageType::SetVars:
			set_vars(in);
			break;
		case MessageType::BeginTrial:
			begin_trial(in);
			break;
		case MessageType::EndTrial:
			end_trial(in);
			break;
		case MessageType::Hunt: {
			HuntState reply;
			const char *error = GetTickCount64() > in.control_deadline && in.hunt.action != HUNT_END
				? "EXPIRED" : DesktopAnalysis::Hunting(device, in.hunt, reply, in.connection);
			if (error)
				DesktopChannelQueueError(in.request_id, error, "Hunt", in.connection);
			else
				DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::HuntState, in.request_id, reply, in.connection);
			break;
		}
		case MessageType::RenderDiagnostics: {
			RenderDiagnosticState reply;
			const char *error = render_api != RENDER_D3D12 && in.diagnostics.action == DIAG_BEGIN &&
					in.diagnostics.mode != DIAG_LOD ? "UNSUPPORTED"
				: GetTickCount64() > in.control_deadline && in.diagnostics.action == DIAG_BEGIN ? "EXPIRED"
				: DesktopDiagnostics::Request(in.diagnostics, reply, in.connection);
			if (error)
				DesktopChannelQueueError(in.request_id, error, "RenderDiagnostics", in.connection);
			else
				DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::RenderDiagnosticState, in.request_id, reply, in.connection);
			break;
		}
		case MessageType::Profile: {
			ProfileState reply;
			const char *error = GetTickCount64() > in.control_deadline && in.profile.action == PROFILE_BEGIN
				? "EXPIRED" : DesktopProfile::Request(in.profile, reply, in.connection, render_api);
			if (error)
				DesktopChannelQueueError(in.request_id, error, "Profile", in.connection);
			else
				DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::ProfileState, in.request_id, reply, in.connection);
			break;
		}
		case MessageType::Analyse: {
			AnalysisState reply;
			const char *error = GetTickCount64() > in.control_deadline && in.analyse.action == ANALYSIS_BEGIN
				? "EXPIRED" : DesktopAnalysis::Analysis(device, in.analyse, reply, in.connection);
			if (error)
				DesktopChannelQueueError(in.request_id, error, "Analyse", in.connection);
			else
				DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::AnalysisState, in.request_id, reply, in.connection);
			break;
		}
		case MessageType::GetToggleLocks:
			get_toggle_locks(in);
			break;
		case MessageType::SetToggleLock:
			set_toggle_lock(in);
			break;
		case MessageType::GetActiveMods:
			get_active_mods(in);
			break;
		case MessageType::TriggerBinding:
			if (pending_trigger)
				DesktopChannelQueueError(in.request_id, "BUSY", "pending binding", connection);
			else
				pending_trigger = PendingTrigger{ connection, in.request_id, in.control_deadline, in.trigger };
			break;
		case MessageType::GetSweepBindings:
		case MessageType::GetTriggerBindings:
		case MessageType::GetKeyBindings:
			get_key_bindings(device, in);
			break;
		case MessageType::WatchVars:
			handle_watch_vars(in);
			break;
		case MessageType::ReloadConfig:
			handle_reload_config(in);
			break;
		case MessageType::GetDiagnostics:
			get_diagnostics(in);
			break;
		case MessageType::OverlaySetTexture:
			if (overlay)
				DesktopOverlaySetTexture(in.set_texture, in.request_id, in.connection);
			else
				DesktopChannelQueueError(in.request_id, "UNSUPPORTED", "no D3D11 device", in.connection);
			break;
		case MessageType::OverlayCapture:
			if (overlay)
				DesktopOverlayCapture(in.capture, in.request_id, in.connection);
			else
				DesktopChannelQueueError(in.request_id, "UNSUPPORTED", "no D3D11 device", in.connection);
			break;
		}
	}

	check_watched_vars(connection);
	completed_key_transitions.clear();

	// Before 3DMigoto's own overlay, which the caller draws next
	if (overlay)
		DesktopOverlayEnd(swap_chain);

	flush_pending();
}

void DesktopChannelSwapChainReleased(HackerSwapChain *swap_chain)
{
	CriticalSectionGuard(&G->mCriticalSection);
	std::lock_guard<std::mutex> lock(frame_lock);
	if (!swap_chain || swap_chain != driving_swap_chain)
		return;
	release_driving_swap_chain();
	flush_pending();
}

void DesktopChannelReloaded()
{
	if (!desktop_channel_enabled)
		return;
	CriticalSectionGuard(&G->mCriticalSection);
	std::lock_guard<std::mutex> lock(frame_lock);
	AcquireSRWLockExclusive(&state_lock);
	diagnostics_reload_frame = G->frame_no;
	ReleaseSRWLockExclusive(&state_lock);
	if (watch_mode != WATCH_OFF || additional_watch)
		rebuild_watched_vars();
	if (!started)
		return;
	if (trial.status == TRIAL_RELOADED && trial_connection) {
		Event ended{ EVENT_TRIAL_ENDED, G->frame_no };
		DesktopChannelQueueMessage(DesktopSend::EVENT, MessageType::Event, 0, ended, trial_connection);
		trial_connection = 0;
	}
	Event e;
	e.kind = EVENT_RELOADED;
	e.frame = G->frame_no;
	DesktopChannelQueueMessage(DesktopSend::EVENT, MessageType::Event, 0, e, DesktopChannelConnection());
	flush_pending();
}

float DesktopPersistentValue(CommandListVariable *var)
{
	if (held.id && held.listener->DesktopHeld()) {
		auto &saved = held.listener->mSavedVars;
		if (auto it = saved.find(var); it != saved.end())
			return it->second;
	}
	if (auto it = CurrentTransition.vars.find(var); it != CurrentTransition.vars.end() && it->second.desktop_release)
		return it->second.target;
	return DesktopValueBeforeTrial(var);
}

bool DesktopTrialOwns(CommandListVariable *var)
{
	if (trial.status != TRIAL_ACTIVE)
		return false;
	auto it = trial_values.find(var);
	return it != trial_values.end() && !it->second.superseded;
}

float DesktopValueBeforeTrial(CommandListVariable *var)
{
	if (trial.status == TRIAL_ACTIVE) {
		auto it = trial_values.find(var);
		if (it != trial_values.end() && !it->second.superseded && var->fval == it->second.assigned)
			return it->second.original;
	}
	return var->fval;
}

void DesktopChannelBeginConfigLoad()
{
	DesktopProfile::BeforeReload();
	DesktopAnalysis::CancelAnalysis();
	DesktopAnalysis::EndHunting();
	finish_trial(TRIAL_RELOADED, 0);
	held = {};
	AcquireSRWLockExclusive(&state_lock);
	config_load_start_ms = GetTickCount64();
	diagnostics_list.clear();
	diagnostics_loaded_inis = 0;
	building_ini_paths.clear();
	building_ini_ids.clear();
	key_binding_entries.clear();
	active_table.store(nullptr);
	capturing_diagnostics = true;
	ReleaseSRWLockExclusive(&state_lock);

	AcquireSRWLockExclusive(&conflict_lock);
	active_conflicts.clear();
	ReleaseSRWLockExclusive(&conflict_lock);

	completed_key_transitions.clear();
}

void DesktopChannelEndConfigLoad(uint32_t loaded_inis)
{
	reconcile_toggle_locks();
	DesktopProfile::AfterReload();
	capturing_diagnostics = false;
	ULONGLONG elapsed = GetTickCount64() - config_load_start_ms;
	AcquireSRWLockExclusive(&state_lock);
	diagnostics_reload_frame = G->frame_no;
	diagnostics_load_duration_ms = elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed;
	diagnostics_loaded_inis = loaded_inis;
	auto table = std::make_shared<ActiveTrackingTable>();
	table->count = building_ini_paths.size();
	table->ini_paths = std::move(building_ini_paths);
	building_ini_paths.clear();
	building_ini_ids.clear();
	if (table->count > 0) {
		table->last_frame = std::make_unique<std::atomic<uint64_t>[]>(table->count);
		table->hit_count = std::make_unique<std::atomic<uint32_t>[]>(table->count);
		for (size_t i = 0; i < table->count; i++) {
			table->last_frame[i].store(0, std::memory_order_relaxed);
			table->hit_count[i].store(0, std::memory_order_relaxed);
		}
	}
	active_table.store(std::move(table));
	++config_generation;
	ReleaseSRWLockExclusive(&state_lock);
}

void DesktopChannelSetParseFile(const wchar_t *ini_path)
{
	tls_parse_context.ini_path = ini_path ? ini_path : L"";
	tls_parse_context.section.clear();
	tls_parse_context.line = 0;
}

void DesktopChannelSetParseLine(uint32_t line)
{
	tls_parse_context.line = line;
}

void DesktopChannelSetParseSection(const wchar_t *section)
{
	tls_parse_context.section = section;
}

bool DesktopChannelCapturingDiagnostics()
{
	return capturing_diagnostics;
}

static uint8_t map_diagnostic_level(int log_level)
{
	switch (log_level) {
	case LOG_DIRE: return DIAG_ERROR;
	case LOG_WARNING:
	case LOG_WARNING_MONOSPACE: return DIAG_WARNING;
	case LOG_NOTICE: return DIAG_NOTICE;
	default: return DIAG_INFO;
	}
}

void DesktopChannelNoteDiagnostic(int log_level, const wchar_t *message)
{
	if (!capturing_diagnostics || !message || !*message)
		return;
	uint8_t level = map_diagnostic_level(log_level);
	if (level < DIAG_WARNING)
		return;
	std::string utf8 = DesktopUtf8(message);
	while (!utf8.empty() && (utf8.back() == '\n' || utf8.back() == '\r' || utf8.back() == ' '))
		utf8.pop_back();
	if (utf8.empty())
		return;

	Diagnostic diag;
	diag.level = level;
	diag.ini_path = DesktopUtf8(tls_parse_context.ini_path.c_str(), tls_parse_context.ini_path.size());
	diag.line = tls_parse_context.line;
	diag.section = DesktopUtf8(tls_parse_context.section.c_str(), tls_parse_context.section.size());
	if (diag.section.empty()) {
		std::wstring_view text(message);
		size_t open = text.find(L" - [");
		if (open != std::wstring_view::npos) {
			open += 4;
			size_t close = text.find(L']', open);
			if (close != std::wstring_view::npos && close > open) {
				std::wstring section(text.substr(open, close - open));
				diag.section = DesktopUtf8(section.c_str(), section.size());
				if (diag.ini_path.empty()) {
					std::wstring path = GetIniSectionSource(section.c_str());
					diag.ini_path = DesktopUtf8(path.c_str(), path.size());
				}
			}
		}
	}
	diag.message = std::move(utf8);

	AcquireSRWLockExclusive(&state_lock);
	if (diagnostics_list.size() < MAX_DIAGNOSTICS)
		diagnostics_list.push_back(std::move(diag));
	ReleaseSRWLockExclusive(&state_lock);
}

static std::wstring normalize_rel_ini_path(const std::wstring &ini_path)
{
	if (ini_path.empty())
		return L"";
	std::wstring normalized = ini_path;
	std::replace(normalized.begin(), normalized.end(), L'/', L'\\');
	while (!normalized.empty() && normalized.front() == L'\\')
		normalized.erase(normalized.begin());
	const auto &dll_dir = migoto_directory();
	if (!dll_dir.empty() && normalized.size() > dll_dir.size() && CompareStringOrdinal(normalized.c_str(),
			(int)dll_dir.size(), dll_dir.c_str(), (int)dll_dir.size(), TRUE) == CSTR_EQUAL)
		normalized.erase(0, dll_dir.size());
	return normalized;
}

static uint32_t register_normalized_ini_path(const std::wstring &normalized)
{
	if (normalized.empty())
		return 0;
	std::wstring lower = normalized;
	for (wchar_t &c : lower)
		c = ascii_tolower(c);

	AcquireSRWLockExclusive(&state_lock);
	auto it = building_ini_ids.find(lower);
	if (it != building_ini_ids.end()) {
		uint32_t id = it->second;
		ReleaseSRWLockExclusive(&state_lock);
		return id;
	}
	building_ini_paths.push_back(DesktopUtf8(normalized.c_str(), normalized.size()));
	uint32_t id = (uint32_t)building_ini_paths.size();
	building_ini_ids.emplace(std::move(lower), id);
	ReleaseSRWLockExclusive(&state_lock);
	return id;
}

uint32_t DesktopChannelRegisterIniPath(const std::wstring &ini_path)
{
	return register_normalized_ini_path(normalize_rel_ini_path(ini_path));
}

void DesktopChannelRecordIniHit(uint32_t ini_id)
{
	if (!desktop_channel_enabled || !ini_id)
		return;
	auto table = active_table.load();
	if (!table || ini_id > table->count)
		return;
	size_t idx = ini_id - 1;
	if (G->analyse_frame && DesktopAnalysis::pass_execution)
		if (auto *passes = DesktopAnalysis::Passes())
			passes->Hit(table->ini_paths[idx]);
	uint64_t frame = G->frame_no.load(std::memory_order_relaxed);
	if (!frame)
		frame = 1;
	table->last_frame[idx].store(frame, std::memory_order_relaxed);
	table->hit_count[idx].fetch_add(1, std::memory_order_relaxed);
}

void DesktopChannelRecordConflict(uint8_t kind, uint64_t hash, const uint32_t *ini_ids, size_t count)
{
	if (!desktop_channel_enabled || count < 2)
		return;
	uint32_t unique[16];
	size_t unique_count = 0;
	for (size_t i = 0; i < count && unique_count < ARRAYSIZE(unique); i++) {
		uint32_t id = ini_ids[i];
		if (!id)
			continue;
		bool dup = false;
		for (size_t j = 0; j < unique_count; j++) {
			if (unique[j] == id) {
				dup = true;
				break;
			}
		}
		if (!dup)
			unique[unique_count++] = id;
	}
	if (unique_count < 2)
		return;

	uint64_t frame = G->frame_no.load(std::memory_order_relaxed);
	if (!frame)
		frame = 1;
	ConflictKey key{ kind, hash };
	AcquireSRWLockExclusive(&conflict_lock);
	auto it = active_conflicts.find(key);
	if (it == active_conflicts.end()) {
		if (active_conflicts.size() == MAX_CONFLICTS) {
			auto oldest = std::min_element(active_conflicts.begin(), active_conflicts.end(), [](const auto &a, const auto &b) {
				return a.second.last_frame < b.second.last_frame;
			});
			if (oldest->second.last_frame >= frame) {
				ReleaseSRWLockExclusive(&conflict_lock);
				return;
			}
			active_conflicts.erase(oldest);
		}
		ConflictEntry entry;
		entry.last_frame = frame;
		entry.ini_ids.assign(unique, unique + unique_count);
		active_conflicts.emplace(key, std::move(entry));
	} else if (it->second.last_frame != frame) {
		it->second.last_frame = frame;
		it->second.ini_ids.assign(unique, unique + unique_count);
	}
	ReleaseSRWLockExclusive(&conflict_lock);
}

static uint8_t map_key_kind(KeyOverrideType type)
{
	switch (type) {
	case KeyOverrideType::HOLD: return KEY_HOLD;
	case KeyOverrideType::TOGGLE: return KEY_TOGGLE;
	case KeyOverrideType::CYCLE: return KEY_CYCLE;
	default: return KEY_ACTIVATE;
	}
}

void DesktopChannelRegisterKeyBinding(const std::wstring &section, const std::wstring &ini_path,
	KeyOverrideType type, const std::vector<std::wstring> &keys, const std::vector<std::wstring> &back_keys,
	const std::shared_ptr<std::vector<std::wstring>> &toggle_lock_directories,
	const std::shared_ptr<KeyOverrideBase> &listener)
{
	if (!listener)
		return;
	std::wstring normalized = normalize_rel_ini_path(ini_path);
	uint32_t ini_id = register_normalized_ini_path(normalized);
	std::string utf8_section = DesktopUtf8(section.c_str(), section.size());
	std::string utf8_path = DesktopUtf8(normalized.c_str(), normalized.size());
	if (desktop_channel_enabled) {
		DesktopKeySource source{ utf8_path, utf8_section, {} };
		listener->CollectCycleMaxima(source.cycle_maxima);
		listener->desktop_source = std::make_shared<const DesktopKeySource>(std::move(source));
	}

	KeyBindingEntry entry;
	entry.section = std::move(utf8_section);
	entry.ini_path = std::move(utf8_path);
	entry.ini_id = ini_id;
	entry.kind = map_key_kind(type);
	for (const auto &k : keys)
		entry.keys.push_back(DesktopUtf8(k.c_str(), k.size()));
	for (const auto &k : back_keys)
		entry.back_keys.push_back(DesktopUtf8(k.c_str(), k.size()));
	entry.lock_dirs = toggle_lock_directories;
	entry.listener = listener;

	AcquireSRWLockExclusive(&state_lock);
	key_binding_entries.push_back(std::move(entry));
	ReleaseSRWLockExclusive(&state_lock);
}

void DesktopChannelNoteKeyTransition(CommandListVariable *var, const std::shared_ptr<const DesktopKeySource> &key)
{
	if (!desktop_channel_enabled)
		return;
	if (auto it = trial_values.find(var); it != trial_values.end()) {
		it->second.superseded = true;
		if (var->flags & VariableFlags::PERSIST)
			G->user_config_dirty = true;
	}
	if (watch_mode == WATCH_OFF && !additional_watch)
		return;
	if (key)
		completed_key_transitions[var] = key;
	else
		completed_key_transitions.erase(var);
}

void DesktopChannelToggleLockBlocked()
{
	std::lock_guard<std::mutex> lock(frame_lock);
	if (!desktop_channel_enabled || !started)
		return;
	uint32_t connection = DesktopChannelConnection();
	if (!connection)
		return;
	AcquireSRWLockShared(&queue_lock);
	bool capturing = input_connection == connection;
	ReleaseSRWLockShared(&queue_lock);
	if (capturing)
		return;
	Event e;
	e.kind = EVENT_TOGGLE_LOCK_BLOCKED;
	e.frame = G->frame_no;
	DesktopChannelQueueMessage(DesktopSend::EVENT, MessageType::Event, 0, e, connection);
	flush_pending();
}

void DesktopChannelDetach(bool process_terminating)
{
	// Only when the process ends are the other threads gone, so that this
	// write cannot land inside one of the pipe thread's
	if (!process_terminating || !DesktopChannelConnected() || pipe == INVALID_HANDLE_VALUE)
		return;
	static OVERLAPPED ov;
	static std::vector<uint8_t> frame;
	Event e;
	e.kind = EVENT_SHUTDOWN;
	e.frame = G->frame_no;
	if (EncodeFrame(MessageType::Event, 0, e, &frame))
		WriteFile(pipe, frame.data(), (DWORD)frame.size(), NULL, &ov);
}

bool DesktopChannelConnected()
{
	return DesktopChannelConnection() != 0;
}

bool DesktopToggleLocked(const std::vector<std::wstring> &directories)
{
	auto current = locked_directories.load();
	return current && std::any_of(directories.begin(), directories.end(), [&](const auto &directory) {
		return current->paths.find(directory) != current->paths.end();
	});
}

uint32_t DesktopChannelConnection()
{
	return connection_id.load();
}

void DesktopChannelQueue(DesktopSend kind, std::vector<uint8_t> &&frame, uint32_t connection)
{
	if (kind == DesktopSend::EVENT) {
		if (pending_events >= MAX_EVENTS) {
			pending_overflow = connection;
			flush_pending();
			return;
		}
		pending_events++;
	}
	pending.push_back({ kind, std::move(frame), connection });
	flush_pending();
}

void DesktopChannelEncodeFailed(MessageType type)
{
	if (type == MessageType::VarChanged)
		pending_overflow = DesktopChannelConnection();
	LogInfo("Desktop channel: message 0x%04x does not encode\n", (unsigned)type);
}

void DesktopChannelQueueError(uint32_t request_id, const char *code, const std::string &detail, uint32_t connection)
{
	Error e;
	e.code = code;
	e.detail = detail;
	DesktopChannelQueueMessage(DesktopSend::REPLY, MessageType::Error, request_id, e, connection);
}

void DesktopChannelSetInputConnection(uint32_t connection)
{
	// What the render thread queued, such as the reply that starts the
	// capture, goes ahead of the capture's input
	flush_pending(true);
	AcquireSRWLockExclusive(&queue_lock);
	input_connection = connection;
	ReleaseSRWLockExclusive(&queue_lock);
}

bool DesktopChannelSendInput(OverlayInput &input, uint32_t connection)
{
	std::vector<uint8_t> frame;
	bool queued = false, lost = false;

	if (!EncodeFrame(MessageType::OverlayInput, 0, input, &frame)) {
		DesktopChannelEncodeFailed(MessageType::OverlayInput);
		return true;
	}
	InputRank rank = RANK_DATA;
	if (input.kind == INPUT_MOVE)
		rank = RANK_MOVE;
	else if (input.kind == INPUT_CAPTURE_ENDED || ((input.kind == INPUT_KEY || input.kind == INPUT_BUTTON) && !input.down))
		rank = RANK_RELEASE;

	AcquireSRWLockExclusive(&queue_lock);
	if (connection && connection == input_connection && connection == queue_connection
			&& connection_id.load() == connection) {
		// A client that stops reading loses input rather than memory. Capture
		// ended comes once per capture and is what tells the client to drop
		// the input state it holds, so it is never lost.
		if (queued_inputs < MAX_INPUTS || input.kind == INPUT_CAPTURE_ENDED) {
			out_queue.push_back({ DesktopSend::INPUT, std::move(frame), rank });
			queued_inputs++;
			queued = true;
			if (input.kind == INPUT_CAPTURE_ENDED)
				input_connection = 0;
		} else if (rank == RANK_MOVE && out_queue.back().rank == RANK_MOVE) {
			// Only the last frame, so that the position does not pass a later input
			out_queue.back().frame = std::move(frame);
			queued = true;
		} else {
			auto lower = [&](InputRank below) {
				return std::find_if(out_queue.begin(), out_queue.end(),
					[below](const Queued &q) { return q.rank != RANK_NONE && q.rank < below; });
			};
			auto dropped = lower(RANK_DATA);
			if (dropped == out_queue.end())
				dropped = lower(rank);
			if (dropped != out_queue.end()) {
				out_queue.erase(dropped);
				out_queue.push_back({ DesktopSend::INPUT, std::move(frame), rank });
				queued = true;
			} else {
				lost = rank == RANK_RELEASE;
			}
		}
	}
	ReleaseSRWLockExclusive(&queue_lock);
	if (queued)
		SetEvent(wake_event);
	return !lost;
}
