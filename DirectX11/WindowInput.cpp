#include "MouseCapture.h"

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <windowsx.h>
#include "desktop/DesktopOverlay.h"
#include "log.h"
#include "cursor.h"
#include "webui/Input.h"

using namespace DesktopProtocol;

std::vector<RAWINPUTDEVICE> RegisteredRawDevices()
{
	std::vector<RAWINPUTDEVICE> devices;
	UINT count = 0;
	if (GetRegisteredRawInputDevices(NULL, &count, sizeof(RAWINPUTDEVICE)) == (UINT)-1 || !count)
		return devices;
	devices.resize(count);
	UINT got = GetRegisteredRawInputDevices(devices.data(), &count, sizeof(RAWINPUTDEVICE));
	devices.resize(got == (UINT)-1 ? 0 : got);
	return devices;
}

namespace {

// The window procedure the subclass forwards to, set on every install and
// never removed, so that a message already inside input_proc while the
// subclass is removed still reaches the game
const wchar_t PROP_ORIGINAL[] = L"NahidaOverlayOriginalProc";
// Present while input_proc is in the window's chain of procedures
const wchar_t PROP_HOOKED[] = L"NahidaOverlayHooked";

std::atomic<HWND> desktop_window;
std::atomic<uint32_t> hook_generation;

struct WindowInput : MouseCapture {
	const PresentWindow *owner = nullptr;
	std::shared_ptr<WebUI::Document> web;
	std::vector<WebUI::Pointer> pointers;
	RECT bounds{};
	bool hover = false;
	bool web_down = false;
	bool web_held = false;

	bool interactive() const
	{
		return web && web->ready && !web->revoked && !IsRectEmpty(&bounds);
	}

	bool web_contains(POINT point) const
	{
		return interactive() && PtInRect(&bounds, point);
	}

	void cancel()
	{
		if (web)
			web->revoked = true;
		hover = web_down = false;
		pointers.clear();
	}

	void send(UINT msg, WPARAM wp, POINT p, bool movable = false)
	{
		UINT keys = LOWORD(wp) & (MK_SHIFT | MK_CONTROL);
		if (web_down)
			keys |= MK_LBUTTON;
		WebUI::Pointer event{msg, keys, msg == WM_MOUSEWHEEL ? GET_WHEEL_DELTA_WPARAM(wp) : 0, p, movable};
		if (msg == WM_MOUSEMOVE && !pointers.empty() && pointers.back().message == msg &&
				pointers.back().keys == keys && pointers.back().movable == movable) {
			pointers.back() = event;
			return;
		}
		if (pointers.size() == 512 || (pointers.empty() && !PostThreadMessageW(web->thread.load(), WM_NULL, 0, 0))) {
			cancel();
			return;
		}
		pointers.push_back(event);
	}

