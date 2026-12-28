#include "../Globals.h"
#include "../Override.h"
#include "../WindowInput.h"
#include "../desktop/Channel.h"
#include "../desktop/DesktopOverlay.h"
#include "Runtime.h"
#include "Host.h"

#include <algorithm>
#include <cmath>

namespace WebUI {
namespace {
struct Session {
	Panel *panel = nullptr;
	std::shared_ptr<Document> document;
	std::vector<Value> values;
	Update last;
	ULONGLONG next_observation = 0;
};

Session active;
uint64_t generation;

bool busy(CommandListVariable *var)
{
	return (var->flags & VariableFlags::LOCKED) || CurrentTransition.vars.contains(var) ||
		OverrideSave.vars.contains(var) || (desktop_channel_enabled && DesktopTrialOwns(var));
}

bool available(const Action &action)
{
	return std::ranges::none_of(action.writes, busy);
}

void write(CommandListVariable *var, float value)
{
	if (var->fval == value)
		return;
	LogVariableWrite(&var->fval);
	var->fval = value;
	if (var->flags & VariableFlags::PERSIST)
		G->user_config_dirty = true;
}

bool valid(const Domain &domain, float value)
{
	if (!std::isfinite(value))
		return false;
	if (!domain.writable())
		return true;
	if (!domain.step)
		return std::ranges::find(domain.choices, value) != domain.choices.end();
	double tick = std::round((value - domain.minimum) / domain.step);
	return tick >= 0 && tick <= domain.ticks && domain.value(int(tick)) == value;
}

void observe(Update &out, bool full = false)
{
	for (size_t i = 0; i < active.values.size(); ++i) {
		auto &b = active.panel->bindings[i];
		auto &state = active.values[i];
		float value = b.variable->fval;
		bool ok = valid(b.domain, value);
		bool writable = ok && b.domain.writable() && !busy(b.variable) && available(b.callback);
		if (!std::isfinite(value))
			value = 0;
		if (!state.revision || value != state.number || ok != state.valid || writable != state.writable)
			state = {value, state.revision + 1, ok, writable};
		else if (!full)
			continue;
		out.values.emplace_back(uint32_t(i), state);
	}
}

void open(Panel &panel, const PresentWindow &window)
{
	auto doc = std::make_shared<Document>();
	doc->generation = ++generation;
	doc->idle_seconds = idle_seconds;
	doc->window = window.hwnd;
	doc->presenter = reinterpret_cast<uintptr_t>(&window);
	doc->source = panel.source;
	doc->entry = panel.entry;
	doc->anchor = panel.anchor;
	doc->placement = panel.placement;
	doc->width = panel.width;
	doc->height = panel.height;
	doc->x = panel.x;
	doc->y = panel.y;
	for (auto &b : panel.bindings)
		doc->controls.push_back({b.alias, b.domain});
	for (auto &a : panel.actions)
		doc->actions.push_back(a.name);
	active.panel = &panel;
	active.values.resize(panel.bindings.size());
	Update initial;
	observe(initial);
	doc->initial = active.values;
	active.document = std::move(doc);
	Start(active.document);
}

Status apply(HackerDevice *device, const Request &r)
{
	auto &panel = *active.panel;
	Action *action;
	if (r.operation == Operation::Invoke) {
		if (r.id >= panel.actions.size())
			return Status::Invalid;
		action = &panel.actions[r.id];
		if (!available(*action))
			return Status::Locked;
	} else {
		if (r.id >= panel.bindings.size())
			return Status::Invalid;
		auto &b = panel.bindings[r.id];
		auto &v = active.values[r.id];
		if (!b.domain.writable() || !v.valid)
			return Status::Invalid;
		if (!v.writable)
			return Status::Locked;
		if (r.revision != v.revision)
			return Status::Conflict;
		float value;
		if (b.domain.step) {
			if (r.selection < 0 || r.selection > b.domain.ticks)
				return Status::Invalid;
			value = b.domain.value(r.selection);
		} else {
			if (std::ranges::find(b.domain.choices, r.selection) == b.domain.choices.end())
				return Status::Invalid;
			value = float(r.selection);
		}
		if (value == b.variable->fval)
			return Status::Unchanged;
		write(b.variable, value);
		action = &b.callback;
	}
	if (action->target)
		CurrentTransition.RunCommands(device, &action->target->command_list, false);
	return Status::Applied;
}

void close()
{
	auto flag = active.panel->visible;
	HRESULT failure = active.document->failure.load();
	if (FAILED(failure))
		LogOverlayW(LOG_WARNING, L"WebUI [%ls] failed (0x%08lx)\n", active.panel->section.c_str(), failure);
	Reset();
	if (!busy(flag))
		write(flag, 0);
}
}

std::shared_ptr<Document> Current()
{
	return active.document;
}

void Reset()
{
	if (active.document) {
		active.document->revoked.store(true);
		if (DWORD thread = active.document->thread.load())
			PostThreadMessageW(thread, WM_NULL, 0, 0);
		active = {};
	}
}

bool Frame(HackerDevice *device, const PresentWindow &window, bool disabled)
{
	HWND hwnd = window.hwnd;
	if (panels.empty() || (!active.panel && std::ranges::none_of(panels,
			[](const Panel &panel) { return panel.visible->fval == 1; })))
		return false;
	if (active.panel && active.document->presenter != reinterpret_cast<uintptr_t>(&window) &&
			!active.document->revoked && CanDisplay(active.document->window))
		return false;

	BOOL exclusive = FALSE;
	if (window.swap_chain && FAILED(window.swap_chain->GetFullscreenState(&exclusive, nullptr)))
		exclusive = TRUE;
	bool blocked = disabled || exclusive || G->gReloadConfigPending || !hwnd || !CanDisplay(hwnd) ||
		(G->disable_input && G->input_disable_scope >= InputDisableScope::MODS) ||
		(desktop_channel_enabled && DesktopOverlayNeedsWindow());
	if (active.panel && (blocked || active.document->revoked || active.document->window != hwnd || busy(active.panel->visible) ||
			active.panel->visible->fval != 1 || DesktopToggleLocked(active.panel->directories)))
		close();

	Panel *winner = nullptr;
	for (auto &panel : panels) {
		if (&panel == active.panel || panel.visible->fval != 1 || busy(panel.visible))
			continue;
		if (winner || blocked || DesktopToggleLocked(panel.directories))
			write(panel.visible, 0);
		else
			winner = &panel;
	}
	if (winner) {
		if (active.panel)
			close();
		open(*winner, window);
	}
	if (!active.panel)
		return false;
	auto &doc = *active.document;
	bool changed = false;
	Request request;
	for (unsigned i = 0; i < 8 && !doc.revoked && doc.requests.pop(request); ++i) {
		Update reply;
		if (request.sequence && request.sequence == active.last.sequence) {
			reply = active.last;
		} else if (request.operation == Operation::Sync || !request.sequence || request.sequence != active.last.sequence + 1) {
			reply.status = Status::Resync;
			reply.sequence = active.last.sequence;
			observe(reply, true);
		} else {
			Update external;
			observe(external);
			reply.sequence = request.sequence;
			reply.status = apply(device, request);
			changed |= reply.status == Status::Applied;
			observe(reply, true);
			active.last = reply;
		}
		if (!doc.updates.push(std::move(reply)) || active.panel->visible->fval != 1)
			doc.revoked = true;
	}
	auto now = GetTickCount64();
	if (!doc.revoked && now >= active.next_observation) {
		active.next_observation = now + 33;
		Update update;
		observe(update);
		if (!update.values.empty() && !doc.updates.push(std::move(update)))
			doc.revoked = true;
	}
	if (doc.revoked)
		close();
	return changed;
}
}
