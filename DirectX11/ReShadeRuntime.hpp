#pragma once

#include "dll_main.h"
#include <hook_manager.hpp>

#include "log.h"

void InitializeGraphicsHooks();
void InstallGraphicsHooks();
void UninstallGraphicsHooks();

// Queue a function hook using raw addresses.
//
// This is the lowest-level overload. It delegates hook creation to ReShade
// and queues the enable operation for later execution by InstallQueuedHooks().
//
// Note that returning true only indicates that the hook was successfully
// queued; it does not mean that the hook is already active.
//
// @param name        Hook name, used for logging and debugging.
// @param target      Address of the original function to intercept.
// @param replacement Address of the replacement (hook) function.
// @return            True if the hook was successfully queued.
inline bool QueueHook(const char* name, reshade::hook::address target, reshade::hook::address replacement)
{
    if (!target || !replacement)
    {
        LogInfo("Invalid address for hook %s\n", name);
        return false;
    }

    if (!reshade::hooks::install(name, target, replacement, true))
    {
        LogInfo("Failed to queue hook %s\n", name);
        return false;
    }

    return true;
}

// Queue a function hook using typed function pointers and retrieve its trampoline.
//
// The trampoline is a callable pointer to the original function, allowing the
// replacement function to forward calls to the original implementation.
//
// The target and replacement functions must have compatible signatures and
// calling conventions. Fn also determines the type of the trampoline.
//
// @param name         Hook name, used for logging and debugging.
// @param target       Original function to intercept.
// @param replacement  Replacement (hook) function.
// @param trampoline   Receives the callable trampoline to the original function.
// @return             True if the hook was queued and its trampoline retrieved.
template <typename Fn, typename Hook>
bool QueueHook(const char* name, Fn target, Hook replacement, Fn* trampoline)
{
    if (!target || !replacement || !trampoline)
    {
        LogInfo("Invalid hook arguments for %s\n", name);
        return false;
    }

    const auto target_address = reinterpret_cast<reshade::hook::address>(target);
    const auto replacement_address = reinterpret_cast<reshade::hook::address>(replacement);

    if (!QueueHook(name, target_address, replacement_address))
        return false;

    *trampoline = reshade::hooks::call<Fn>(replacement, target_address);

    if (!*trampoline)
    {
        LogInfo("Failed to retrieve trampoline for hook %s\n", name);
        return false;
    }

    return true;
}

// Queue a hook for an exported function in an already-loaded module.
//
// Resolves the target function using GetProcAddress() and delegates hook
// creation and trampoline retrieval to the typed function-pointer overload.
//
// This overload does not load the module. The caller must provide a valid module handle,
// and Fn must match the exported function's actual signature and calling convention.
//
// @param module      Handle of the module containing the exported function.
// @param name        Exported function name and hook name.
// @param replacement Replacement (hook) function.
// @param trampoline  Receives the callable trampoline to the original function.
// @return            True if the hook was queued and its trampoline retrieved.
template <typename Fn, typename Hook>
bool QueueHook(HMODULE module, const char* name, Hook replacement, Fn* trampoline)
{
    if (!module)
    {
        LogInfo("Failed to get module handle for %s\n", name);
        return false;
    }

    if (!trampoline || !replacement)
    {
        LogInfo("Invalid hook arguments for %s\n", name);
        return false;
    }

    auto procedure = GetProcAddress(module, name);
    if (!procedure)
    {
        LogInfo("Failed to get address of %s\n", name);
        return false;
    }

    return QueueHook(name, reinterpret_cast<Fn>(procedure), replacement, trampoline);
}

// Apply all previously queued hook enable/disable operations.
//
// Call this after queueing the complete set of hooks. Hooks queued with
// QueueHook() do not become active until these actions are applied.
//
// @return True if the queued actions were successfully applied.
bool InstallQueuedHooks();

#define COM_LOG_ERROR(...) \
	do { if (gLogVerbosity > LogVerbosity::DISABLED) reshade::log::message(reshade::log::level::error, __VA_ARGS__); } while (0)

#define COM_LOG_WARNING(...) \
	do { if (gLogVerbosity > LogVerbosity::DISABLED) reshade::log::message(reshade::log::level::warning, __VA_ARGS__); } while (0)

#define COM_LOG_INFO(...) \
	do { if (gLogVerbosity > LogVerbosity::DISABLED) reshade::log::message(reshade::log::level::info, __VA_ARGS__); } while (0)

#define COM_LOG_DEBUG(...) \
	do { if (gLogVerbosity > LogVerbosity::DISABLED) reshade::log::message(reshade::log::level::debug, __VA_ARGS__); } while (0)