	void detach()
	{
		owner = nullptr;
		clear();
	}
};

std::mutex input_lock;
std::unordered_map<HWND, WindowInput> windows;
// SetCapture and GetCapture operate on the calling thread.
thread_local HWND mod_capture;

void capture_mouse(HWND hwnd)
{
	if (!GetCapture()) {
		SetCapture(hwnd);
		if (GetCapture() == hwnd)
			mod_capture = hwnd;
	}
}

void release_mouse(HWND hwnd)
{
	if (mod_capture == hwnd) {
		mod_capture = nullptr;
		if (GetCapture() == hwnd)
			ReleaseCapture();
	}
}

bool cursor_movable()
{
	CURSORINFO cursor{sizeof(cursor)};
	RECT clip;
	return CursorBypass_GetCursorInfo(&cursor) && (cursor.flags & CURSOR_SHOWING) &&
		!CursorIsHidden(cursor.hCursor) && GetClipCursor(&clip) &&
		clip.right - clip.left > 1 && clip.bottom - clip.top > 1;
}

// Legacy and raw streams can arrive in either order, or independently.
bool raw_mouse(HWND hwnd, LPARAM lp)
{
	RAWINPUT raw;
	UINT size = sizeof(raw);
	if (GetRawInputData((HRAWINPUT)lp, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) == (UINT)-1
			|| raw.header.dwType != RIM_TYPEMOUSE)
		return false;
	const auto &mouse = raw.data.mouse;
	bool no_legacy = false;
	if (mouse.usButtonFlags & RI_MOUSE_WHEEL) {
		// Filter both streams but only count raw deltas when Windows suppresses legacy messages.
		for (const auto &device : RegisteredRawDevices()) {
			if (device.usUsagePage == 1 && device.usUsage == 2 &&
					(device.dwFlags & RIDEV_NOLEGACY) == RIDEV_NOLEGACY) {
				no_legacy = true;
				break;
			}
		}
	}
	std::lock_guard lock(input_lock);
	auto it = windows.find(hwnd);
	if (it == windows.end())
		return false;
	auto &input = it->second;
	if (!mouse.usButtonFlags && !input.move && !input.web && !input.raw_drag.buttons)
		return false;
	DWORD pos = GetMessagePos();
	POINT point = {GET_X_LPARAM(pos), GET_Y_LPARAM(pos)};
	MapWindowPoints(nullptr, hwnd, &point, 1);
	RECT client = {};
	CursorBypass_GetClientRect(hwnd, &client);
	bool web = input.web_contains(point) && cursor_movable();
	if (web && (no_legacy || (mouse.usButtonFlags & (RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_LEFT_BUTTON_UP)) &&
			(mouse.usButtonFlags & ~(RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_LEFT_BUTTON_UP | RI_MOUSE_WHEEL)))) {
		input.cancel();
		web = false;
	}
	return input.raw(mouse, point, client, no_legacy, web);
}

bool mod_input(HWND hwnd, UINT msg, WPARAM &wp, LPARAM lp, LRESULT &result)
{
	if (msg == WM_KILLFOCUS && wp && IsChild(hwnd, HWND(wp))) {
		DWORD process = 0;
		DWORD thread = GetWindowThreadProcessId(HWND(wp), &process);
		std::lock_guard lock(input_lock);
		auto it = windows.find(hwnd);
		if (it != windows.end() && it->second.interactive() &&
				(thread == it->second.web->thread || (process && process == it->second.web->browser))) {
			// A composition control can focus its hidden child while processing a click.
			PostMessageW(hwnd, WM_NULL, wp, LPARAM(it->second.web->generation));
			result = 0;
			return true;
		}
	}
	if (msg == WM_NULL && lp && wp && GetFocus() == HWND(wp) && IsChild(hwnd, HWND(wp))) {
		std::unique_lock lock(input_lock);
		auto it = windows.find(hwnd);
		if (it != windows.end() && it->second.web && it->second.web->generation == uint64_t(lp)) {
			lock.unlock();
			SetFocus(hwnd);
		}
	}
	if (msg == WM_KILLFOCUS || (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE)
			|| (msg == WM_ACTIVATEAPP && !wp) || msg == WM_NCDESTROY) {
		{
			std::lock_guard lock(input_lock);
			if (auto it = windows.find(hwnd); it != windows.end())
				it->second.cancel();
			if (msg == WM_NCDESTROY) {
				windows.erase(hwnd);
				if (desktop_window == hwnd) {
					desktop_window = nullptr;
					DesktopOverlayWindowDetached();
				}
			} else if (auto it = windows.find(hwnd); it != windows.end()) {
				it->second = {};
			}
		}
		release_mouse(hwnd);
		return false;
	}
	if (msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE) {
		{
			std::lock_guard lock(input_lock);
			if (auto it = windows.find(hwnd); it != windows.end() && it->second.web_down)
				it->second.cancel();
		}
		if (msg == WM_CANCELMODE)
			release_mouse(hwnd);
		if (mod_capture == hwnd)
			mod_capture = nullptr;
		if ((HWND)lp && (HWND)lp != hwnd) {
			std::lock_guard lock(input_lock);
			if (auto it = windows.find(hwnd); it != windows.end()) {
				it->second.drag = {};
				it->second.raw_drag = {};
			}
		}
	}
	if (msg == WM_SIZE || msg == WM_DPICHANGED || msg == WM_MOUSELEAVE) {
		std::lock_guard lock(input_lock);
		if (auto it = windows.find(hwnd); it != windows.end() && it->second.web) {
			auto &input = it->second;
			if (input.hover && !input.web_down && input.interactive()) {
				input.send(WM_MOUSELEAVE, 0, {});
				input.hover = false;
			}
			if (msg != WM_MOUSELEAVE) {
				input.bounds = {};
				if (input.web_down || (msg == WM_SIZE && wp == SIZE_MINIMIZED))
					input.cancel();
			}
		}
	}
	if (msg == WM_INPUT && GET_RAWINPUT_CODE_WPARAM(wp) == RIM_INPUT && raw_mouse(hwnd, lp)) {
		result = DefWindowProcW(hwnd, msg, wp, lp);
		return true;
	}
	if (msg < WM_MOUSEFIRST || msg > WM_MOUSELAST)
		return false;

	uint8_t button = 0;
	bool down = false;
	bool button_message = MouseButtonMessage(msg, wp, &button, &down);
	RECT client = {};
	POINT point = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
	if (msg == WM_MOUSEWHEEL)
		MapWindowPoints(nullptr, hwnd, &point, 1);
	if ((button_message && down) || msg == WM_MOUSEWHEEL)
		CursorBypass_GetClientRect(hwnd, &client);

	std::unique_lock lock(input_lock);
	auto it = windows.find(hwnd);
	if (it == windows.end())
		return false;
	auto &input = it->second;
	UINT pressed = LOWORD(wp) & MouseCapture::all_buttons;
	// After losing capture another window may have received the release.
	if (mod_capture != hwnd)
		input.drag.buttons &= pressed;
	bool over_panel = input.web_contains(point);
	bool movable = (over_panel || input.web_down) && cursor_movable();
	bool inside = over_panel && movable;
	bool web_press = inside && button == BUTTON_LEFT && down;
	bool web_release = input.web_down && button == BUTTON_LEFT && !down;
	bool web_move = msg == WM_MOUSEMOVE && (input.web_down || (inside && !pressed && !input.drag.buttons));
	bool web_wheel = inside && msg == WM_MOUSEWHEEL;
	if (input.interactive()) {
		if (web_press || web_release || web_move || web_wheel) {
			if (!input.hover) {
				TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd};
				TrackMouseEvent(&track);
				input.hover = true;
			}
			if (web_press || web_release)
				input.web_down = web_press;
			input.send(msg, wp, point, movable);
		}
		if (input.hover && !inside && !input.web_down) {
			input.send(WM_MOUSELEAVE, 0, {});
			input.hover = false;
		}
	}
	bool consume = false;
	if (button_message) {
		unsigned i = button - BUTTON_LEFT;
		UINT mask = MouseCapture::masks[i];
		if (button == BUTTON_LEFT)
			input.web_held = web_press;
		if (down) {
			if (!input.drag.buttons && (pressed & ~mask))
				input.drag = { pressed & ~mask, false };
			input.drag.press(mask, web_press || (input.move && input.hit(MouseRegion::MOVE, point, client)));
			consume = web_press || input.hit(MouseCapture::buttons[i], point, client) != nullptr;
		} else {
			input.drag.buttons &= ~mask;
			consume = (input.held & mask) != 0;
		}
		if (down && consume)
			input.held |= mask;
		else
			input.held &= ~mask;
	} else if (msg == WM_MOUSEMOVE) {
		if (web_move)
			consume = true;
		else if (input.drag.buttons)
			consume = input.drag.captured;
		else if (input.move && !pressed && CursorBypass_GetClientRect(hwnd, &client))
			consume = input.hit(MouseRegion::MOVE, point, client) != nullptr;
	} else if (msg == WM_MOUSEWHEEL) {
		consume = web_wheel || input.wheel(point, client, GET_WHEEL_DELTA_WPARAM(wp));
	}
	if (mod_capture != hwnd)
		input.held &= pressed;
	wp &= ~WPARAM(input.held);
	bool finished = !input.held;
	lock.unlock();

