#include "Geometry.h"
#include "../ShaderCache.h"
#include "../globals.h"
#include "../dx12/Dx12Common.h"
#include <algorithm>
#include <array>
#include <deque>
#include <string_view>

void LodSnapshots::activate(std::shared_ptr<LodSnapshots> snapshots, uint32_t largest)
{
	current.store(std::move(snapshots));
	if (limit.exchange(largest) && !largest)
		invalidate_buffers();
}

void LodSnapshots::keep(uint32_t hash, const void *data, uint32_t size)
{
	const uint64_t key = (uint64_t(hash) << 32) | size;
	{
		std::lock_guard lock(mutex);
		if (contents.contains(key))
			return;
		const auto now = G->frame_no.load(std::memory_order_relaxed);
		if (frame != now) {
			frame = now;
			copied = 0;
		}
		if (size > (8u << 20) - copied)
			return;
		auto oldest = ages.begin();
		while (contents.size() >= 2048 || size > (32u << 20) - retained) {
			if (oldest == ages.end())
				return;
			auto victim = contents.find(*oldest++);
			// A null block is reserved by a copy in progress. Workers and pending sources pin their bytes.
			if (victim->second.bytes.use_count() != 1)
				continue;
			retained -= uint32_t(victim->second.bytes->size());
			ages.erase(victim->second.age);
			contents.erase(victim);
		}
		copied += size;
		contents.emplace(key, Block{nullptr, ages.insert(ages.end(), key)});
		retained += size;
	}
	const auto *bytes = static_cast<const uint8_t *>(data);
	auto block = std::make_shared<LodBytes>(size);
	Dx12CopyWriteCombined(block->data(), bytes, size);
	std::lock_guard lock(mutex);
	contents.at(key).bytes = std::move(block);
}

std::shared_ptr<const LodBytes> LodSnapshots::block(uint32_t hash, uint64_t size)
{
	if (size > UINT32_MAX)
		return {};
	auto it = contents.find((uint64_t(hash) << 32) | size);
	if (it == contents.end())
		return {};
	ages.splice(ages.end(), ages, it->second.age);
	return it->second.bytes;
}

LodGeometry LodSnapshots::skin(uint32_t position, uint32_t blend, uint32_t count, uint32_t stride)
{
	std::lock_guard lock(mutex);
	return {block(position, uint64_t(count) * stride), {}, block(blend, uint64_t(count) * 32), {}, stride};
}

LodGeometry LodSnapshots::find(const LodObservation &entry)
{
	if (!entry.blend_stride || !entry.blend_bytes || entry.blend_bytes % entry.blend_stride ||
	    !entry.stride || !entry.uv_stride || entry.index.first ||
	    !entry.index.count || entry.index.count % 3 || (entry.index.width != 2 && entry.index.width != 4))
		return {};
	const auto vertices = entry.blend_bytes / entry.blend_stride;
	std::lock_guard lock(mutex);
	return {block(entry.position_data, uint64_t(vertices) * entry.stride),
		block(entry.uv_data, uint64_t(vertices) * entry.uv_stride), block(entry.blend, entry.blend_bytes),
		block(entry.index.data_hash, uint64_t(entry.index.count) * entry.index.width),
		entry.stride, entry.uv_stride, entry.index.width,
		{entry.position_data, entry.uv_data, entry.blend, entry.index.data_hash}};
}

namespace {
using Triangle = std::array<uint32_t, 3>;

template<class Map>
bool triangles(const LodGeometry &geometry, std::vector<Triangle> &result, Map map)
{
	const auto width = geometry.index_width;
	result.reserve(geometry.indices->size() / (3 * width));
	for (size_t offset = 0; offset < geometry.indices->size();) {
		Triangle face{};
		for (auto &vertex : face) {
			memcpy(&vertex, geometry.indices->data() + offset, width);
			offset += width;
			if (vertex >= geometry.blend->size() / 32 || !map(vertex))
				return false;
		}
		if (face[0] == face[1] || face[1] == face[2] || face[0] == face[2])
			return false;
		std::rotate(face.begin(), std::min_element(face.begin(), face.end()), face.end());
		result.push_back(face);
	}
	std::sort(result.begin(), result.end());
	return std::adjacent_find(result.begin(), result.end()) == result.end();
}

struct Row {
	std::string_view position, uv, blend;
	bool operator==(const Row &) const = default;
	struct Hash {
		size_t operator()(const Row &row) const
		{
			uint32_t hash = 0;
			for (auto bytes : {row.position, row.uv, row.blend})
				hash = crc32c_hw(hash, bytes.data(), bytes.size());
			return hash;
		}
	};
};

Row row(const LodGeometry &geometry, uint32_t index)
{
	auto field = [index](const LodBytes &data, size_t stride) {
		return std::string_view(reinterpret_cast<const char *>(data.data() + index * stride), stride);
	};
	return {field(*geometry.position, geometry.stride), field(*geometry.uv, geometry.uv_stride),
		field(*geometry.blend, 32)};
}

struct Job {
	LodGeometry source, target;
	std::shared_ptr<const LodBytes> replacement;
	std::shared_ptr<LodMeshCheck> result;

