#pragma once

#include <map>
#include "VkCommon.h"

// The space of a block of memory, given out and taken back in any order: the
// first free range it fits in, and what is taken back joins those next to it
struct BlockSpace {
	// By offset, none of them touching another
	std::map<VkDeviceSize, VkDeviceSize> free;
	VkDeviceSize taken;

	void init(VkDeviceSize size)
	{
		free.clear();
		free[0] = size;
		taken = 0;
	}

	bool take(VkDeviceSize bytes, VkDeviceSize alignment, VkDeviceSize *offset)
	{
		for (auto range = free.begin(); range != free.end(); ++range) {
			VkDeviceSize first = range->first, end = range->first + range->second;
			VkDeviceSize start = (first + alignment - 1) / alignment * alignment;

			if (start + bytes > end)
				continue;
			free.erase(range);
			if (start > first)
				free[first] = start - first;
			if (start + bytes < end)
				free[start + bytes] = end - start - bytes;
			taken += bytes;
			*offset = start;
			return true;
		}
		return false;
	}

	void give_back(VkDeviceSize offset, VkDeviceSize bytes)
	{
		auto next = free.lower_bound(offset);

		taken -= bytes;
		if (next != free.end() && offset + bytes == next->first) {
			bytes += next->second;
			next = free.erase(next);
		}
		if (next != free.begin()) {
			auto previous = std::prev(next);

			if (previous->first + previous->second == offset) {
				previous->second += bytes;
				return;
			}
		}
		free.emplace_hint(next, offset, bytes);
	}
};
