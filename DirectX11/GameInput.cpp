#include <Windows.h>
#include <commctrl.h>
#include <cstdint>
#include <cstring>

#include "Input.h"
#include "GameInput.h"

#pragma comment(lib, "Comctl32.lib")

namespace
{
constexpr UINT_PTR GAME_INPUT_SUBCLASS_ID = 0x584D4D49;

bool forwarded_keys[256] = {};
bool captured_keys[256] = {};
bool forwarded_mouse_buttons[5] = {};
bool captured_mouse_buttons[5] = {};

int GetMouseButtonIndex(UINT message, WPARAM wParam, bool* isDown)
{
	switch (message)
	{
	case WM_LBUTTONDOWN:
	case WM_LBUTTONDBLCLK:
		*isDown = true;
		return 0;

	case WM_LBUTTONUP:
		*isDown = false;
		return 0;

	case WM_RBUTTONDOWN:
	case WM_RBUTTONDBLCLK:
		*isDown = true;
		return 1;

	case WM_RBUTTONUP:
		*isDown = false;
		return 1;

	case WM_MBUTTONDOWN:
	case WM_MBUTTONDBLCLK:
		*isDown = true;
		return 2;

	case WM_MBUTTONUP:
		*isDown = false;
		return 2;

	case WM_XBUTTONDOWN:
	case WM_XBUTTONDBLCLK:
		*isDown = true;
		return HIWORD(wParam) == XBUTTON1 ? 3 :
			(HIWORD(wParam) == XBUTTON2 ? 4 : -1);

	case WM_XBUTTONUP:
		*isDown = false;
		return HIWORD(wParam) == XBUTTON1 ? 3 :
			(HIWORD(wParam) == XBUTTON2 ? 4 : -1);

	default:
		return -1;
	}
}

bool IsMouseMotionMessage(UINT message)
{
	switch (message)
	{
	case WM_MOUSEMOVE:
	case WM_MOUSEHOVER:
	case WM_MOUSELEAVE:
	case WM_NCMOUSEMOVE:
	case WM_NCMOUSELEAVE:
		return true;

	default:
		return false;
	}
}

bool IsScrollMessage(UINT message)
{
	return message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL;
}

bool IsRawInputBlocked(LPARAM lParam, std::uint32_t blockMask)
{
	RAWINPUTHEADER header = {};
	UINT headerSize = sizeof(header);
	const UINT headerResult = GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_HEADER, &header, &headerSize, sizeof(RAWINPUTHEADER));

	if (headerResult == static_cast<UINT>(-1))
		return false;

	if (header.dwType == RIM_TYPEKEYBOARD)
		return (blockMask & GAME_INPUT_BLOCK_KEYBOARD) != 0;

	if (header.dwType == RIM_TYPEHID)
		return (blockMask & GAME_INPUT_BLOCK_ALL) == GAME_INPUT_BLOCK_ALL;

	if (header.dwType != RIM_TYPEMOUSE)
		return false;

	const std::uint32_t mouseBlockMask = GAME_INPUT_BLOCK_MOUSE | GAME_INPUT_BLOCK_MOUSE_BUTTONS | GAME_INPUT_BLOCK_SCROLL;
	if ((blockMask & mouseBlockMask) == 0)
		return false;

	RAWINPUT raw = {};
	UINT rawSize = sizeof(raw);
	const UINT rawResult = GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT, &raw, &rawSize, sizeof(RAWINPUTHEADER));

	if (rawResult == static_cast<UINT>(-1) || raw.header.dwType != RIM_TYPEMOUSE)
		return false;

	const RAWMOUSE& mouse = raw.data.mouse;
	const USHORT buttonFlags = mouse.usButtonFlags;
	const USHORT allButtonFlags =
		RI_MOUSE_BUTTON_1_DOWN | RI_MOUSE_BUTTON_1_UP |
		RI_MOUSE_BUTTON_2_DOWN | RI_MOUSE_BUTTON_2_UP |
		RI_MOUSE_BUTTON_3_DOWN | RI_MOUSE_BUTTON_3_UP |
		RI_MOUSE_BUTTON_4_DOWN | RI_MOUSE_BUTTON_4_UP |
		RI_MOUSE_BUTTON_5_DOWN | RI_MOUSE_BUTTON_5_UP;

	const bool hasMotion = mouse.lLastX != 0 || mouse.lLastY != 0;
	const bool hasButtons = (buttonFlags & allButtonFlags) != 0;
	const bool hasScroll = (buttonFlags & (RI_MOUSE_WHEEL | RI_MOUSE_HWHEEL)) != 0;

	return ((blockMask & GAME_INPUT_BLOCK_MOUSE) && hasMotion) ||
		((blockMask & GAME_INPUT_BLOCK_MOUSE_BUTTONS) && hasButtons) ||
		((blockMask & GAME_INPUT_BLOCK_SCROLL) && hasScroll);
}

void ResetGameInputState()
{
	std::memset(forwarded_keys, 0, sizeof(forwarded_keys));
	std::memset(captured_keys, 0, sizeof(captured_keys));
	std::memset(forwarded_mouse_buttons, 0, sizeof(forwarded_mouse_buttons));
	std::memset(captured_mouse_buttons, 0, sizeof(captured_mouse_buttons));
}