	if (button_message && down && consume)
		capture_mouse(hwnd);
	else if (finished)
		release_mouse(hwnd);
	if (consume)
		result = button >= BUTTON_BACK ? TRUE : 0;
	return consume;
}

LRESULT CALLBACK input_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	WNDPROC original = (WNDPROC)GetPropW(hwnd, PROP_ORIGINAL);
	LRESULT result;
	WPARAM buttons_down = LOWORD(wp);
	if ((hwnd != desktop_window.load() || !DesktopOverlayInput(hwnd, msg, wp, lp, hook_generation.load(), &result))
			&& !mod_input(hwnd, msg, wp, lp, result))
		result = original ? CallWindowProcW(original, hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);

	// The game or Desktop may release capture at the end of its own drag.
	if (msg == WM_LBUTTONUP || msg == WM_RBUTTONUP || msg == WM_MBUTTONUP || msg == WM_XBUTTONUP) {
		std::unique_lock lock(input_lock);
		auto it = windows.find(hwnd);
		if (it != windows.end() && (it->second.held & buttons_down)) {
			lock.unlock();
			capture_mouse(hwnd);
		}
	}
	return result;
}

} // namespace

bool MouseButtonMessage(UINT msg, WPARAM wp, uint8_t *button, bool *down)
{
	switch (msg) {
	case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: *button = BUTTON_LEFT; *down = true; return true;
	case WM_LBUTTONUP: *button = BUTTON_LEFT; *down = false; return true;
	case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: *button = BUTTON_RIGHT; *down = true; return true;
	case WM_RBUTTONUP: *button = BUTTON_RIGHT; *down = false; return true;
	case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: *button = BUTTON_MIDDLE; *down = true; return true;
	case WM_MBUTTONUP: *button = BUTTON_MIDDLE; *down = false; return true;
	case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK: case WM_XBUTTONUP:
		*button = GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? BUTTON_BACK : BUTTON_FORWARD;
		*down = msg != WM_XBUTTONUP;
		return true;
	}
	return false;
}

