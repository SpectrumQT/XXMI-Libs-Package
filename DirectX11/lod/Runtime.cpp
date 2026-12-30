#include "../globals.h"
#include "../CommandList.h"
#include "../ResourceLoading.h"
#include "../desktop/RenderDiagnostics.h"
#include "Program.h"
#include "MappingStore.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <unordered_set>

// A seam can duplicate the same weighted position many times. Count it once.
static uint64_t landmark(const uint8_t *position, const uint8_t *weights)
{
	return (uint64_t(crc32c_hw(0, position, 12)) << 32) | crc32c_hw(0, weights, 32);
}

struct VertexWeights {
	float weights[4];
	uint32_t indices[4];
};

static bool collect_bones(const uint8_t *data, LodPalette &palette)
{
	VertexWeights vertex;
	memcpy(&vertex, data, sizeof(vertex));
	float total = 0;
	for (int j = 0; j < 4; ++j) {
		const auto value = vertex.weights[j];
		const auto index = vertex.indices[j];
		if (!(value >= 0 && value <= 1) || index >= palette.size())
			return false;
		if (value > 0)
			palette.set(index);
		total += value;
	}
	return total >= 0.99f && total <= 1.01f;
}

static std::shared_ptr<CustomResource> weight_buffer(const std::wstring &name, uint32_t bytes, void *data)
{
	if (!data)
		return {};
	auto buffer = std::make_shared<CustomResource>();
	buffer->name = name;
	buffer->override_type = CustomResourceType::BUFFER;
	buffer->override_stride = sizeof(VertexWeights);
	buffer->initial_data_size = bytes;
	buffer->initial_data = data;
	return buffer;
}

static std::shared_ptr<TextureOverride> weight_binding(const TextureOverride &section, CustomResource *buffer, UINT slot)
{
	auto bind = std::make_shared<ResourceCopyOperation>();
	bind->dst.type = ResourceCopyTargetType::VERTEX_BUFFER;
	bind->dst.slot = slot;
	bind->src.type = ResourceCopyTargetType::CUSTOM_RESOURCE;
	bind->src.SetCustomResource(buffer);
	bind->options = ResourceCopyOptions::REFERENCE;
	auto command = std::make_shared<TextureOverride>();
	command->desktop_hash = section.desktop_hash;
	command->desktop_ini_id = section.desktop_ini_id;
	command->ini_section = section.ini_section;
	command->command_list.commands.push_back(std::move(bind));
	return command;
}

void LodProgram::compile_meshes()
{
	meshes.clear();
	corrected_bytes = 0;
	uint32_t source_bytes = 0;
	landmarks.clear();
	indexed_cache.clear();
	for (auto &cache : skin_matches)
		cache.clear();
	indexed_misses = {};
	std::unordered_multimap<uint32_t, const LodStream *> owners;
	for (const auto &[hash, stream] : streams)
		owners.emplace(stream.owner, &stream);
	uint32_t compute = 0, indexed = 0;
	const auto compile_mesh = [&](uint32_t owner, const LodSkin *skin, const LodStream *position) {
		MeshSource source{};
		auto &mesh = source.mesh;
		mesh.skin = skin;
		mesh.vertices = skin ? skin->available : position->vertices;
		const auto *positions = skin ? skin->positions : position->resource;
		const auto *weights = skin ? skin->weights : nullptr;
		mesh.stride = positions->override_stride;
		if (mesh.vertices < 32 || mesh.stride < 12 || mesh.stride > 256 ||
		    mesh.vertices > (4u << 20) / (std::max)(32u, mesh.stride))
			return;
		if (skin)
			mesh.layout = LodMesh::Layout::SharedUV;
		const auto [first, end] = owners.equal_range(owner);
		uint32_t index = 0;
		const TextureOverride *output = nullptr;
		bool ambiguous_output = false;
		for (auto it = first; it != end; ++it) {
			const auto &stream = *it->second;
			if (stream.role == SkinRole::OUTPUT && stream.vertices == (skin ? skin->vertices : mesh.vertices) &&
			    stream.section->override_byte_width == stream.vertices * mesh.stride) {
				ambiguous_output |= output != nullptr;
				output = stream.section;
			}
			if (stream.vertices != mesh.vertices)
				continue;
			if (stream.role == SkinRole::TEXCOORD) {
				if (mesh.uv || stream.section->has_draw_context_match)
					return;
				mesh.uv = stream.section;
				mesh.uv_stride = stream.resource->override_stride;
				mesh.vertex_buffers[1] = const_cast<CustomResource *>(stream.resource);
			} else if (stream.role == SkinRole::BLEND && !skin) {
				if (weights)
					return;
				mesh.weights = stream.section;
				weights = stream.resource;
				if (stream.binding->dst.slot == 1)
					mesh.layout = LodMesh::Layout::SeparateUV;
			} else if (stream.role == SkinRole::INDEX) {
				const auto hash = *stream.section->desktop_hash;
				if (index && index != hash)
					return;
				index = hash;
			}
		}
		const bool skinned = mesh.layout != LodMesh::Layout::Indexed;
		if (!index || !mesh.uv || !weights || weights->override_stride != 32)
			return;
		if (skinned && (!output || ambiguous_output))
			return;
		if (!skinned) {
			mesh.position = position->section;
			output = nullptr;
		}
		if (skin)
			mesh.weights = skin->section;
		mesh.vertex_buffers[0] = const_cast<CustomResource *>(positions);
		mesh.vertex_buffers[2] = const_cast<CustomResource *>(weights);
		if (position) {
			const TextureOverride *sections[]{position->section, mesh.uv, mesh.weights};
			for (unsigned slot = 0; slot < (skinned ? 2u : 3u); ++slot) {
				const auto *section = sections[slot];
				const auto &commands = section->command_list.commands;
				if (commands.size() != 1 || (skinned && !section->post_command_list.commands.empty()))
					return;
				const auto *copy = dynamic_cast<const ResourceCopyOperation *>(commands.front().get());
				if (!copy || copy->StaticFileReference() != mesh.vertex_buffers[slot] ||
				    copy->dst.type != ResourceCopyTargetType::VERTEX_BUFFER || copy->dst.slot != slot ||
				    copy->dst.slot_expression || copy->dst.IsRange())
					return;
			}
		}
		for (auto *section : {mesh.weights, position ? position->section : nullptr, mesh.uv, output})
			if (section && (declarations.contains(section) || section->filter_index != FLT_MAX ||
			    section->has_match_priority || section->has_draw_context_match || !section->iterations.empty()))
				return;
		const auto [begin, finish] = streams.equal_range(index);
		uint32_t second = 0;
		bool main = false, skips = false;
		for (auto &section : G->mTextureOverrideMap.at(index)) {
			if (section.desktop_ini_id != mesh.weights->desktop_ini_id || declarations.contains(&section) ||
			    section.filter_index != FLT_MAX || section.has_match_priority || !section.iterations.empty() ||
			    section.match_index_count.op != FuzzyMatchOp::ALWAYS || section.match_first_vertex.op != FuzzyMatchOp::ALWAYS ||
			    section.match_vertex_count.op != FuzzyMatchOp::ALWAYS || section.match_instance_count.op != FuzzyMatchOp::ALWAYS ||
			    section.match_first_instance.op != FuzzyMatchOp::ALWAYS)
				return;
			const auto skip = std::ranges::any_of(section.command_list.commands,
				[](const auto &command) { return dynamic_cast<SkipCommand *>(command.get()) != nullptr; });
			skips |= skip && !section.has_draw_context_match;
			auto part = std::find_if(begin, finish, [&](const auto &item) {
				return item.second.section == &section && item.second.role == SkinRole::INDEX && item.second.owner == owner;
			});
			if (part == finish) {
				if (section.has_draw_context_match || !skip)
					return;
				for (auto &list : mesh.parts)
					list.push_back(&section);
				continue;
			}
			const auto &start = section.match_first_index;
			if (start.op != FuzzyMatchOp::EQUAL && start.op != FuzzyMatchOp::ALWAYS)
				return;
			const auto offset = start.op == FuzzyMatchOp::ALWAYS ? 0 : start.val;
			if (offset ? second != 0 : main)
				return;
			if (offset)
				second = offset;
			else
				main = true;
			if (part->second.vertices <= mesh.vertices)
				mesh.parts[offset != 0].push_back(&section);
			else if (!offset || !skin || part->second.vertices > skin->vertices)
				return;
		}
		if (!main || !skips || (second && !skin))
			return;
		if (!second)
			mesh.parts[1].clear();
		FileContents p, w;
		if (!p.open(positions->filename.c_str()) || !w.open(weights->filename.c_str()) ||
		    p.identity.size != uint64_t(mesh.vertices) * mesh.stride || w.identity.size != uint64_t(mesh.vertices) * 32 ||
		    !p.read() || !w.read())
			return;
		if (w.identity.size > (32u << 20) - source_bytes)
			return;
		std::unordered_set<uint64_t> unique;
		for (uint32_t i = 0; i < mesh.vertices; ++i) {
			const auto *weight = w.data + 32 * i;
			if (!collect_bones(weight, source.palette))
				return;
			unique.insert(landmark(p.data + mesh.stride * i, weight));
		}
		if (unique.size() < 32 || landmarks.size() + unique.size() > 1000000)
			return;
		source.weights.assign(w.data, w.data + w.identity.size);
		source_bytes += uint32_t(w.identity.size);
		mesh.bones = uint32_t(source.palette.size());
		while (!source.palette[mesh.bones - 1])
			--mesh.bones;
		for (auto key : unique)
			landmarks.emplace(key, uint32_t(meshes.size()));
		(skinned ? compute : indexed) |= 1u << (mesh.stride % 32);
		meshes.push_back(std::move(source));
	};
	for (const auto &[hash, skin] : skins)
		if (skin.action && skin.bones)
			compile_mesh(skin.owner, &skin, nullptr);
	for (const auto &[hash, stream] : streams)
		if (stream.role == SkinRole::POSITION)
			compile_mesh(stream.owner, nullptr, &stream);
	has_indexed_meshes = indexed != 0;
	if (indexed || has_components())
		common_dx11_slots &= LodSlots{0, 1, 2}.dx11_mask();
	if (indexed)
		common_slots &= 7;
	indexed_layouts = indexed;
	skin_layouts = compute;
}