LRESULT CALLBACK GameInputSubclassProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData)
{
	(void)dwRefData;

	// Key-up messages are not guaranteed after focus is lost.
	if (message == WM_KILLFOCUS || (message == WM_ACTIVATEAPP && !wParam))
	{
		ResetGameInputState();
		return DefSubclassProc(hWnd, message, wParam, lParam);
	}

	if (message == WM_NCDESTROY)
	{
		ResetGameInputState();
		RemoveWindowSubclass(hWnd, GameInputSubclassProc, uIdSubclass);
		return DefSubclassProc(hWnd, message, wParam, lParam);
	}

	const std::uint32_t blockMask = GetGameInputBlockMask();
	const bool blockKeyboard = (blockMask & GAME_INPUT_BLOCK_KEYBOARD) != 0;
	const bool blockMouseMotion = (blockMask & GAME_INPUT_BLOCK_MOUSE) != 0;
	const bool blockMouseButtons = (blockMask & GAME_INPUT_BLOCK_MOUSE_BUTTONS) != 0;
	const bool blockScroll = (blockMask & GAME_INPUT_BLOCK_SCROLL) != 0;

	if (message == WM_INPUT && blockMask != GAME_INPUT_BLOCK_NONE && IsRawInputBlocked(lParam, blockMask))
	{
		if (GET_RAWINPUT_CODE_WPARAM(wParam) == RIM_INPUT)
			DefWindowProc(hWnd, message, wParam, lParam);
		return 0;
	}

	bool mouseButtonDown = false;
	const int mouseButton = GetMouseButtonIndex(message, wParam, &mouseButtonDown);

	if (mouseButton >= 0)
	{
		const LRESULT handledResult = mouseButton >= 3 ? TRUE : 0;

		if (blockMouseButtons)
		{
			if (mouseButtonDown)
			{
				if (captured_mouse_buttons[mouseButton])
					return handledResult;

				if (!forwarded_mouse_buttons[mouseButton])
					captured_mouse_buttons[mouseButton] = true;

				return handledResult;
			}

			if (captured_mouse_buttons[mouseButton])
			{
				captured_mouse_buttons[mouseButton] = false;
				return handledResult;
			}

			if (forwarded_mouse_buttons[mouseButton])
			{
				forwarded_mouse_buttons[mouseButton] = false;
				return DefSubclassProc(hWnd, message, wParam, lParam);
			}

			return handledResult;
		}

		if (mouseButtonDown)
		{
			if (captured_mouse_buttons[mouseButton])
				return handledResult;
			forwarded_mouse_buttons[mouseButton] = true;
		}
		else if (forwarded_mouse_buttons[mouseButton])
		{
			forwarded_mouse_buttons[mouseButton] = false;
		}
		else if (captured_mouse_buttons[mouseButton])
		{
			captured_mouse_buttons[mouseButton] = false;
			return handledResult;
		}
	}

	if (blockMouseMotion && IsMouseMotionMessage(message))
		return 0;

	if (blockScroll && IsScrollMessage(message))
		return 0;

	if (message == WM_CONTEXTMENU)
	{
		const bool fromMouse = lParam != -1;
		if ((fromMouse && blockMouseButtons) || (!fromMouse && blockKeyboard))
			return 0;
	}

	// Keep the normal system close shortcut (Alt+F4) available.
	if (message == WM_SYSKEYDOWN && wParam == VK_F4)
	{
		forwarded_keys[VK_F4] = true;
		return DefSubclassProc(hWnd, message, wParam, lParam);
	}

	if (blockKeyboard)
	{
		switch (message)
		{
		case WM_CHAR:
		case WM_SYSCHAR:
		case WM_DEADCHAR:
		case WM_SYSDEADCHAR:
			return 0;

		case WM_UNICHAR:
			return (wParam == UNICODE_NOCHAR) ? TRUE : 0;
		}
	}

	if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN)
	{
		const UINT vk = static_cast<UINT>(wParam);
		if (vk < 256 && captured_keys[vk])
			return 0;

		if (blockKeyboard)
		{
			if (vk < 256 && !forwarded_keys[vk])
				captured_keys[vk] = true;
			return 0;
		}

		if (vk < 256)
			forwarded_keys[vk] = true;
	}

	if (message == WM_KEYUP || message == WM_SYSKEYUP)
	{
		const UINT vk = static_cast<UINT>(wParam);
		if (vk < 256)
		{
			if (captured_keys[vk])
			{
				captured_keys[vk] = false;
				return 0;
			}

			if (forwarded_keys[vk])
			{
				forwarded_keys[vk] = false;
				return DefSubclassProc(hWnd, message, wParam, lParam);
			}

			if (blockKeyboard)
				return 0;
		}
		else if (blockKeyboard)
		{
			return 0;
		}
	}

	return DefSubclassProc(hWnd, message, wParam, lParam);
}
} // namespace

void InstallGameInputSubclass(HWND hWnd)
{
	if (hWnd == nullptr || !IsWindow(hWnd))
		return;

	DWORD_PTR existingData = 0;
	if (GetWindowSubclass(hWnd, GameInputSubclassProc, GAME_INPUT_SUBCLASS_ID, &existingData))
		return;

	SetWindowSubclass(hWnd, GameInputSubclassProc, GAME_INPUT_SUBCLASS_ID, 0);
}
