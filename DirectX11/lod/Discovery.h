#pragma once

#include "Observation.h"
#include <memory>

struct LodLevel {
	static constexpr unsigned limit = 8;
	LodIndex index{};
	unsigned trips = 0;
	bool visited = false;
	bool cached = false;
	uint32_t attempted = 0;
	unsigned retry_delay = 0;
	std::shared_ptr<struct LodMeshCheck> check;

	bool verified() const { return trips == 2; }
};

template<class Level = LodLevel>
struct LodTransition {
	LodIndex source{}, last{};
	uint32_t frame = 0;
	bool conflict = false;
	bool retry = false;
	std::vector<Level> levels;

	Level *find(const LodIndex &index)
	{
		if (!conflict)
			for (auto &level : levels)
				if (level.index == index)
					return &level;
		return nullptr;
	}

	Level *target(const LodIndex &index)
	{
		if (!index.hash || !index.count || !index.data_hash || !source.data_hash || index.first || source.first || index.instances != source.instances ||
		    index.width != source.width || index.hash == source.hash || index.count >= source.count)
			return nullptr;
		for (auto &level : levels) {
			if (level.index == index)
				return &level;
			if (level.index.hash == index.hash || level.index.count == index.count)
				return nullptr;
		}
		if (levels.size() == LodLevel::limit)
			return nullptr;
		auto &result = levels.emplace_back();
		result.index = index;
		return &result;
	}

	bool observe(const LodIndex &index, uint32_t current)
	{
		if (conflict)
			return false;
		bool confirmed = false;
		if (!source.hash) {
			source = index;
		} else if (index != last) {
			if (current == frame) {
				conflict = true;
			} else if (index == source) {
				// A round trip can pass the same level twice before returning to the anchor.
				for (auto &level : levels) {
					if (level.visited && !level.verified())
						confirmed |= ++level.trips == 2;
					level.visited = false;
				}
			} else if (auto *level = target(index)) {
				level->visited = true;
			} else {
				conflict = true;
			}
		}
		last = index;
		frame = current;
		return confirmed;
	}
};