const LodMesh *LodProgram::identify(std::span<const uint8_t> positions, std::span<const uint8_t> weights,
	uint32_t stride, LodMesh::Layout layout)
{
	const size_t count = weights.size() / 32;
	if (stride < 12 || count < 32 || count * stride != positions.size() || count * 32 != weights.size())
		return nullptr;
	std::unordered_set<uint64_t> seen;
	std::vector<uint32_t> votes(meshes.size());
	MeshSource *selected = nullptr;
	const auto threshold = (std::max)(size_t(32), (count + 99) / 100);
	LodPalette active;
	for (size_t i = 0; i < count; ++i) {
		const auto *weight = weights.data() + i * 32;
		if (!collect_bones(weight, active))
			return nullptr;
		const auto key = landmark(positions.data() + i * stride, weight);
		auto [it, end] = landmarks.equal_range(key);
		if (it == end || !seen.insert(key).second)
			continue;
		for (; it != end; ++it) {
			auto &source = meshes[it->second];
			const auto &mesh = source.mesh;
			if (mesh.stride != stride || mesh.layout != layout || ++votes[it->second] != threshold)
				continue;
			if (selected)
				return nullptr;
			selected = &source;
		}
	}
	if (!selected)
		return nullptr;
	// A lower LOD may leave holes even inside a full-size matrix buffer.
	const auto missing = selected->palette & ~active;
	if (missing.none())
		return &selected->mesh;
	auto &cache = selected->corrected;
	if (auto it = cache.find(missing); it != cache.end())
		return &it->second;
	const auto bytes = uint32_t(selected->weights.size());
	if (bytes > (32u << 20) - corrected_bytes)
		return nullptr;
	auto mesh = selected->mesh;
	mesh.corrected = weight_buffer(mesh.weights->ini_section, bytes, malloc(bytes));
	if (!mesh.corrected)
		return nullptr;
	auto *data = static_cast<uint8_t *>(mesh.corrected->initial_data);
	for (uint32_t offset = 0; offset < bytes; offset += sizeof(VertexWeights)) {
		VertexWeights before, after{};
		memcpy(&before, selected->weights.data() + offset, sizeof(before));
		unsigned count = 0;
		float sum = 0;
		bool changed = false;
		for (int j = 0; j < 4; ++j) {
			if (!before.weights[j])
				continue;
			if (missing[before.indices[j]]) {
				changed = true;
				continue;
			}
			after.indices[count] = before.indices[j];
			after.weights[count++] = before.weights[j];
			sum += before.weights[j];
		}
		if (!count)
			return nullptr;
		if (changed)
			for (auto &value : after.weights)
				value /= sum;
		memcpy(data + offset, changed ? &after : &before, sizeof(before));
	}
	while (!active[mesh.bones - 1] || !selected->palette[mesh.bones - 1])
		--mesh.bones;
	mesh.vertex_buffers[2] = mesh.corrected.get();
	if (layout == LodMesh::Layout::Indexed) {
		mesh.binding = weight_binding(*mesh.weights, mesh.corrected.get(), 2);
		mesh.weights = mesh.binding.get();
	}
	corrected_bytes += bytes;
	return &cache.emplace(missing, std::move(mesh)).first->second;
}

void LodProgram::load_components()
{
	if (components.empty())
		return;
	static const auto game = ShaderCache::module_identity(GetModuleHandleW(nullptr));
	for (auto &[hash, component] : components) {
		component.replacement.binding->command_list.Compile();
		if (!game || !G->SHADER_CACHE_PATH[0])
			continue;
		const ShaderCache::Key key{hash, game, component.uv_stride, component.blend_stride, 5, component.count};
		component.store = LodComponentStore::open(G->SHADER_CACHE_PATH, key);
		for (const auto &record : component.store->records) {
			const auto &source = record.source;
			const auto &target = record.target;
			if (!target.hash || source.index.hash != hash || source.index.count != component.count ||
			    target.hash == hash || !target.count || target.count > component.count || target.count % 3 ||
			    !source.index.data_hash || !target.data_hash || source.index.first || target.first ||
			    (source.index.width != 2 && source.index.width != 4) || (target.width != 2 && target.width != 4) ||
			    !source.geometry || !record.geometry || size_t(record.backend) >= component_cache.size() ||
			    !component_layout(16, source.uv_stride, source.blend_stride) || !component_layout(16, 8, record.blend_stride) ||
			    (component.blend_stride && component.blend_stride != record.blend_stride) ||
			    source.bytes % source.blend_stride || record.bytes % record.blend_stride ||
			    source.bytes / source.blend_stride > (std::min)(65536u, component.count + 3) ||
			    record.bytes / record.blend_stride > (std::min)(65536u, target.count + 3) ||
			    record.source_points > source.bytes / source.blend_stride ||
			    record.target_points > record.bytes / record.blend_stride || !record.verified())
				continue;
			const auto id = (uint64_t(target.hash) << 32) | record.geometry;
			auto &cache = component_cache[size_t(record.backend)];
			auto [it, inserted] = cache.matches.try_emplace(id, Match{&component, cache.revision, target,
				record.blend_stride, record.bytes});
			if (!inserted) {
				auto &match = it->second;
				if (match.component)
					match.component->store->revoke(record.backend, target.hash, record.geometry);
				match.component = nullptr;
				match.conflict = true;
				component.store->revoke(record.backend, target.hash, record.geometry);
			}
		}
	}
}

