#include "RayMesh.h"

#include <algorithm>

#include "Dx12CommandQueue.h"

namespace Dx12Ray {

bool Write::Overlaps(BufferSpan span) const
{
	if (resource != span.start.resource)
		return false;
	if (!bytes)
		return true;
	return address < span.start.address ? span.start.address - address < bytes : address - span.start.address < span.bytes;
}

std::array<BufferSpan, 3> RasterHistory::Part::Inputs() const
{
	auto output = geometry.vertices;
	output.address += UINT64(first) * geometry.stride;
	return {source, index_buffer, BufferSpan{output, UINT64(vertices) * geometry.stride}};
}

bool RasterHistory::Unchanged(const Entry &entry) const
{
	return std::ranges::all_of(entry.part.Inputs(), [&](const auto &span) { return writes.at(span) <= entry.version; });
}

void RasterHistory::Advance(UINT now, UINT config)
{
	if (!config || config != generation || now - frame > 2) {
		parts.clear();
		writes.clear();
		latest = version = 0;
	} else if (now != frame) {
		std::erase_if(parts, [&](const auto &entry) {
			const auto &stored = entry.second;
			return now - stored.part.last_bound.value_or(stored.frame) > 2 || !Unchanged(stored);
		});
		writes.clear();
		for (const auto &[key, entry] : parts)
			for (auto span : entry.part.Inputs())
				writes.try_emplace(span);
	}
	frame = now;
	generation = config;
}

bool RasterHistory::Begin(UINT now, UINT config, UINT64 order)
{
	Advance(now, config);
	if (!config)
		return false;
	if (order < latest) {
		parts.clear();
		writes.clear();
		return false;
	}
	latest = order;
	return true;
}

void RasterHistory::Apply(const Write &write)
{
	++version;
	for (auto it = writes.lower_bound({{write.resource, 0}, 0}); it != writes.end(); ++it) {
		const auto &start = it->first.start;
		if (start.resource != write.resource ||
				(write.bytes && start.address >= write.address && start.address - write.address >= write.bytes))
			break;
		if (write.Overlaps(it->first))
			it->second = version;
	}
}

void RasterHistory::Insert(Part part)
{
	const auto key = part.geometry;
	for (auto span : part.Inputs())
		writes.try_emplace(span);
	parts.insert_or_assign(key, Entry{std::move(part), frame, version});
}

RasterHistory::Pair RasterHistory::Resolve(Location draw, const Geometry &geometry, Range previous,
		std::optional<UINT> delayed_frame)
{
	auto rejection = [&](const Entry &entry) -> const char* {
		const auto &part = entry.part;
		const auto &build = part.build;
		if (build.order > draw.order || (build.order == draw.order && (build.index > draw.index ||
				(build.index == draw.index && build.ordinal >= draw.ordinal))) ||
				!Dx12QueueAfter(draw.queue, build.queue, build.order))
			return "pose_order";
		return Unchanged(entry) ? nullptr : "pose_overwritten";
	};
	auto it = parts.find(geometry);
	if (it == parts.end())
		return {nullptr, nullptr, "missing_build"};
	auto &entry = it->second;
	auto *current = &entry.part;
	if (auto reason = rejection(entry))
		return {nullptr, nullptr, reason};
	if (delayed_frame && (*delayed_frame != frame - 1 || current->replayed))
		return {nullptr, nullptr, "delayed_replay"};
	const bool distinct = previous.resource && previous != geometry.vertices;
	auto prior = geometry;
	prior.vertices = previous;
	auto other = distinct ? parts.find(prior) : parts.end();
	if (entry.frame != frame) {
		if (other != parts.end() && frame - other->second.frame < frame - entry.frame)
			return {nullptr, nullptr, "pose_rotated"};
		// An unchanged output can span several draws without another BLAS build.
		// Only a successful binding can extend the initial Present overlap.
		const bool recent = entry.frame == frame - 1 && frame - current->recorded_frame <= 2;
		// Without a distinct previous stream, a buffer rotation cannot be
		// ruled out beyond the initial Present overlap.
		if (current->replayed || (!recent && (!distinct || !current->last_bound || frame - *current->last_bound > 1)))
			return {nullptr, nullptr, "pose_expired"};
		return {current, nullptr};
	}
	// An extra Present between skin updates does not invalidate the explicitly
	// bound previous stream. All input ranges must still be unchanged.
	const Part *history = other != parts.end() && other->second.frame != frame && !rejection(other->second)
		? &other->second.part : nullptr;
	if (history && (current->source != history->source || current->index_buffer != history->index_buffer ||
			current->section != history->section ||
			current->first != history->first || current->vertices != history->vertices))
		history = nullptr;
	return {current, history};
}

GeometryHistory::Snapshots GeometryHistory::Submit(std::span<const Change> changes, Location submission, UINT config)
{
	Snapshots snapshots;
	if (!config || generation != config || latest > submission.order) {
		builds.clear();
		generation = config;
		if (!config || latest > submission.order)
			return snapshots;
	}
	latest = submission.order;
	size_t remaining = limit;
	auto visible = [&](const Build &build) {
		return Dx12QueueAfter(submission.queue, build.writer.queue, build.writer.order);
	};
	for (const auto &[dst, src, count, snapshot] : changes) {
		if (!dst.address) {
			builds.clear();
			continue;
		}
		UINT slots = count;
		if (src.address) {
			auto it = builds.find(src.address);
			slots = it != builds.end() && it->second.resource == src.resource && visible(it->second) ?
				it->second.count : 0;
		}
		if (slots && dst.resource) {
			if (builds.size() == limit && !builds.contains(dst.address))
				builds.clear();
			builds.insert_or_assign(dst.address, Build{dst.resource, slots, submission});
		} else
			builds.erase(dst.address);
		if (snapshot && builds.size() <= remaining) {
			auto &layout = snapshots[snapshot];
			layout.reserve(builds.size());
			remaining -= builds.size();
			for (auto &[address, build] : builds)
				if (visible(build))
					layout.push_back({{build.resource, address}, build.count});
		}
	}
	return snapshots;
}

// Only dependencies known before recording the consumer can authorize it.
// Keep the native builds and both UAV barriers adjacent through the call.
std::optional<Recording::SceneInputs> Recording::VisibilityInputs(UINT64 skin, UINT draw, UINT dispatch, UINT ordinal) const
{
	if (commands.size() != 7 || commands[3].ordinal + 3 != ordinal || commands.back().ordinal != ordinal)
		return {};
	const auto *producer = std::get_if<Skin>(&commands[0].command);
	const auto *write = std::get_if<Write>(&commands[1].command);
	const auto *surface = std::get_if<Surface>(&commands[2].command);
	if (!producer || !write || !surface || !skin || producer->pose.skin != skin ||
			producer->pose.native != surface->original.vertices || write->resource != producer->pose.native.resource ||
			write->dispatch != producer->dispatch || write->dispatch != dispatch ||
			surface->number != draw || surface->unsupported || surface->auxiliary || surface->outputs.empty())
		return {};
	const auto *bottom = std::get_if<Bottom>(&commands[3].command);
	const auto *bottom_ready = std::get_if<Barrier>(&commands[4].command);
	if (!bottom || !bottom->single_build || bottom->triangle_count != 1 ||
			Triangles(*bottom).front().geometry != surface->original || !bottom->result.resource ||
			!bottom_ready || (bottom_ready->resource && bottom_ready->resource != bottom->result.resource))
		return {};
	const auto *top = std::get_if<Top>(&commands[5].command);
	const auto *top_ready = std::get_if<Barrier>(&commands[6].command);
	if (!top || !top->result.resource || !top->instances.resource || bottom->result.resource == top->result.resource ||
			!top_ready || (top_ready->resource && top_ready->resource != top->result.resource))
		return {};
	return SceneInputs{surface->original, bottom->result, *top};
}

std::vector<Scene> History::Submit(const Recording &recording, Location submission, UINT now, UINT config)
{
	std::vector<Scene> scenes;
	const bool ordered = latest <= submission.order && config && recording.generation == config;
	if (frame != now || generation != config || !ordered) {
		// A skin dispatch may be submitted before Present while its first
		// geometry consumer is submitted after it. Never carry matched draws.
		previous_inputs.clear();
		if (ordered && generation == config && now - frame == 1) {
			if (active) {
				for (UINT64 address : active->bottoms) {
					const auto &build = builds.at(address);
					const auto &input = build.inputs.front();
					const auto &geometry = input.triangle.geometry;
					if (!input.triangle.slot && !input.mesh->conflict && input.mesh->confirmed &&
							writes.at(geometry.vertices.resource) == input.vertex_version &&
							writes.at(geometry.indices.resource) == input.mesh->index_version &&
							writes.at(build.result.resource) == build.version)
						previous_inputs.emplace(build.result, PreviousInput{geometry, build.location});
				}
			}
			std::erase_if(poses, [&](const auto &entry) {
				return entry.second.frame != frame || !entry.second.meshes.empty();
			});
		} else {
			poses.clear();
		}
		builds.clear();
		active.reset();
		writes.clear();
		for (const auto &[resource, version] : poses)
			writes.try_emplace(resource, 1);
		// Version zero reserves a previous position stream until its first use or write.
		for (const auto &[result, input] : previous_inputs)
			writes.try_emplace(input.geometry.vertices.resource, 0);
		frame = now;
		generation = config;
		if (!ordered)
			return scenes;
	}
	latest = submission.order;
	std::map<std::pair<UINT, UINT64>, const Pose*> pending;
	auto after = [&](const Location &before) {
		return Dx12QueueAfter(submission.queue, before.queue, before.order);
	};
	auto watch = [&](UINT64 resource) {
		auto &version = writes[resource];
		if (!version)
			version = 1;
		return version;
	};
	auto find_mesh = [&](const Geometry &geometry) -> std::shared_ptr<Match> {
		auto it = poses.find(geometry.vertices.resource);
		if (it == poses.end())
			return {};
		auto &version = it->second;
		if (version.pose.native != geometry.vertices || version.pose.stride != geometry.stride || !after(version.writer))
			return {};
		auto &mesh = version.meshes[geometry];
		auto serial = watch(geometry.indices.resource);
		if (!mesh || mesh->index_version != serial)
			mesh = std::make_shared<Match>(Match{version.writer, version.pose, serial});
		return mesh;
	};

	for (const auto &[ordinal, command] : recording.commands) {
		submission.ordinal = ordinal;
		if (auto *skin = std::get_if<Skin>(&command)) {
			auto [it, inserted] = pending.emplace(std::pair{skin->dispatch, skin->pose.native.resource}, &skin->pose);
			if (!inserted)
				it->second = nullptr;
		} else if (auto *write = std::get_if<Write>(&command)) {
			if (active && write->resource == active->top.result.resource)
				active.reset();
			poses.erase(write->resource);
			if (auto version = writes.find(write->resource); version != writes.end())
				++version->second;
			if (!write->dispatch || pending.empty())
				continue;
			auto it = pending.find({write->dispatch, write->resource});
			if (it != pending.end() && it->second) {
				writes.try_emplace(write->resource, 1);
				poses.emplace(write->resource, Version{submission, *it->second, now});
			}
		} else if (auto *surface = std::get_if<Surface>(&command)) {
			auto mesh = find_mesh(surface->original);
			if (!mesh || mesh->conflict)
				continue;
			Selection next;
			++mesh->passes;
			mesh->confirmed |= !surface->auxiliary;
			if (surface->unsupported || (surface->outputs.empty() && !surface->skipped) ||
					!std::ranges::all_of(surface->outputs, [&](auto &draw) { return next.Add(mesh->pose, draw); }) ||
					(mesh->selected && *mesh->selected != next)) {
				mesh->conflict = true;
				mesh->selected.reset();
			} else if (!mesh->selected) {
				mesh->selected = std::move(next);
			}
			if (!mesh->conflict && surface->materials) {
				if (!mesh->color.queue)
					mesh->materials = surface->materials;
				else if (mesh->materials && after(mesh->color)) {
					auto common = std::make_shared<HitMaterials>(*mesh->materials);
					common->Merge(*surface->materials);
					mesh->materials = std::move(common);
				} else
					mesh->materials.reset();
				mesh->color = submission;
			}
			if (!mesh->conflict && (surface->skipped || !surface->replacement.expired())) {
				mesh->replacement = surface->replacement;
				mesh->producer = submission;
			}
		} else if (auto *bottom = std::get_if<Bottom>(&command)) {
			active.reset();
			builds.erase(bottom->result.address);
			if (!bottom->result.resource)
				continue;
			Build build{submission, bottom->result, 0};
			build.single = bottom->single_build;
			build.native = bottom->native;
			build.slots = bottom->triangle_count;
			for (const auto &triangle : recording.Triangles(*bottom)) {
				if (auto mesh = find_mesh(triangle.geometry))
					build.inputs.push_back({triangle, std::move(mesh), writes.at(triangle.geometry.vertices.resource)});
			}
			if (!build.inputs.empty()) {
				build.version = watch(bottom->result.resource);
				builds.emplace(bottom->result.address, std::move(build));
			}
		} else if (auto *barrier = std::get_if<Barrier>(&command)) {
			if (active && (!barrier->resource || active->top.result.resource == barrier->resource) && after(active->build))
				active->barrier = submission;
			for (auto &[_, build] : builds)
				if ((!barrier->resource || build.result.resource == barrier->resource) && after(build.location))
					build.barrier = submission;
		} else if (auto *top = std::get_if<Top>(&command)) {
			active.reset();
			builds.erase(top->result.address);
			auto &scene = scenes.emplace_back(Scene{ordinal});
			Active next{*top, submission};
			for (auto &[address, build] : builds) {
				if (!build.barrier || !after(*build.barrier) || writes.at(build.result.resource) != build.version)
					continue;
				const auto start = scene.candidates.size();
				for (auto &input : build.inputs) {
					if (find_mesh(input.triangle.geometry) == input.mesh)
						scene.candidates.push_back({build.location, build.result, input.triangle.slot, input.mesh});
				}
				if (scene.candidates.size() == start)
					continue;
				if (scene.candidates.size() - start == build.slots && build.result.resource != top->result.resource &&
						(build.single || !build.native.expired()))
					next.bottoms.push_back(address);
			}
			if (top->result.resource && !top->snapshot.expired() && !next.bottoms.empty())
				active = std::move(next);
		} else {
			active.reset();
			poses.clear();
			previous_inputs.clear();
			builds.clear();
			writes.clear();
			pending.clear();
		}
	}
	return scenes;
}

UINT64 History::SkinWrite(Range vertices, UINT now, UINT config) const
{
	auto pose = poses.find(vertices.resource);
	if (config != generation || pose == poses.end() || pose->second.pose.native != vertices)
		return 0;
	const auto &version = pose->second;
	return now == frame || (now - version.frame == 1 && version.meshes.empty()) ? version.pose.skin : 0;
}

void History::RequestSnapshots(std::span<const UINT64> skins, const Bottom &build, UINT now, UINT config)
{
	if (now != requested_frame || config != requested_generation) {
		requested_snapshots.clear();
		requested_frame = now;
		requested_generation = config;
	}
	for (auto skin : skins)
		requested_snapshots.insert_or_assign(skin, build.native);
}

bool History::NeedsSnapshot(const Geometry &geometry, UINT64 skin, UINT now, UINT config) const
{
	// A recorded BLAS can justify saving positions before its queue submission.
	// Only submitted versions and queue dependencies participate in Resolve.
	if (now == requested_frame && config == requested_generation) {
		auto it = requested_snapshots.find(skin);
		if (it != requested_snapshots.end() && !it->second.expired())
			return true;
	}
	if (!active || now != frame || config != generation)
		return false;
	return std::ranges::any_of(active->bottoms, [&](UINT64 address) {
		const auto &build = builds.at(address);
		return !build.native.expired() && std::ranges::any_of(build.inputs, [&](const auto &input) {
			return input.triangle.geometry == geometry && input.mesh->pose.skin == skin;
		});
	});
}

std::optional<SubmittedScene> History::Resolve(Location consumer, UINT64 address, UINT now, const Recording &record) const
{
	if (!active || !generation || generation != record.generation || frame != now || latest >= consumer.order ||
			active->top.result.address != address || !active->barrier)
		return {};
	if (!Dx12QueueAfter(consumer.queue, active->barrier->queue, active->barrier->order))
		return {};
	SubmittedScene scene{active->top, active->top.snapshot.lock(), active->build};
	if (!scene.snapshot)
		return {};
	for (UINT64 bottom : active->bottoms) {
		const auto &build = builds.at(bottom);
		if (writes.at(build.result.resource) != build.version)
			return {};
		SubmittedBottom object{build.result, build.native.lock()};
		if (!build.single && !object.native)
			continue;
		bool changed = false, valid = true;
		for (const auto &[triangle, match, vertex_version] : build.inputs) {
			if (match->conflict || (match->selected && !match->confirmed) ||
					writes.at(triangle.geometry.vertices.resource) != vertex_version ||
					writes.at(triangle.geometry.indices.resource) != match->index_version) {
				valid = false;
				break;
			}
			auto replacement = match->replacement.lock();
			const bool hidden = match->selected && !match->selected->indices;
			if (replacement || hidden) {
				if (!Dx12QueueAfter(consumer.queue, match->producer.queue, match->producer.order))
					return {};
				changed = true;
				if (hidden)
					continue;
			} else if (!object.native) {
				valid = false;
				break;
			}
			auto materials = replacement && match->materials && Dx12QueueAfter(consumer.queue, match->color.queue, match->color.order)
				? match->materials : nullptr;
			object.parts.push_back({triangle.slot, std::move(replacement), match->producer, std::move(materials)});
		}
		if (!valid || !changed || object.parts.empty())
			continue;
		if (active->bottoms.size() > 1) {
			const auto &first = object.parts.front();
			if (first.slot || !first.materials || first.materials->Columns().empty() ||
					first.materials->coordinates.Channels().empty())
				continue;
		}
		if (auto it = previous_inputs.find(build.result); it != previous_inputs.end()) {
			const auto &[prior, location] = it->second;
			auto rotated = build.inputs.front().triangle.geometry;
			rotated.vertices = prior.vertices;
			if (rotated == prior && !writes.at(prior.vertices.resource) &&
					Dx12QueueAfter(consumer.queue, location.queue, location.order))
				object.alternate_positions = prior.vertices;
		}
		for (const auto &[ordinal, command] : record.commands) {
			if (ordinal >= consumer.ordinal)
				break;
			if (std::holds_alternative<Barrier>(command))
				continue;
			const auto *write = std::get_if<Write>(&command);
			if (write && write->resource == object.alternate_positions.resource)
				object.alternate_positions = {};
			if (!write || write->resource == active->top.result.resource ||
					write->resource == build.result.resource || std::ranges::any_of(build.inputs, [&](const auto &input) {
						return write->resource == input.triangle.geometry.vertices.resource ||
							write->resource == input.triangle.geometry.indices.resource;
					}))
				return {};
		}
		scene.objects.push_back(std::move(object));
	}
	if (scene.objects.empty())
		return {};
	return scene;
}

}
