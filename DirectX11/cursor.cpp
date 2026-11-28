#include "cursor.h"

#include <windows.h>
#include <atomic>
#include <vector>

#include "log.h"
#include "globals.h"
#include "ReShadeRuntime.hpp"

#pragma region State

static bool hook_installed = false;


static std::atomic<HCURSOR> current_cursor{ nullptr };
static std::atomic<HCURSOR> invisible_cursor{ nullptr };

static decltype(&::DefWindowProcA) trampoline_DefWindowProcA = ::DefWindowProcA;
static decltype(&::DefWindowProcW) trampoline_DefWindowProcW = ::DefWindowProcW;

static decltype(&::SetCursor) trampoline_SetCursor = ::SetCursor;
static decltype(&::GetCursor) trampoline_GetCursor = ::GetCursor;
static decltype(&::GetCursorInfo) trampoline_GetCursorInfo = ::GetCursorInfo;

#pragma endregion

#pragma region Cursor

// Create a fully transparent cursor using the system cursor dimensions.
static HCURSOR InvisibleCursor()
{
	static HCURSOR cursor = []() -> HCURSOR
	{
		const int width = GetSystemMetrics(SM_CXCURSOR);
		const int height = GetSystemMetrics(SM_CYCURSOR);

		if (width <= 0 || height <= 0)
			return nullptr;

		const size_t pitch = ((width + 31) / 32) * 4;
		const size_t size = pitch * height;

		std::vector<BYTE> andMask(size, 0xFF);
		std::vector<BYTE> xorMask(size, 0x00);

		return CreateCursor(GetModuleHandleW(nullptr), 0, 0, width, height, andMask.data(), xorMask.data());
	}();

	return cursor;
}

#pragma endregion

#pragma region Cursor Hooks

// Track the cursor selected by the game, but keep the hardware cursor invisible.
static HCURSOR WINAPI Hooked_SetCursor(
	_In_opt_ HCURSOR hCursor)
{
	current_cursor.store(hCursor);

	if (G->hide_cursor)
	{
		HCURSOR invisible = invisible_cursor.load();

		if (invisible)
			hCursor = invisible;
	}

	return trampoline_SetCursor(hCursor);
}

static HCURSOR WINAPI Hooked_GetCursor(void)
{
	if (G->hide_cursor)
		return current_cursor.load();
	return trampoline_GetCursor();
}

// Preserve the game's logical cursor in GetCursorInfo while the hardware cursor
// is hidden. The original implementation did this whenever the cursor was showing.
static BOOL WINAPI HideCursor_GetCursorInfo(
	_Inout_ PCURSORINFO pci)
{
	if (!trampoline_GetCursorInfo)
		return FALSE;

	BOOL rc = trampoline_GetCursorInfo(pci);

	if (rc && pci && (pci->flags & CURSOR_SHOWING))
		pci->hCursor = current_cursor.load();

	return rc;
}

static BOOL WINAPI Hooked_GetCursorInfo(
	_Inout_ PCURSORINFO pci)
{
	return HideCursor_GetCursorInfo(pci);
}

#pragma endregion

#pragma region DefWindowProc Hooks

// DefWindowProc can bypass our SetCursor hook when processing WM_SETCURSOR.
// Emulate its client-area handling so the cursor is tracked by Hooked_SetCursor.
//
// Parent windows are given the opportunity to handle the message first.
// For non-client areas, defer to the original DefWindowProc implementation.
template <typename Fn>
static LRESULT Hooked_DefWindowProc(
	_In_ HWND   hWnd,
	_In_ UINT   Msg,
	_In_ WPARAM wParam,
	_In_ LPARAM lParam,
	Fn trampoline_DefWindowProc)
{
	if (Msg == WM_SETCURSOR) {
		// XXX: Should we use GetParent or GetAncestor? GetParent can
		// return an "owner" window, while GetAncestor only returns
		// parents... Not sure which the official DefWindowProc uses,
		// but I suspect the answer is GetAncestor, so go with that:
		HWND parent = GetAncestor(hWnd, GA_PARENT);

		if (parent) {
			// Pass the message to the parent window, just like the
			// real DefWindowProc does. This may call back in here
			// if the parent also doesn't handle this message, and
			// we stop processing if the parent handled it.
			LRESULT ret = SendMessage(parent, Msg, wParam, lParam);
			if (ret)
				return ret;
		}

		if (LOWORD(lParam) == HTCLIENT)
		{
			HCURSOR cursor = reinterpret_cast<HCURSOR>(GetClassLongPtr(hWnd, GCLP_HCURSOR));

			if (cursor)
				::SetCursor(cursor);

			// Allow child windows to set their own class cursor.
			return FALSE;
		}

		// Let the original implementation handle non-client areas and edge cases.
	}

	return trampoline_DefWindowProc(hWnd, Msg, wParam, lParam);
}

static LRESULT WINAPI Hooked_DefWindowProcA(_In_ HWND hWnd, _In_ UINT Msg, _In_ WPARAM wParam, _In_ LPARAM lParam)
{
	return Hooked_DefWindowProc(hWnd, Msg, wParam, lParam, trampoline_DefWindowProcA);
}

static LRESULT WINAPI Hooked_DefWindowProcW(_In_ HWND hWnd, _In_ UINT Msg, _In_ WPARAM wParam, _In_ LPARAM lParam)
{
	return Hooked_DefWindowProc(hWnd, Msg, wParam, lParam, trampoline_DefWindowProcW);
}

#pragma endregion

#pragma region Hooks Installation

void InstallMouseHooks(bool hide)
{
	// Only install the hooks once.
	if (hook_installed)
		return;

	HMODULE user32 = GetModuleHandleW(L"user32.dll");
	if (!user32)
	{
		LogInfo("Failed to get user32.dll module handle\n");
		return;
	}

	HCURSOR invisible = InvisibleCursor();
	if (!invisible)
	{
		LogInfo("Failed to create invisible cursor\n");
		return;
	}

	invisible_cursor.store(invisible);

	// Initialize the logical cursor before installing the hooks.
	// From now on it will be kept up to date by Hooked_SetCursor.
	current_cursor.store(::GetCursor());

	// Hide the hardware cursor before installing the hooks.
	if (hide)
		::SetCursor(invisible);

	bool success = true;

	success &= QueueHook(user32, "SetCursor", Hooked_SetCursor, &trampoline_SetCursor);
	success &= QueueHook(user32, "GetCursor", Hooked_GetCursor, &trampoline_GetCursor);
	success &= QueueHook(user32, "GetCursorInfo", Hooked_GetCursorInfo, &trampoline_GetCursorInfo);
	success &= QueueHook(user32, "DefWindowProcA", Hooked_DefWindowProcA, &trampoline_DefWindowProcA);
	success &= QueueHook(user32, "DefWindowProcW", Hooked_DefWindowProcW, &trampoline_DefWindowProcW);

	bool applied = InstallQueuedHooks();
	hook_installed = success && applied;

	LogInfo("Cursor: hook installation %s (hide_cursor=%d)\n",
		hook_installed ? "successful" : "incomplete", hide ? 1 : 0);
}

#pragma endregion