bool LodProgram::tracks_component(uint32_t hash, uint32_t uv_stride) const
{
	return components.contains(hash) || (uv_stride == 8 && !G->mTextureOverrideMap.contains(hash));
}

uint32_t LodProgram::component_vertex_count(std::span<const uint8_t> indices)
{
	uint16_t highest = 0;
	for (size_t i = 0; i < indices.size(); i += 2) {
		uint16_t index;
		memcpy(&index, indices.data() + i, sizeof(index));
		highest = (std::max)(highest, index);
	}
	// Component streams retain four-vertex padding across allocation boundaries.
	const uint32_t vertices = (highest + 4u) & ~3u;
	return vertices >= 32 && vertices <= indices.size() / 2 + 3 ? vertices : 0;
}

std::optional<const LodMesh *> LodProgram::component(LodObservation entry, LodBytes data)
{
	if (entry.generation != generation || retired.load(std::memory_order_acquire))
		return nullptr;
	const auto backend = size_t(entry.backend);
	auto &cache = component_cache[backend];
	const auto hash = entry.index.hash;
	struct Hit {
		LodObservation input;
		uint32_t revision;
		const LodMesh *mesh;
	};
	static thread_local std::array<Hit, 64> hits{};
	auto &hit = hits[hash % hits.size()];
	if (hit.revision == cache.revision.load(std::memory_order_acquire) && hit.input == entry)
		return hit.mesh;
	if (!tracks_component(hash, entry.uv_stride))
		return nullptr;

	std::lock_guard lock(mutex);
	const auto source = components.find(hash);
	if (retired || cache.exhausted || (source != components.end() && source->second.count != entry.index.count))
		return nullptr;
	const auto remember = [&, input = entry](const LodMesh *mesh) {
		hit = {input, cache.revision.load(std::memory_order_relaxed), mesh};
		return mesh;
	};
	const auto vertices = entry.blend_bytes / entry.blend_stride;
	const auto position_size = vertices * 16, uv_size = vertices * entry.uv_stride;
	const std::array hashes{entry.position_data, entry.uv_data, entry.blend};
	const bool split = entry.position_data != 0;
	if (split) {
		const auto saved = cache.streams.find(entry.index.data_hash);
		if (saved != cache.streams.end()) {
			const auto &streams = saved->second;
			if (streams.hashes == hashes && streams.bytes == entry.blend_bytes &&
			    streams.uv_stride == entry.uv_stride && streams.blend_stride == entry.blend_stride)
				entry.output = streams.geometry;
		}
	}
	if (entry.output) {
		if (source != components.end()) {
			const auto &known = source->second.sources[backend];
			if (known.conflict || known.identity == LodComponentSource{entry.index, entry.output,
			    entry.uv_stride, entry.blend_stride, entry.blend_bytes})
				return remember(nullptr);
		} else if (auto match = cached_component(entry, cache))
			return remember(*match);
	}

	LodGeometry geometry;
	std::span<const uint8_t> positions, uv, weights;
	if (entry.backend == LodBackend::Vulkan) {
		if (data.empty())
			return std::nullopt;
		if (data.size() != position_size + uv_size + entry.blend_bytes)
			return nullptr;
		const std::span<const uint8_t> bytes(data);
		positions = bytes.first(position_size);
		uv = bytes.subspan(position_size, uv_size);
		weights = bytes.last(entry.blend_bytes);
	} else {
		geometry = snapshots->find(entry);
		if (!geometry || component_vertex_count(*geometry.indices) != vertices)
			return nullptr;
		positions = *geometry.position;
		uv = *geometry.uv;
		weights = *geometry.blend;
	}
	if (split && !entry.output) {
		auto crc = crc32c_hw(hashes[0], uv.data(), uv.size());
		entry.output = crc32c_hw(crc, weights.data(), weights.size());
		if (!entry.output)
			return nullptr;
		if (cache.streams.size() < 4096)
			cache.streams[entry.index.data_hash] = {hashes, entry.output, entry.blend_bytes, entry.uv_stride, entry.blend_stride};
		if (source == components.end())
			if (auto match = cached_component(entry, cache))
				return remember(*match);
	}
	if (source != components.end()) {
		auto &component = source->second;
		auto &known = component.sources[backend];
		const LodComponentSource identity{entry.index, entry.output, entry.uv_stride, entry.blend_stride, entry.blend_bytes};
		if (known.conflict || known.identity == identity)
			return remember(nullptr);
		known.conflict = known.identity.index.hash != 0;
		const auto revision = cache.revision.load(std::memory_order_relaxed);
		if (component.store) {
			for (const auto &record : component.store->records) {
				if (!record.target.hash || record.backend != entry.backend)
					continue;
				const uint64_t key = (uint64_t(record.target.hash) << 32) | record.geometry;
				if (!known.conflict && record.source == identity) {
					// Only the owner appeared since the last check. Keep its index deferred.
					auto saved = cache.matches.find(key);
					if (saved != cache.matches.end() && saved->second.component == &component && saved->second.revision == revision)
						++saved->second.revision;
					continue;
				}
				cache.matches.erase(key);
				component.store->revoke(entry.backend, record.target.hash, record.geometry);
			}
		}
		if (known.conflict) {
			cache.revision.fetch_add(1, std::memory_order_release);
			return remember(nullptr);
		}
		if (cache.pending_vertices + vertices > ComponentCache::vertex_limit) {
			for (const auto &pending : cache.pending)
				cache.index(pending, entry.backend);
			cache.pending.clear();
			cache.pending_vertices = 0;
		}
		cache.pending.push_back({&component, vertices, entry.uv_stride,
			std::move(geometry.position), std::move(geometry.uv), std::move(geometry.blend), std::move(data)});
		cache.pending_vertices += vertices;
		known.identity = identity;
		cache.revision.fetch_add(1, std::memory_order_release);
		return remember(nullptr);
	}
	return remember(match_component(entry, cache, positions, uv, weights));
}

std::optional<const LodMesh *> LodProgram::cached_component(const LodObservation &entry, const ComponentCache &cache) const
{
	const uint64_t key = (uint64_t(entry.index.hash) << 32) | entry.output;
	auto found = cache.matches.find(key);
	if (found != cache.matches.end()) {
		const auto &saved = found->second;
		if (saved.conflict || saved.index != entry.index || saved.bytes != entry.blend_bytes || saved.blend_stride != entry.blend_stride)
			return nullptr;
		if (saved.revision == cache.revision)
			return saved.component ? &saved.component->replacement : nullptr;
		return std::nullopt;
	}
	if (cache.matches.size() >= 4096 || (cache.vertices.empty() && cache.pending.empty()) ||
	    cache.misses.contains(key, cache.revision))
		return nullptr;
	return std::nullopt;
}

