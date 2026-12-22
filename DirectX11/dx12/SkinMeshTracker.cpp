#include "SkinMeshTracker.h"
#include "Dx12CommandQueue.h"

SkinMeshTracker dx12_skin_meshes;

void SkinMeshTracker::Reset(UINT64 config)
{
	std::lock_guard lock(mutex);
	generation = config;
	producers.clear();
	associations.clear();
}

// Command lists may be recorded concurrently, reset without submission or replayed.
// Only queue submission establishes which dispatch a vertex fetch can observe.
void SkinMeshTracker::Submit(std::span<const SkinObservation> observations, ID3D12CommandQueue *queue, UINT64 order, UINT frame)
{
	std::lock_guard lock(mutex);
	// A truncated recording can hide an overwrite or a conflicting UV stream.
	if (observations.size() > limit) {
		producers.clear();
		associations.clear();
		return;
	}
	for (const auto &event : observations) {
		if (event.generation != generation)
			continue;
		auto producer = producers.find(event.output_va);
		if (const auto *write = std::get_if<std::optional<SkinMesh>>(&event.binding)) {
			if (!*write || !event.output_serial) {
				if (producer != producers.end())
					producers.erase(producer);
			} else if (producer != producers.end() || producers.size() < limit) {
				producers.insert_or_assign(event.output_va, Producer{**write, event.output_serial, queue, order, frame});
			}
			continue;
		}
		if (producer == producers.end())
			continue;
		const auto &source = producer->second;
		const auto &mesh = source.mesh;
		if (source.serial != event.output_serial || event.stride != mesh.stride || event.bytes != UINT64(mesh.count) * mesh.stride
		    || frame - source.frame > 1 || !Dx12QueueAfter(queue, source.queue, source.order))
			continue;
		using State = Association::State;
		const auto &uv = std::get<SkinTexcoord>(event.binding);
		auto known = associations.find(mesh);
		if (!uv.hash || uv.bytes != UINT64(mesh.count) * uv.stride) {
			if (known != associations.end() && known->second.state == State::Available)
				known->second.state = State::Unavailable;
			continue;
		}
		if (known == associations.end()) {
			if (associations.size() < limit)
				associations.emplace(mesh, Association{uv, frame});
		} else if (known->second.state == State::Conflict || !known->second.uv.SameView(uv)) {
			known->second.state = State::Conflict;
			known->second.frame = frame;
		} else {
			known->second = {uv, frame};
		}
	}
}

std::optional<SkinTexcoord> SkinMeshTracker::Lookup(const SkinMesh &mesh, UINT frame)
{
	std::lock_guard lock(mutex);
	auto found = associations.find(mesh);
	if (found == associations.end() || found->second.state != Association::State::Available ||
		frame - found->second.frame > idle_frames)
		return std::nullopt;
	return found->second.uv;
}

void SkinMeshTracker::Expire(UINT frame)
{
	std::lock_guard lock(mutex);
	std::erase_if(producers, [frame](const auto &item) { return frame - item.second.frame > 1; });
	std::erase_if(associations, [frame](const auto &item) { return frame - item.second.frame > idle_frames; });
}