	bool run() const
	{
		std::vector<Triangle> original, compact;
		if (!replacement) {
			if (source.position != target.position || source.uv != target.uv || source.blend != target.blend)
				return false;
			for (const auto *mesh : {&source, &target})
				if (crc32c_hw(0, mesh->indices->data(), mesh->indices->size()) != mesh->hashes[3])
					return false;
			const auto unchanged = [](uint32_t) { return true; };
			return triangles(source, original, unchanged) && triangles(target, compact, unchanged) &&
				std::includes(original.begin(), original.end(), compact.begin(), compact.end());
		}
		for (const auto *mesh : {&source, &target}) {
			unsigned i = 0;
			for (const auto *data : {mesh->position.get(), mesh->uv.get(), mesh->blend.get(), mesh->indices.get()})
				if (crc32c_hw(0, data->data(), data->size()) != mesh->hashes[i++])
					return false;
		}
		std::unordered_map<Row, uint32_t, Row::Hash> vertices;
		std::vector<bool> seen(source.blend->size() / 32);
		vertices.reserve((std::min)(seen.size(), source.indices->size() / source.index_width));
		if (!triangles(source, original, [&](uint32_t i) {
			if (seen[i])
				return true;
			seen[i] = true;
			return vertices.emplace(row(source, i), i).second;
		}))
			return false;
		std::vector<uint32_t> mapping(target.blend->size() / 32, UINT32_MAX);
		if (!triangles(target, compact, [&](uint32_t &i) {
			auto &index = mapping[i];
			if (index == UINT32_MAX) {
				auto it = vertices.find(row(target, i));
				if (it == vertices.end())
					return false;
				index = it->second;
				vertices.erase(it);
			}
			i = index;
			return true;
		}) ||
		    !std::includes(original.begin(), original.end(), compact.begin(), compact.end()))
			return false;
		result->weights.reset(malloc(target.blend->size()));
		if (!result->weights)
			return false;
		for (size_t i = 0; i < mapping.size(); ++i) {
			const auto *weights = mapping[i] == UINT32_MAX ? target.blend->data() + i * 32 :
				replacement->data() + mapping[i] * 32;
			memcpy(static_cast<uint8_t *>(result->weights.get()) + i * 32, weights, 32);
		}
		return true;
	}
};

std::mutex jobs_mutex;
std::deque<Job> jobs;
bool running = false;

void CALLBACK process_jobs(PTP_CALLBACK_INSTANCE instance, void *module)
{
	FreeLibraryWhenCallbackReturns(instance, static_cast<HMODULE>(module));
	for (;;) {
		Job job;
		{
			std::lock_guard lock(jobs_mutex);
			if (jobs.empty()) {
				running = false;
				return;
			}
			job = std::move(jobs.front());
			jobs.pop_front();
		}
		if (job.result.use_count() > 1)
			job.result->state.store(job.run() ? LodMeshCheck::State::Ready : LodMeshCheck::State::Incompatible);
	}
}
}

std::shared_ptr<LodMeshCheck> LodMeshCheck::start(LodGeometry source, LodGeometry target,
	std::shared_ptr<const LodBytes> replacement)
{
	std::lock_guard lock(jobs_mutex);
	if (jobs.size() >= 8 || (!running && !ShaderCache::submit_worker(process_jobs)))
		return {};
	running = true;
	auto result = std::make_shared<LodMeshCheck>();
	jobs.push_back({std::move(source), std::move(target), std::move(replacement), result});
	return result;
}