static std::unordered_map<uint64_t, uint64_t> component_points(std::span<const uint8_t> positions,
	std::span<const uint8_t> uv, uint32_t uv_stride, std::span<const uint8_t> blend)
{
	std::unordered_map<uint64_t, uint64_t> unique;
	// Exporters can round positions differently at each level. Keep both UV coordinates bit-exact.
	const auto vertices = positions.size() / 16;
	unique.reserve(vertices);
	for (uint32_t i = 0; i < vertices; ++i) {
		float point[3];
		memcpy(point, positions.data() + i * 16, sizeof(point));
		int32_t cell[3];
		for (unsigned axis = 0; axis < 3; ++axis) {
			if (!(std::abs(point[axis]) < 32768.0f))
				return {};
			cell[axis] = int32_t(std::round(point[axis] * 65536.0f));
		}
		const auto position = crc32c_hw(0, reinterpret_cast<const uint8_t *>(cell), sizeof(cell));
		const auto key = (uint64_t(position) << 32) | crc32c_hw(0, uv.data() + i * uv_stride, 8);
		// Packed bone indices can be renumbered between levels.
		uint64_t weights = 0;
		if (blend.size() == vertices * 12)
			memcpy(&weights, blend.data() + i * 12, sizeof(weights));
		auto [it, inserted] = unique.try_emplace(key, weights);
		if (!inserted && it->second != weights)
			it->second = 0;
	}
	return unique;
}

void LodProgram::ComponentCache::index(const Pending &input, LodBackend backend)
{
	const std::span<const uint8_t> packed(input.packed);
	const auto position_size = input.vertices * 16;
	auto &source = input.source->sources[size_t(backend)];
	if (source.conflict)
		return;
	const auto points = component_points(
		input.position ? std::span(*input.position) : packed.first(position_size),
		input.uv ? std::span(*input.uv) : packed.subspan(position_size, input.vertices * input.uv_stride),
		input.uv_stride, input.blend ? std::span(*input.blend) : packed.last(source.identity.bytes));
	if (points.empty()) {
		source = {};
		revision.fetch_add(1, std::memory_order_release);
		return;
	}
	if (vertices.size() + points.size() > vertex_limit) {
		exhausted = true;
		revision.fetch_add(1, std::memory_order_release);
		return;
	}
	source.points = uint32_t(points.size());
	for (auto [point, weights] : points)
		vertices.emplace(point, Point{input.source, weights});
}

const LodMesh *LodProgram::match_component(const LodObservation &entry, ComponentCache &cache,
	std::span<const uint8_t> positions, std::span<const uint8_t> uv, std::span<const uint8_t> weights)
{
	const auto count = entry.index.count, uv_stride = entry.uv_stride, blend_stride = entry.blend_stride;
	const uint64_t key = (uint64_t(entry.index.hash) << 32) | entry.output;
	const auto compatible = [&](const Component &candidate) {
		return candidate.count >= count && (!candidate.uv_stride ||
			(candidate.uv_stride == uv_stride && candidate.blend_stride == blend_stride));
	};
	std::erase_if(cache.pending, [&](const ComponentCache::Pending &pending) {
		if (!compatible(*pending.source))
			return false;
		cache.index(pending, entry.backend);
		cache.pending_vertices -= pending.vertices;
		return true;
	});
	if (cache.exhausted)
		return nullptr;
	const auto backend = size_t(entry.backend);
	const auto saved = cache.matches.find(key);
	const auto *previous = saved == cache.matches.end() ? nullptr : saved->second.component;
	Match match{nullptr, cache.revision, entry.index, blend_stride, entry.blend_bytes};
	const auto unique = component_points(positions, uv, uv_stride, weights);
	const auto threshold = (std::max)(size_t(32), (unique.size() + 19) / 20);
	struct Votes { uint32_t shared, exclusive, weights; };
	std::unordered_map<const Component *, Votes> votes;
	// A restored source still competes until its own geometry is observed.
	if (previous && !previous->sources[backend].identity.index.hash)
		match.component = previous;
	const auto revoke = [&] {
		if (previous && previous->store)
			previous->store->revoke(entry.backend, entry.index.hash, entry.output);
	};
	for (auto [point, weight] : unique) {
		auto [begin, end] = cache.vertices.equal_range(point);
		Votes *owner = nullptr;
		uint32_t owners = 0;
		bool same_weights = false;
		for (; begin != end; ++begin) {
			const auto *candidate = begin->second.source;
			if (!compatible(*candidate) || candidate->sources[backend].conflict)
				continue;
			auto &score = votes[candidate];
			++owners;
			owner = &score;
			same_weights = weight && weight == begin->second.weights;
			if (++score.shared != threshold)
				continue;
			if (match.component) {
				revoke();
				match.component = nullptr;
				match.conflict = true;
				cache.matches.insert_or_assign(key, match);
				return nullptr;
			}
			match.component = candidate;
		}
		if (owners == 1) {
			++owner->exclusive;
			owner->weights += same_weights;
		}
	}
	const auto *candidate = match.component;
	const auto miss = [&] {
		revoke();
		if (saved != cache.matches.end())
			cache.matches.erase(saved);
		cache.misses.remember(key, match.revision);
		return nullptr;
	};
	if (!candidate)
		return miss();
	const auto &source = candidate->sources[backend];
	if (!source.identity.index.hash) {
		cache.matches.insert_or_assign(key, match);
		return &candidate->replacement;
	}
	const auto score = votes.at(candidate);
	const auto total = uint32_t(unique.size());
	const LodComponentStore::Record record{source.identity, entry.index, entry.backend, entry.output,
		blend_stride, entry.blend_bytes, source.points, total, score.exclusive, score.weights};
	if (!record.eligible())
		return miss();
	cache.matches.insert_or_assign(key, match);
	if (candidate->store && record.verified())
		candidate->store->save(record);
	else
		revoke();
	return &candidate->replacement;
}

bool LodMesh::matches_skin_draw(const LodIndex &index, uint32_t bytes, uint32_t uv_hash, uint32_t uv_size,
	uint32_t uv_step, uint32_t count, uint32_t primary) const
{
	if (!index.covers(bytes) || !primary || !uv_hash || (layout == Layout::SeparateUV ? uv_step < uv_stride : uv_step != uv_stride) ||
	    uint64_t(count) * uv_step != uv_size ||
	    G->mTextureOverrideMap.contains(uv_hash) || G->mTextureOverrideMap.contains(index.hash))
		return false;
	if (!index.first)
		return index.count == primary && (uint64_t(primary) * index.width == bytes) == parts[1].empty();
	return !parts[1].empty() && index.first == primary && (uint64_t(primary) + index.count) * index.width == bytes;
}

std::optional<const LodMesh *> LodProgram::skin_mesh(uint32_t position, uint32_t weights, uint32_t count, uint32_t stride,
	std::span<const uint8_t> positions, std::span<const uint8_t> blend, bool separate_uv)
{
	const auto key = (uint64_t(position) << 32) | weights;
	std::lock_guard lock(mutex);
	auto &cache = skin_matches[separate_uv];
	if (auto found = cache.find(key); found != cache.end()) {
		const auto &hit = found->second;
		return hit.stride == stride && hit.count == count ? hit.mesh : nullptr;
	}
	LodGeometry geometry;
	if (positions.empty()) {
		geometry = snapshots->skin(position, weights, count, stride);
		if (!geometry.position || !geometry.blend)
			return std::nullopt;
		positions = *geometry.position;
		blend = *geometry.blend;
	}
	const auto *mesh = identify(positions, blend, stride, separate_uv ? LodMesh::Layout::SeparateUV : LodMesh::Layout::SharedUV);
	if (skin_matches[0].size() + skin_matches[1].size() < 4096)
		cache.emplace(key, SkinMatch{count, stride, mesh});
	return mesh;
}

