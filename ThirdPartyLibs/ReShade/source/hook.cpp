/*
 * Copyright (C) 2014 Patrick Mours
 * SPDX-License-Identifier: BSD-3-Clause OR MIT
 */

#include "hook.hpp"
#include <NktHookLib.h>
#include <algorithm>
#include <cassert>
#include <mutex>
#include <vector>

namespace
{
	struct pending_hook_action
	{
		std::size_t hook_id;
		bool enable;
	};

	std::mutex s_pending_actions_mutex;
	std::vector<pending_hook_action> s_pending_actions;

	// Keep one manager for the lifetime of this DLL. Its destructor removes any
	// hooks that were not explicitly removed by ReShade during shutdown.
	CNktHookLib &get_hook_manager()
	{
		static CNktHookLib manager;
		return manager;
	}

	reshade::hook::status translate_status(DWORD error)
	{
		switch (error)
		{
		case ERROR_SUCCESS:
			return reshade::hook::status::success;
		case ERROR_BAD_EXE_FORMAT:
			return reshade::hook::status::not_executable;
		case ERROR_INVALID_PARAMETER:
		case ERROR_INVALID_ADDRESS:
		case ERROR_INVALID_FUNCTION:
		case ERROR_NOT_SUPPORTED:
			return reshade::hook::status::unsupported_function;
		case ERROR_NOT_ENOUGH_MEMORY:
			return reshade::hook::status::allocation_failure;
		case ERROR_ACCESS_DENIED:
		case ERROR_NOACCESS:
			return reshade::hook::status::memory_protection_failure;
		default:
			return reshade::hook::status::unknown;
		}
	}

	void queue_action(std::size_t hook_id, bool enable)
	{
		if (hook_id == 0)
			return;

		std::lock_guard<std::mutex> lock(s_pending_actions_mutex);
		const auto it = std::find_if(s_pending_actions.begin(), s_pending_actions.end(),
			[hook_id](const pending_hook_action &action) {
				return action.hook_id == hook_id;
			});

		if (it != s_pending_actions.end())
			it->enable = enable;
		else
			s_pending_actions.push_back({ hook_id, enable });
	}

	void discard_queued_actions(std::size_t hook_id)
	{
		std::lock_guard<std::mutex> lock(s_pending_actions_mutex);
		s_pending_actions.erase(
			std::remove_if(s_pending_actions.begin(), s_pending_actions.end(),
				[hook_id](const pending_hook_action &action) {
					return action.hook_id == hook_id;
				}),
			s_pending_actions.end());
	}

	bool apply_batch(CNktHookLib &manager, const std::vector<pending_hook_action> &actions, bool enable)
	{
		std::vector<CNktHookLib::HOOK_INFO> hook_info;
		for (const pending_hook_action &action : actions)
		{
			if (action.enable != enable)
				continue;

			CNktHookLib::HOOK_INFO info = {};
			info.nHookId = action.hook_id;
			hook_info.push_back(info);
		}

		if (hook_info.empty())
			return true;

		return manager.EnableHook(hook_info.data(), hook_info.size(), enable ? TRUE : FALSE) == ERROR_SUCCESS;
	}

	void requeue_failed_actions(const std::vector<pending_hook_action> &failed_actions)
	{
		if (failed_actions.empty())
			return;

		std::lock_guard<std::mutex> lock(s_pending_actions_mutex);

		// Failed older requests go first. Any action queued concurrently while
		// the batch was being applied overrides the older request for that ID.
		std::vector<pending_hook_action> merged = failed_actions;
		for (const pending_hook_action &newer_action : s_pending_actions)
		{
			const auto it = std::find_if(merged.begin(), merged.end(),
				[&newer_action](const pending_hook_action &action) {
					return action.hook_id == newer_action.hook_id;
				});
			if (it != merged.end())
				it->enable = newer_action.enable;
			else
				merged.push_back(newer_action);
		}
		s_pending_actions.swap(merged);
	}
}

void reshade::hook::enable() const
{
	queue_action(hook_id, true);
}
void reshade::hook::disable() const
{
	queue_action(hook_id, false);
}

reshade::hook::status reshade::hook::install()
{
	if (!valid())
		return hook::status::unsupported_function;

	if (hook_id != 0)
		return hook::status::success;

	SIZE_T new_hook_id = 0;
	LPVOID original = nullptr;
	const DWORD error = get_hook_manager().Hook(
		&new_hook_id,
		&original,
		target,
		replacement,
		NKTHOOKLIB_DontSkipInitialJumps | NKTHOOKLIB_DontEnableHooks);

	if (error != ERROR_SUCCESS)
		return translate_status(error);

	if (new_hook_id == 0 || original == nullptr)
	{
		if (new_hook_id != 0)
			get_hook_manager().Unhook(new_hook_id);
		return hook::status::unsupported_function;
	}

	hook_id = static_cast<std::size_t>(new_hook_id);
	trampoline = original;

	// Match the old MinHook adapter: hooks are created first, then enabled
	// through the same queued-action path used by hook_manager.cpp.
	enable();

	return hook::status::success;
}
reshade::hook::status reshade::hook::uninstall()
{
	if (!valid())
		return hook::status::unsupported_function;

	if (hook_id == 0)
		return hook::status::success;

	discard_queued_actions(hook_id);

	const DWORD error = get_hook_manager().Unhook(static_cast<SIZE_T>(hook_id));
	if (error != ERROR_SUCCESS)
		return translate_status(error);

	hook_id = 0;
	trampoline = nullptr;

	return hook::status::success;
}

reshade::hook::address reshade::hook::call() const
{
	assert(installed());

	return trampoline;
}

bool reshade::hook::apply_queued_actions()
{
	std::vector<pending_hook_action> actions;
	{
		std::lock_guard<std::mutex> lock(s_pending_actions_mutex);
		actions.swap(s_pending_actions);
	}

	if (actions.empty())
		return true;

	CNktHookLib &manager = get_hook_manager();
	const bool disable_succeeded = apply_batch(manager, actions, false);
	const bool enable_succeeded = apply_batch(manager, actions, true);

	if (!disable_succeeded || !enable_succeeded)
	{
		std::vector<pending_hook_action> failed_actions;
		for (const pending_hook_action &action : actions)
		{
			if ((action.enable && !enable_succeeded) || (!action.enable && !disable_succeeded))
				failed_actions.push_back(action);
		}
		requeue_failed_actions(failed_actions);
		return false;
	}

	return true;
}