static WindowInput *hook_window(HWND window)
{
	if (auto it = windows.find(window); it != windows.end())
		return &it->second;
	if (!window || !IsWindow(window))
		return nullptr;
	// Still in the chain from an earlier capture, under a subclass made after
	// ours: installing again would make the chain call itself
	if (!GetPropW(window, PROP_HOOKED)) {
		LONG_PTR current = GetWindowLongPtrW(window, GWLP_WNDPROC);
		if (!current || !SetPropW(window, PROP_ORIGINAL, (HANDLE)current) || !SetPropW(window, PROP_HOOKED, (HANDLE)1)) {
			LogInfo("Window input: cannot subclass window %p: %lu\n", window, GetLastError());
			return nullptr;
		}
		SetLastError(0);
		LONG_PTR previous = SetWindowLongPtrW(window, GWLP_WNDPROC, (LONG_PTR)input_proc);
		if (!previous && GetLastError()) {
			LogInfo("Window input: cannot subclass window %p: %lu\n", window, GetLastError());
			RemovePropW(window, PROP_HOOKED);
			return nullptr;
		}
		if (previous != current)
			SetPropW(window, PROP_ORIGINAL, (HANDLE)previous);
	}
	auto &input = windows.try_emplace(window).first->second;
	for (unsigned i = 0; i < ARRAYSIZE(MouseCapture::buttons); ++i)
		if (GetAsyncKeyState(MouseCapture::buttons[i]) < 0)
			input.raw_drag.press(MouseCapture::masks[i], false);
	return &input;
}

static void try_unhook(HWND hwnd)
{
	auto it = windows.find(hwnd);
	if (it == windows.end())
		return;
	bool valid = IsWindow(hwnd);
	if (hwnd == desktop_window.load()) {
		if (valid && DesktopOverlayNeedsWindow())
			return;
		desktop_window = nullptr;
		DesktopOverlayWindowDetached();
	}
	const auto &input = it->second;
	// Raw motion has no held-button mask to recover a game drag when a region reopens.
	if (valid && (input.web || input.owner || input.held || input.raw_held || input.raw_drag.buttons ||
			(input.drag.buttons && input.drag.captured)))
		return;
	windows.erase(it);
	if (!valid)
		return;
	// Under a subclass made after ours, input_proc stays in the chain and
	// passes everything on
	if (GetWindowLongPtrW(hwnd, GWLP_WNDPROC) != (LONG_PTR)input_proc)
		return;
	if (SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)GetPropW(hwnd, PROP_ORIGINAL)))
		RemovePropW(hwnd, PROP_HOOKED);
}