const LodMesh *LodProgram::indexed_mesh(const LodObservation &entry)
{
	if (has_components() && snapshots && entry.backend != LodBackend::Vulkan && entry.slots == LodSlots{0, 1, 2} &&
	    !entry.index.first && entry.index.width == 2 && entry.index.data_hash && entry.index.count >= 30 &&
	    entry.index.count <= 1000000 && !(entry.index.count % 3) && entry.position_data && entry.uv_data &&
	    entry.blend && component_layout(entry.stride, entry.uv_stride, entry.blend_stride)) {
		auto split = entry;
		split.output = 0;
		return component(split).value_or(nullptr);
	}
	if (!has_indexed_meshes || !snapshots || entry.slots != LodSlots{0, 1, 2} || entry.index.first ||
	    !entry.index.data_hash || !entry.position_data || entry.blend_stride != 32 || !entry.blend ||
	    G->mTextureOverrideMap.contains(entry.index.hash) || G->mTextureOverrideMap.contains(entry.output) ||
	    G->mTextureOverrideMap.contains(entry.uv))
		return nullptr;
	const uint64_t key = (uint64_t(entry.position_data) << 32) | entry.blend;
	std::lock_guard lock(mutex);
	auto found = indexed_cache.find(key);
	if (found == indexed_cache.end()) {
		if (indexed_cache.size() >= 4096 || indexed_misses.contains(key))
			return nullptr;
		const auto geometry = snapshots->find(entry);
		// The complete replacement supplies its own indices. A Vulkan pool region
		// can have a verified index hash without retaining the original bytes.
		if (!geometry.position || !geometry.blend || !geometry.uv)
			return nullptr;
		const auto *mesh = identify(*geometry.position, *geometry.blend, entry.stride, LodMesh::Layout::Indexed);
		if (!mesh) {
			indexed_misses.remember(key);
			return nullptr;
		}
		found = indexed_cache.emplace(key, mesh).first;
	}
	const auto *mesh = found->second;
	return mesh->stride == entry.stride && mesh->uv_stride == entry.uv_stride ? mesh : nullptr;
}

static unsigned integer_width(const CustomResource &resource)
{
	switch (resource.override_format) {
		case DXGI_FORMAT_R16_UINT: return 2;
		case DXGI_FORMAT_R32_UINT: return 4;
		default: return 0;
	}
}

static bool read_table(FileContents &table, const CustomResource &resource, uint64_t limit)
{
	const unsigned width = integer_width(resource);
	return width && !resource.written_by_command_list && resource.override_type == CustomResourceType::BUFFER &&
		resource.override_byte_width <= 0 && table.open(resource.filename.c_str()) && table.identity.size &&
		table.identity.size <= limit && table.identity.size % width == 0 && table.read();
}

static uint32_t integer_at(const uint8_t *data, unsigned width)
{
	uint32_t value = 0;
	memcpy(&value, data, width);
	return value;
}

static bool prepare_weights(LodDirect &plan, void *data)
{
	plan.translated = weight_buffer(plan.weights->name, plan.bytes, data);
	if (!plan.translated)
		return false;
	plan.command = weight_binding(*plan.section, plan.translated.get(), plan.slots.blend);
	plan.weights = plan.translated.get();
	return true;
}

using BoneTransform = std::array<float, 12>;
using BoneSamples = std::array<BoneTransform, 3>;

static bool read_poses(const std::vector<const CustomResource *> &resources, std::vector<BoneSamples> &bones)
{
	for (size_t frame = 0; frame < resources.size(); ++frame) {
		const auto &resource = *resources[frame];
		FileContents file;
		if (resource.written_by_command_list || resource.override_type != CustomResourceType::BUFFER ||
		    resource.override_byte_width > 0 || resource.override_stride != sizeof(BoneTransform) ||
		    !file.open(resource.filename.c_str()) || !file.identity.size || file.identity.size % sizeof(BoneTransform) ||
		    file.identity.size > 4096 * sizeof(BoneTransform) || !file.read())
			return false;
		if (!frame)
			bones.resize(file.identity.size / sizeof(BoneTransform));
		if (bones.size() * sizeof(BoneTransform) != file.identity.size)
			return false;
		for (size_t i = 0; i < bones.size(); ++i) {
			auto &matrix = bones[i][frame];
			memcpy(matrix.data(), file.data + i * sizeof(matrix), sizeof(matrix));
			for (auto value : matrix)
				if (!std::isfinite(value))
					return false;
		}
	}
	return true;
}

static bool infer_palette(const LodDeclaration &tag, std::vector<uint32_t> &mapping)
{
	std::vector<BoneSamples> source, target;
	if (!read_poses(tag.source_poses, source) || !read_poses(tag.target_poses, target))
		return false;
	std::map<std::pair<BoneTransform, BoneTransform>, uint32_t> candidates;
	for (uint32_t i = 0; i < target.size(); ++i) {
		auto [it, unique] = candidates.emplace(std::pair{target[i][0], target[i][1]}, i);
		if (!unique)
			it->second = UINT32_MAX;
	}
	mapping.assign(source.size(), UINT32_MAX);
	std::vector<uint32_t> owner(target.size(), UINT32_MAX);
	for (uint32_t i = 0; i < source.size(); ++i) {
		const auto &[first, second, validation] = source[i];
		if (first == second || first == validation || second == validation)
			continue;
		const auto it = candidates.find({first, second});
		if (it == candidates.end() || it->second == UINT32_MAX || target[it->second][2] != validation)
			continue;
		auto &previous = owner[it->second];
		if (previous != UINT32_MAX) {
			mapping[previous] = UINT32_MAX;
			continue;
		}
		previous = i;
		mapping[i] = it->second;
	}
	return true;
}

static bool direct_weights(const LodDeclaration &tag, const TextureOverride &section, LodDirect &plan)
{
	using Vertex = VertexWeights;
	FileContents original, mod;
	const auto load = [](FileContents &file, const CustomResource &resource) {
		return !resource.written_by_command_list && resource.override_type == CustomResourceType::BUFFER &&
			resource.override_stride == sizeof(Vertex) && resource.override_byte_width <= 0 &&
			file.open(resource.filename.c_str()) && file.identity.size && file.identity.size <= 32 * 1024 * 1024 &&
			file.identity.size % sizeof(Vertex) == 0 && file.read();
	};
	if (!load(original, *tag.reference) || !load(mod, *plan.weights) || original.identity.size != mod.identity.size)
		return false;
	FileContents map;
	plan.section = &section;
	plan.bytes = uint32_t(original.identity.size);
	std::vector<uint32_t> mapping;
	if (tag.bone_map) {
		if (!read_table(map, *tag.bone_map, 65536 * 4))
			return false;
		const auto width = integer_width(*tag.bone_map);
		mapping.resize(map.identity.size / width);
		for (size_t i = 0; i < mapping.size(); ++i)
			mapping[i] = integer_at(map.data + i * width, width);
	} else if (!tag.source_poses.empty() && !infer_palette(tag, mapping)) {
		return false;
	}
	if (!mapping.empty() && !prepare_weights(plan, malloc(plan.bytes)))
		return false;
	for (size_t offset = 0; offset < original.identity.size; offset += sizeof(Vertex)) {
		Vertex before, after;
		memcpy(&before, original.data + offset, sizeof(before));
		memcpy(&after, mod.data + offset, sizeof(after));
		float sum = 0;
		for (unsigned i = 0; i < 4; ++i) {
			if (!mapping.empty()) {
				if (!after.weights[i])
					after.indices[i] = before.indices[i];
				else if (after.indices[i] < mapping.size() && mapping[after.indices[i]] != UINT32_MAX)
					after.indices[i] = mapping[after.indices[i]];
				else
					return false;
			}
			if (!(before.weights[i] >= 0 && before.weights[i] <= 1) || before.indices[i] != after.indices[i] ||
			    !(after.weights[i] >= 0 && after.weights[i] <= 1) ||
			    (after.weights[i] && !(before.weights[i] > 0)))
				return false;
			sum += after.weights[i];
		}
		if (sum < 0.99f || sum > 1.01f)
			return false;
		if (plan.translated)
			memcpy(static_cast<uint8_t *>(plan.translated->initial_data) + offset, &after, sizeof(after));
	}
	if (tag.target_parts.empty() && plan.bytes <= (4u << 20)) {
		const auto *bytes = plan.translated ? static_cast<const uint8_t *>(plan.translated->initial_data) : mod.data;
		plan.replacement = std::make_shared<LodBytes>(bytes, bytes + plan.bytes);
	}
	plan.source = crc32c_hw(0, original.data, plan.bytes);
	return plan.source != 0;
}

