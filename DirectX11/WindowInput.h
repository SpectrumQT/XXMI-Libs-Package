#pragma once

#include <windows.h>
#include <cstdint>
#include <vector>

struct WheelTarget {
	uint32_t command;
	int panel;
	bool operator==(const WheelTarget &) const = default;
};

struct WheelDelta {
	WheelTarget target;
	int64_t delta;
};

using WheelDeltas = std::vector<WheelDelta>;

struct MouseRegion {
	// Outside the range of virtual key codes.
	static constexpr int MOVE = WM_MOUSEMOVE;
	static constexpr int WHEEL = WM_MOUSEWHEEL;
	int input;
	float left, top, right, bottom;
	WheelTarget wheel{};
};

struct PresentWindow {
	HWND hwnd = nullptr;
	struct IDXGISwapChain *swap_chain = nullptr;
	void retire() const;
	WheelDeltas take_wheel() const;
	void publish(std::vector<MouseRegion> &regions) const;
	void clear() const;
};

void ClearMouseRegions();
std::vector<RAWINPUTDEVICE> RegisteredRawDevices();