HWND InputWindow()
{
	return desktop_window.load();
}

bool WebUI::Attach(const std::shared_ptr<Document> &document)
{
	for (auto &device : RegisteredRawDevices())
		if (device.usUsagePage == 1 && device.usUsage == 2 && (device.dwFlags & RIDEV_NOLEGACY) == RIDEV_NOLEGACY)
			return false;
	std::lock_guard lock(input_lock);
	auto input = hook_window(document->window);
	if (!input || (input->web && !input->web->revoked))
		return false;
	input->cancel();
	input->bounds = {};
	input->web = document;
	return true;
}

void WebUI::Detach(const Document &document)
{
	std::lock_guard lock(input_lock);
	auto it = windows.find(document.window);
	if (it != windows.end() && it->second.web.get() == &document) {
		it->second.cancel();
		it->second.web.reset();
		try_unhook(document.window);
	}
}

void WebUI::SetBounds(const Document &document, RECT rect)
{
	std::lock_guard lock(input_lock);
	auto it = windows.find(document.window);
	if (it != windows.end() && it->second.web.get() == &document)
		it->second.bounds = rect;
}

void WebUI::TakePointers(const Document &document, std::vector<Pointer> &events)
{
	events.clear();
	std::lock_guard lock(input_lock);
	auto it = windows.find(document.window);
	if (it != windows.end() && it->second.web.get() == &document)
		events.swap(it->second.pointers);
}

bool WebUI::OwnsLeftButton()
{
	std::lock_guard lock(input_lock);
	return std::ranges::any_of(windows, [](const auto &entry) {
		return entry.second.web_held && (entry.second.held & MK_LBUTTON);
	});
}

std::unique_lock<std::mutex> HookDesktopInputWindow(HWND window)
{
	std::unique_lock lock(input_lock);
	HWND previous = desktop_window.load();
	if (previous && previous != window) {
		try_unhook(previous);
		if (desktop_window.load()) {
			LogInfo("Window input: window %p still restores its input, capture of %p refused\n",
				previous, window);
			return {};
		}
	}
	auto input = hook_window(window);
	if (!input)
		return {};
	input->pending.clear();
	input->drag = input->raw_drag = {};
	if (previous != window) {
		hook_generation++;
		desktop_window = window;
	}
	return lock;
}

void TryUnhookInputWindow()
{
	std::lock_guard lock(input_lock);
	try_unhook(desktop_window.load());
}

void ClearMouseRegions()
{
	std::lock_guard lock(input_lock);
	for (auto it = windows.begin(); it != windows.end();) {
		it->second.detach();
		it->second.drag = it->second.raw_drag = {};
		try_unhook((it++)->first);
	}
}

void PresentWindow::clear() const
{
	std::lock_guard lock(input_lock);
	auto it = windows.find(hwnd);
	if (it == windows.end())
		return;
	if (it->second.owner == this)
		it->second.detach();
	try_unhook(hwnd);
}

void PresentWindow::retire() const
{
	clear();
	std::lock_guard lock(input_lock);
	auto it = windows.find(hwnd);
	if (it != windows.end() && it->second.web && it->second.web->presenter == reinterpret_cast<uintptr_t>(this))
		it->second.cancel();
}

void PresentWindow::publish(std::vector<MouseRegion> &next) const
{
	if (next.empty() || !hwnd) {
		clear();
		return;
	}
	std::lock_guard lock(input_lock);
	if (auto input = hook_window(hwnd)) {
		if (input->owner != this)
			input->pending.clear();
		input->publish(next);
		input->owner = this;
	}
}

WheelDeltas PresentWindow::take_wheel() const
{
	std::lock_guard lock(input_lock);
	auto it = windows.find(hwnd);
	if (it == windows.end() || it->second.owner != this)
		return {};
	return std::move(it->second.pending);
}