static bool compile_parts(const LodDeclaration &tag, const LodDirect &plan,
	const std::vector<const TextureOverride *> &indices, std::vector<LodDirect> &parts)
{
	if (tag.target_parts.empty())
		return indices.size() == 1;
	if (indices.size() != tag.target_parts.size())
		return false;
	const auto width = integer_width(*tag.source_parts.front());
	std::vector<uint8_t> source;
	for (const auto *part : tag.source_parts) {
		FileContents file;
		if (integer_width(*part) != width || !read_table(file, *part, 32 * 1024 * 1024 - source.size()))
			return false;
		source.insert(source.end(), file.data, file.data + file.identity.size);
	}
	for (size_t i = 0; i < source.size(); i += width)
		if (integer_at(source.data() + i, width) >= plan.bytes / 32)
			return false;
	size_t offset = 0;
	for (const auto *part : tag.target_parts) {
		FileContents file;
		if (integer_width(*part) != width || !read_table(file, *part, source.size() - offset) ||
		    memcmp(source.data() + offset, file.data, file.identity.size))
			return false;
		offset += file.identity.size;
		const auto raw = crc32c_hw(0, file.data, file.identity.size);
		const auto described = [&](D3D11_USAGE usage, UINT extra = 0) {
			const D3D11_BUFFER_DESC desc{UINT(file.identity.size), usage, D3D11_BIND_INDEX_BUFFER | extra};
			return crc32c_hw(raw, &desc, sizeof(desc));
		};
		const uint32_t hashes[]{raw, described(D3D11_USAGE_IMMUTABLE), described(D3D11_USAGE_DEFAULT),
			described(D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE)};
		auto &target = parts.emplace_back(plan);
		target.index = nullptr;
		for (const auto *section : indices) {
			if (std::ranges::find(hashes, *section->desktop_hash) == std::end(hashes))
				continue;
			if (target.index)
				return false;
			target.index = section;
		}
		if (!target.index || std::any_of(parts.begin(), parts.end() - 1,
		    [&](const auto &other) { return other.index == target.index; }))
			return false;
		target.index_width = width;
		target.index_count = uint32_t(file.identity.size / width);
		target.required = UINT64_MAX >> (64 - indices.size());
		target.part = uint64_t(1) << (parts.size() - 1);
	}
	return offset == source.size();
}

void LodProgram::compile_direct()
{
	struct Parts {
		const TextureOverride *position, *uv, *blend;
		std::vector<const TextureOverride *> indices;
		bool conflict;
	};
	std::map<std::pair<std::wstring_view, int>, Parts> groups;
	for (const auto &[section, tag] : declarations) {
		if (tag.group.empty() || !section->desktop_hash)
			continue;
		auto &group = groups[{tag.group, tag.level}];
		auto **slot = tag.role == SkinRole::POSITION ? &group.position :
			tag.role == SkinRole::TEXCOORD ? &group.uv : tag.role == SkinRole::BLEND ? &group.blend : nullptr;
		if ((tag.role != SkinRole::INDEX && (!slot || *slot)) || !tag.enabled || section->has_match_priority ||
		    !section->post_command_list.commands.empty() || section->filter_index != FLT_MAX ||
		    !section->iterations.empty() || section->expand_region_copy || section->deny_cpu_read ||
		    section->override_byte_width != -1 || section->override_num_elements != -1 ||
		    (tag.role != SkinRole::INDEX && section->has_draw_context_match) ||
		    (tag.role != SkinRole::BLEND && !section->command_list.commands.empty())) {
			group.conflict = true;
			continue;
		}
		if (tag.role == SkinRole::INDEX)
			group.indices.push_back(section);
		else
			*slot = section;
	}
	for (const auto &[key, parts] : groups) {
		if (parts.conflict || !parts.position || !parts.uv || parts.indices.empty() || !parts.blend)
			continue;
		const auto &tag = declarations.at(parts.blend);
		const auto &commands = parts.blend->command_list.commands;
		if (!tag.reference || commands.size() != 1)
			continue;
		const auto *copy = dynamic_cast<const ResourceCopyOperation *>(commands.front().get());
		if (!copy || copy->dst.type != ResourceCopyTargetType::VERTEX_BUFFER ||
		    copy->dst.slot >= D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
		    copy->dst.slot_expression || copy->dst.IsRange() || (copy->options & ResourceCopyOptions::COPY_MASK) ||
		    copy->src.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE || !copy->src.StaticCustomResource())
			continue;
		LodDirect plan{parts.indices.front(), copy->src.StaticCustomResource(), *parts.position->desktop_hash, *parts.uv->desktop_hash, *parts.blend->desktop_hash};
		const auto position = declarations.at(parts.position).slot;
		const auto uv = declarations.at(parts.uv).slot;
		plan.slots = {uint8_t(position < 0 ? 0 : position), uint8_t(uv < 0 ? 1 : uv), uint8_t(copy->dst.slot)};
		if (!plan.slots) {
			LogInfoW(L"LOD vertex slots overlap in [%ls].\n", parts.blend->ini_section.c_str());
			continue;
		}
		std::vector<LodDirect> targets;
		if (!direct_weights(tag, *parts.blend, plan) || !compile_parts(tag, plan, parts.indices, targets))
			continue;
		if (plan.replacement)
			largest = (std::max)(largest, (std::min)(4u << 20, 2 * plan.bytes));
		if (targets.empty())
			targets.push_back(plan);
		if (!plan.required && tag.target_parts.empty() && G->SHADER_CACHE_PATH[0])
			targets.front().store = LodMappingStore::open(G->SHADER_CACHE_PATH, plan, *parts.indices.front()->desktop_hash);
		for (const auto &target : targets) {
			common_slots &= target.slots.mask();
			common_dx11_slots &= target.slots.dx11_mask();
			auto [it, added] = direct.emplace(*target.index->desktop_hash, std::make_shared<LodDirect>(target));
			if (!added)
				it->second = {};
		}
	}
}

LodSlots LodProgram::slots_for(uint32_t index, uint64_t shader, const DrawCallInfo &call) const
{
	auto it = direct.find(index);
	if (it != direct.end())
		return it->second && matches_draw_info(it->second->index, &call) ? it->second->slots : LodSlots{};
	const auto *anchor = anchors[shader % anchors.size()].load(std::memory_order_acquire);
	return anchor ? anchor->slots : has_indexed_meshes || has_components() ? LodSlots{0, 1, 2} : LodSlots{};
}

