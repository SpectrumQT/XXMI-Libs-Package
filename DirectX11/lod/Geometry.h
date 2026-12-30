#pragma once

#include "Observation.h"
#include <atomic>
#include <cstdlib>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>

using LodBytes = std::vector<uint8_t>;

struct LodGeometry {
	std::shared_ptr<const LodBytes> position, uv, blend, indices;
	uint32_t stride, uv_stride, index_width;
	uint32_t hashes[4];
	explicit operator bool() const { return position && uv && blend && indices; }
};

class LodSnapshots {
public:
	static void activate(std::shared_ptr<LodSnapshots> snapshots, uint32_t largest);
	static void capture(uint32_t hash, const void *data, uint64_t size)
	{
		if (size <= limit.load(std::memory_order_relaxed) && hash && data && size >= 6)
			if (auto snapshots = current.load())
				snapshots->keep(hash, data, uint32_t(size));
	}
	LodGeometry find(const LodObservation &entry);
private:
	static inline std::atomic<uint32_t> limit;
	static inline std::atomic<std::shared_ptr<LodSnapshots>> current;
	std::mutex mutex;
	struct Block {
		std::shared_ptr<const LodBytes> bytes;
		std::list<uint64_t>::iterator age;
	};
	std::list<uint64_t> ages;
	std::unordered_map<uint64_t, Block> contents;
	uint32_t retained = 0, frame = 0, copied = 0;
	void keep(uint32_t hash, const void *data, uint32_t size);
};

struct LodMeshCheck {
	enum class State { Pending, Ready, Incompatible };
	std::atomic<State> state{State::Pending};
	std::unique_ptr<void, decltype(&std::free)> weights{nullptr, std::free};

	static std::shared_ptr<LodMeshCheck> start(LodGeometry source, LodGeometry target,
		std::shared_ptr<const LodBytes> replacement);
};
