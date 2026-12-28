#pragma once

#include "WindowInput.h"
#include <algorithm>

struct MouseDrag {
	UINT buttons = 0;
	bool captured = false;

	void press(UINT mask, bool inside)
	{
		if (!buttons)
			captured = inside;
		buttons |= mask;
	}

	bool blocks_motion(bool inside) const
	{
		return buttons ? captured : inside;
	}
};

struct MouseCapture {
	static constexpr int buttons[] = { VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2 };
	static constexpr UINT masks[] = { MK_LBUTTON, MK_RBUTTON, MK_MBUTTON, MK_XBUTTON1, MK_XBUTTON2 };
	static constexpr UINT all_buttons = MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2;

	std::vector<MouseRegion> regions;
	WheelDeltas pending;
	MouseDrag drag, raw_drag;
	UINT held = 0, raw_held = 0;
	bool move = false;

	void publish(std::vector<MouseRegion> &next)
	{
		regions.swap(next);
		move = std::ranges::any_of(regions, [](const auto &region) { return region.input == MouseRegion::MOVE; });
	}

	void clear()
	{
		regions.clear();
		pending.clear();
		move = false;
	}

	const MouseRegion *hit(int input, POINT point, const RECT &client) const
	{
		if (!PtInRect(&client, point))
			return nullptr;
		float x = (float)point.x / client.right;
		float y = (float)point.y / client.bottom;
		for (auto it = regions.rbegin(); it != regions.rend(); ++it)
			if (it->input == input && x >= it->left && x <= it->right && y >= it->top && y <= it->bottom)
				return &*it;
		return nullptr;
	}

	bool wheel(POINT point, const RECT &client, int delta)
	{
		auto region = hit(MouseRegion::WHEEL, point, client);
		if (!region)
			return false;
		if (delta) {
			auto it = std::ranges::find(pending, region->wheel, &WheelDelta::target);
			if (it == pending.end())
				pending.push_back({region->wheel, delta});
			else
				it->delta += delta;
		}
		return true;
	}

	bool raw(const RAWMOUSE &mouse, POINT point, const RECT &client, bool no_legacy, bool web = false)
	{
		USHORT flags = mouse.usButtonFlags;
		bool motion = mouse.lLastX || mouse.lLastY || (mouse.usFlags & MOUSE_MOVE_ABSOLUTE);
		bool inside = move && hit(MouseRegion::MOVE, point, client);
		if (!flags)
			return motion && raw_drag.blocks_motion(web || inside);

		USHORT consumed = 0;
		if ((flags & RI_MOUSE_WHEEL) && (web || wheel(point, client, no_legacy ? (SHORT)mouse.usButtonData : 0)))
			consumed |= RI_MOUSE_WHEEL;
		UINT pressed = 0, released = 0;
		for (unsigned i = 0; i < ARRAYSIZE(buttons); ++i) {
			USHORT down = RI_MOUSE_BUTTON_1_DOWN << (2 * i);
			USHORT up = RI_MOUSE_BUTTON_1_UP << (2 * i);
			if (flags & down) {
				bool web_press = web && buttons[i] == VK_LBUTTON;
				raw_drag.press(masks[i], web_press || inside);
				raw_held &= ~masks[i];
				if (web_press || hit(buttons[i], point, client)) {
					pressed |= masks[i];
					consumed |= down;
				}
			}
			if (flags & up) {
				released |= masks[i];
				if ((raw_held | pressed) & masks[i])
					consumed |= up;
			}
		}
		bool block_move = raw_drag.blocks_motion(web || inside);
		raw_drag.buttons &= ~released;
		raw_held &= ~released;
		// A raw packet is indivisible. Button ownership takes priority over motion.
		if (consumed != flags || (flags == RI_MOUSE_WHEEL && motion && !block_move))
			return false;
		raw_held |= pressed & ~released;
		return true;
	}
};