bool LodProgram::check_level(LodLevel &level, const LodObservation &source, const LodObservation &target,
	const std::shared_ptr<const LodBytes> &replacement, uint32_t frame)
{
	if (frame - level.attempted < level.retry_delay)
		return false;
	auto before = snapshots->find(source);
	auto after = snapshots->find(target);
	const auto bytes = replacement ? target.blend_bytes : 0;
	const bool available = before && after;
	if (available && bytes <= (32u << 20) - variant_bytes)
		level.check = LodMeshCheck::start(std::move(before), std::move(after), replacement);
	if (level.check) {
		variant_bytes += bytes;
		return true;
	}
	level.attempted = frame;
	level.retry_delay = (std::min)(64u, 2 * level.retry_delay + 1);
	DesktopDiagnostics::RecordLod(frame, target, available ? "budget_exceeded" : "missing_streams");
	return false;
}

void LodProgram::observe_variant(const LodObservation &entry, uintptr_t device, uintptr_t queue, uint32_t frame)
{
	if (!snapshots || !entry.index.data_hash || !entry.position_data || !entry.uv_data || entry.index.first ||
	    entry.blend_stride != 32 || entry.blend_bytes > largest)
		return;
	auto anchor = direct.find(entry.index.hash);
	const auto key = entry.shader ^ std::rotl(entry.pixel_shader, 19);
	auto it = variants.find(key);
	if (it == variants.end()) {
		if (anchor == direct.end() || !anchor->second || variants.size() >= 64)
			return;
		const auto &plan = *anchor->second;
		if (!plan.replacement || plan.position != entry.output || plan.uv != entry.uv ||
		    plan.source != entry.blend || plan.bytes != entry.blend_bytes)
			return;
		auto &item = variants[key];
		item.source = entry;
		item.device = device;
		item.queue = queue;
		item.transition.observe(entry.index, frame);
		return;
	}
	auto &item = it->second;
	auto &transition = item.transition;
	const auto &source = item.source;
	if (transition.conflict || entry.shader != source.shader || entry.pixel_shader != source.pixel_shader ||
	    entry.backend != source.backend)
		return;
	if (item.device != device || item.queue != queue) {
		transition.conflict = true;
		return;
	}
	if (entry != source) {
		if (anchor != direct.end()) {
			transition.conflict = true;
			return;
		}
		if (entry.slots != source.slots || entry.stride != source.stride || entry.uv_stride != source.uv_stride ||
		    entry.blend_bytes >= source.blend_bytes || entry.index.count >= source.index.count)
			return;
	}
	bool confirmed = transition.observe(entry.index, frame);
	if (transition.conflict)
		return;
	if (entry != source) {
		auto *level = transition.find(entry.index);
		if (!level || (level->target.index.hash && level->target != entry)) {
			transition.conflict = true;
			return;
		}
		if (!level->target.index.hash) {
			level->target = entry;
			const auto &store = direct.at(source.index.hash)->store;
			if (store && store->contains(source, entry)) {
				level->cached = true;
				level->trips = 2;
				confirmed = true;
				DesktopDiagnostics::RecordLod(frame, entry, "compact_cache_candidate");
			}
		}
	}
	if (!confirmed && !transition.retry)
		return;
	transition.retry = false;
	const auto &replacement = direct.at(source.index.hash)->replacement;
	for (auto &level : transition.levels) {
		if (!level.verified() || level.check || level.rejected)
			continue;
		if (!check_level(level, source, level.target, replacement, frame))
			transition.retry = true;
	}
}

std::shared_ptr<const LodDirect> LodProgram::variant(const LodObservation &entry, const DrawCallInfo &call, uintptr_t device, uint32_t frame)
{
	auto it = variants.find(entry.shader ^ std::rotl(entry.pixel_shader, 19));
	if (it == variants.end())
		return nullptr;
	auto &group = it->second;
	auto *level = group.transition.find(entry.index);
	if (!level || !level->check || group.device != device || entry != level->target ||
	    frame - group.transition.frame > 600 || G->mTextureOverrideMap.contains(entry.index.hash))
		return nullptr;
	auto &item = *level;
	const auto &anchor = *direct.at(group.source.index.hash);
	DrawCallInfo original = call;
	original.IndexCount = group.source.index.count;
	if (!matches_draw_info(anchor.index, &original))
		return nullptr;
	if (!item.plan) {
		const auto state = item.check->state.load();
		if (state != LodMeshCheck::State::Ready) {
			if (state == LodMeshCheck::State::Incompatible) {
				item.rejected = true;
				item.check.reset();
				variant_bytes -= entry.blend_bytes;
			}
			DesktopDiagnostics::RecordLod(frame, entry, state == LodMeshCheck::State::Pending ?
				"checking_vertices" : "incompatible_vertices");
			return nullptr;
		}
		auto plan = std::make_shared<LodDirect>(anchor);
		plan->bytes = entry.blend_bytes;
		plan->source = entry.blend;
		if (!prepare_weights(*plan, item.check->weights.release()))
			return nullptr;
		item.plan = std::move(plan);
		if (anchor.store && !item.cached)
			anchor.store->save(group.source, group.source.index, entry.index, &entry);
		DesktopDiagnostics::RecordLod(frame, entry, "compact_verified");
	}
	return item.plan;
}

void LodProgram::submit(std::span<const LodObservation> entries, uintptr_t device, uint32_t frame, uintptr_t queue)
{
	std::lock_guard lock(mutex);
	if (retired)
		return;
	if (variant_frame != frame) {
		variant_frame = frame;
		for (auto it = variants.begin(); it != variants.end();) {
			auto &transition = it->second.transition;
			if (transition.conflict || int32_t(frame - transition.frame) > 600) {
				for (const auto &level : transition.levels)
					if (level.check)
						variant_bytes -= level.target.blend_bytes;
				if (!transition.conflict) {
					it = variants.erase(it);
					continue;
				}
				// Preserve evidence of ambiguity even after releasing the associated resources.
				transition.levels.clear();
			}
			++it;
		}
	}
	for (auto entry : entries) {
		if (entry.generation != generation)
			continue;
		if (entry.submission == LodSubmission::Skin) {
			DesktopDiagnostics::RecordLod(frame, entry, "skin_submitted");
			continue;
		}
		if (!entry.shader || !entry.position_serial)
			continue;
		DesktopDiagnostics::RecordLod(frame, entry, entry.submission == LodSubmission::Blend ?
			"blend_submitted" : "original_submitted");
		entry.submission = LodSubmission::Original;
		observe_variant(entry, device, queue, frame);
		const auto observation = entry;
		const auto index = entry.index;
		entry.index = {};
		auto &previous = history[slot(entry)];
		if (previous.device != device || previous.queue != queue || previous.entry != entry ||
		    frame - previous.transition.frame > 600) {
			const auto found = direct.find(index.hash);
			if (found == direct.end() || !found->second)
				continue;
			const auto &plan = *found->second;
			if (plan.position != entry.output || plan.uv != entry.uv || plan.source != entry.blend ||
			    entry.blend_stride != 32 || entry.blend_bytes != plan.bytes)
				continue;
			previous = {entry, device, queue};
			if (!plan.required) {
				const auto bucket = entry.shader % anchors.size();
				anchors[bucket].store(&plan, std::memory_order_release);
				observed[bucket].store(plan.slots.mask(), std::memory_order_relaxed);
				previous.transition.observe(index, frame);
				if (plan.store) {
					plan.store->restore(entry, previous.transition);
					if (!previous.transition.levels.empty())
						DesktopDiagnostics::RecordLod(frame, observation, "restored_from_cache");
				}
				continue;
			}
		}
		const auto found = direct.find(index.hash);
		if (found != direct.end() && found->second && found->second->required) {
			const auto &part = *found->second;
			if (index.first || index.count != part.index_count || index.width != part.index_width ||
			    (previous.blend && previous.blend != part.blend))
				continue;
			previous.blend = part.blend;
			if (frame != previous.part_frame) {
				previous.completed = frame - previous.part_frame == 1 ? previous.parts : 0;
				previous.parts = 0;
				previous.part_frame = frame;
			}
			previous.parts |= part.part;
			previous.transition.frame = frame;
		} else if (!previous.blend) {
			auto &transition = previous.transition;
			const bool confirmed = transition.observe(index, frame);
			if (!snapshots || transition.conflict || (!confirmed && !transition.retry))
				continue;
			transition.retry = false;
			auto source = observation;
			source.index = transition.source;
			for (auto &level : transition.levels) {
				if (!level.verified() || level.cached || level.check)
					continue;
				entry.index = level.index;
				if (!check_level(level, source, entry, nullptr, frame))
					transition.retry = true;
			}
		}
	}
}

std::shared_ptr<const LodDirect> LodProgram::direct_blend(const LodObservation &entry, const DrawCallInfo &call, uintptr_t device, uint32_t frame)
{
	if (entry.generation != generation)
		return nullptr;
	std::lock_guard lock(mutex);
	auto &last = history[slot(entry)];
	auto geometry = entry;
	geometry.index = {};
	if (last.device != device || last.entry != geometry || frame - last.transition.frame > 600) {
		if (auto plan = variant(entry, call, device, frame))
			return plan;
		DesktopDiagnostics::RecordLod(frame, entry, "missing_history");
		return nullptr;
	}
	auto &transition = last.transition;
	if (last.blend) {
		const auto part = direct.find(entry.index.hash);
		if (part == direct.end() || !part->second || part->second->blend != last.blend || !part->second->required)
			return nullptr;
		const auto &target = *part->second;
		const auto collected = last.part_frame == frame ? last.completed : last.parts;
		return frame - last.part_frame <= 1 && collected == target.required && !entry.index.first &&
			entry.index.count == target.index_count && entry.index.width == target.index_width &&
			matches_draw_info(target.index, &call) ? part->second : nullptr;
	}
	auto found = direct.find(transition.source.hash);
	if (found == direct.end() || !found->second)
		return nullptr;
	const auto &plan = *found->second;
	if (entry.index == transition.source)
		return matches_draw_info(plan.index, &call) ? found->second : nullptr;
	auto *level = transition.find(entry.index);
	if (!level || !level->verified() || G->mTextureOverrideMap.contains(entry.index.hash)) {
		DesktopDiagnostics::RecordLod(frame, entry, transition.conflict ? "conflict" : "unverified_transition");
		return nullptr;
	}
	DrawCallInfo original = call;
	original.IndexCount = transition.source.count;
	if (!matches_draw_info(plan.index, &original))
		return nullptr;
	if (!level->cached) {
		if (!level->check)
			return nullptr;
		const auto state = level->check->state.load();
		if (state != LodMeshCheck::State::Ready) {
			DesktopDiagnostics::RecordLod(frame, entry, state == LodMeshCheck::State::Pending ?
				"checking_indices" : "incompatible_indices");
			return nullptr;
		}
		level->cached = true;
		level->check.reset();
		if (plan.store)
			plan.store->save(entry, transition.source, entry.index);
		DesktopDiagnostics::RecordLod(frame, entry, "transition_verified");
	}
	return found->second;
}

LodPlan LodProgram::resolve(const LodObservation &entry, uint32_t bones)
{
	if (entry.generation != generation || !entry.shader || !entry.index.hash || !entry.blend || !entry.uv || !bones)
		return {LodDecision::Incomplete};
	std::lock_guard lock(mutex);
	const size_t key = entry.shader ^ (size_t(entry.output) << 32) ^ entry.uv ^ entry.index.hash ^
		(entry.index.first * 0x9e3779b9u) ^ entry.blend;
	auto [first, end] = plans.equal_range(key);
	for (; first != end; ++first)
		if (first->second.entry == entry && first->second.bones == bones)
			return first->second.plan;
	if (plans.size() >= 4096)
		return {LodDecision::Budget};
	const auto plan = compile(entry, bones);
	plans.emplace(key, CachedPlan{entry, bones, plan});
	return plan;
}

LodPlan LodProgram::compile(const LodObservation &entry, uint32_t bones) const
{
	const auto &index = entry.index;
	DrawCallInfo draw(DrawCall::DrawIndexedInstanced, 0, index.count, index.instances, 0, index.first, 0, nullptr, 0);
	const auto stream = [&](uint32_t hash, SkinRole role) -> const LodStream * {
		const LodStream *result = nullptr;
		auto [it, end] = streams.equal_range(hash);
		for (; it != end; ++it) {
			const auto &value = it->second;
			if (value.mesh_only || value.role != role || !matches_draw_info(value.section, &draw))
				continue;
			if (result)
				return nullptr;
			result = &value;
		}
		return result;
	};
	const auto *output = stream(entry.output, SkinRole::OUTPUT);
	const auto *ib = stream(index.hash, SkinRole::INDEX);
	const auto *uv = stream(entry.uv, SkinRole::TEXCOORD);
	if (!output || !ib || !uv || output->owner != ib->owner || output->owner != uv->owner)
		return {LodDecision::Incomplete};
	if (!output->vertices || ib->vertices > output->vertices || uv->vertices < output->vertices ||
	    uv->resource->override_stride != entry.uv_stride ||
	    uint64_t(output->vertices) * entry.stride > uint32_t(output->section->override_byte_width))
		return {LodDecision::Incompatible};

	const auto declaration = [&](const TextureOverride *section) -> const LodDeclaration & {
		static const LodDeclaration defaults;
		auto it = declarations.find(section);
		return it == declarations.end() ? defaults : it->second;
	};
	const auto &target = declaration(output->section);
	int level = target.level;
	for (auto *part : {ib, uv}) {
		const auto &tag = declaration(part->section);
		if (target.group != tag.group || (level >= 0 && tag.level >= 0 && tag.level != level))
			return {LodDecision::Excluded};
		if (tag.level >= 0)
			level = tag.level;
	}

	uint32_t action = 0, count = 0;
	const TextureOverride *selected = nullptr;
	auto [it, end] = by_owner.equal_range(output->owner);
	for (; it != end; ++it) {
		const auto &skin = *it->second;
		const auto &tag = declaration(skin.section);
		if (skin.vertices != output->vertices || tag.group != target.group ||
		    (level >= 0 && tag.level >= 0 && tag.level != level))
			continue;
		++count;
		if (!accepts(*skin.section, SkinRole::BLEND))
			return {LodDecision::Excluded, nullptr, count};
		if (!skin.action || (action && action != skin.action) || skin.section->has_draw_context_match)
			return {LodDecision::Ambiguous, nullptr, count};
		if (skin.available < skin.vertices || !skin.bones || bones < skin.bones || skin.positions->override_stride != entry.stride ||
		    skin.weights->override_stride != entry.blend_stride)
			return {LodDecision::Incompatible, nullptr, count};
		action = skin.action;
		if (!selected || skin.section->desktop_hash < selected->desktop_hash)
			selected = skin.section;
	}
	if (!selected || (count < 2 && (target.group.empty() || level < 0 || declaration(selected).level != level)))
		return {LodDecision::Incomplete, nullptr, count};
	return {LodDecision::Ready, selected, count};
}
