#include "RayMesh.h"
#include "IndexBuffer.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace Dx12Ray {

HitMaterials::HitMaterials(std::span<const std::vector<MaterialTexture>> runs, HitCoordinates uv)
	: run_count(UINT(runs.size())), coordinates(std::move(uv))
{
	for (size_t i = 0; i < runs.size(); ++i) {
		for (const auto &texture : runs[i]) {
			if (!texture.original)
				continue;
			if (observed.insert(texture.original).second) {
				MaterialTexture native{};
				native.original = texture.original;
				native.slot = texture.slot;
				native.source = texture.source;
				columns.try_emplace(texture.original, run_count, native);
			}
			auto it = columns.find(texture.original);
			if (it == columns.end())
				continue;
			auto &column = it->second;
			// The descriptor shadow rounds nonzero LOD clamps and clears the mapping for other planes.
			if (column[i].resource || !texture.resource || texture.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
					!texture.source.mapping || texture.source.clamp || !texture.source.format || !texture.source.mips ||
					texture.slot != column.front().slot || texture.source != column.front().source) {
				columns.erase(it);
				continue;
			}
			column[i] = texture;
		}
	}
}

void HitCoordinates::Intersect(const HitCoordinates &other)
{
	std::erase_if(channels, [&](const auto &entry) {
		auto it = other.channels.find(entry.first);
		if (it == other.channels.end())
			return true;
		const auto &a = entry.second, &b = it->second;
		return a.resource.Get() != b.resource.Get() || a.address != b.address || a.stride != b.stride ||
			a.offset != b.offset || a.vertices != b.vertices || a.format != b.format;
	});
}

bool MaterialTexture::operator==(const MaterialTexture &other) const
{
	const auto &x = view.Texture2D, &y = other.view.Texture2D;
	return original == other.original && resource == other.resource && replacement == other.replacement &&
		source == other.source && view.Format == other.view.Format &&
		view.Shader4ComponentMapping == other.view.Shader4ComponentMapping &&
		x.MostDetailedMip == y.MostDetailedMip && x.MipLevels == y.MipLevels &&
		x.PlaneSlice == y.PlaneSlice && x.ResourceMinLODClamp == y.ResourceMinLODClamp;
}

void HitMaterials::Merge(const HitMaterials &pass)
{
	if (run_count != pass.run_count) {
		run_count = 0;
		columns.clear();
		coordinates = {};
		return;
	}
	coordinates.Intersect(pass.coordinates);
	// Registers are local to each pixel shader. Only passes reading the
	// same native texture must agree on its replacement for every draw.
	for (auto source : pass.observed) {
		auto incoming = pass.columns.find(source);
		if (observed.insert(source).second) {
			if (incoming != pass.columns.end())
				columns.emplace(*incoming);
		} else if (auto current = columns.find(source); current != columns.end() &&
				(incoming == pass.columns.end() || current->second != incoming->second)) {
			columns.erase(current);
		}
	}
}

std::optional<Geometry> Draw::Key(UINT64 vertex_id, UINT64 index_id) const
{
	UINT stride = vertices.StrideInBytes;
	if (!vertex_id || !index_id || !stride || !count || !vertices.BufferLocation || !Dx12ContainsIndices(indices, start, count))
		return {};
	const UINT width = Dx12IndexWidth(indices.Format);
	INT64 delta = INT64(base) * stride;
	if ((delta < 0 && UINT64(-delta) >= vertices.BufferLocation) ||
			(delta >= 0 && (UINT64(delta) >= vertices.SizeInBytes || UINT64(delta) > UINT64_MAX - vertices.BufferLocation)))
		return {};
	return Geometry{{vertex_id, vertices.BufferLocation + delta}, {index_id, indices.BufferLocation + UINT64(start) * width},
		stride, width, count};
}

bool Selection::Add(const Pose &pose, const Draw &draw)
{
	auto &ib = draw.indices;
	if (!pose.output || !pose.count || !pose.stride || pose.skin != draw.skin || draw.vertices.BufferLocation != pose.output ||
			draw.vertices.StrideInBytes != pose.stride || UINT64(pose.count) * pose.stride != draw.vertices.SizeInBytes ||
			!Dx12ContainsIndices(ib, draw.start, draw.count))
		return false;
	const UINT width = Dx12IndexWidth(ib.Format);
	const auto address = ib.BufferLocation + UINT64(draw.start) * width;
	if (draw.packed) {
		const auto &key = draw.packed->key;
		return key.width == width && key.count == draw.count && key.base == draw.base && key.vertices == pose.count &&
			AddPacked(draw.packed, address);
	}
	if (!draw.count || draw.count % 3 || draw.count > UINT_MAX - indices)
		return false;
	runs.push_back({address, width, draw.count, indices / 3, draw.base, {}});
	indices += draw.count;
	return true;
}

bool Selection::AddPacked(const std::shared_ptr<const IndexBlock> &block, UINT64 address)
{
	if (!block || block->key.count > UINT_MAX - indices)
		return false;
	const auto &key = block->key;
	runs.push_back({address, key.width, key.count, indices / 3, key.base, block});
	indices += key.count;
	return true;
}

bool IndexRun::operator==(const IndexRun &other) const
{
	return address == other.address && width == other.width && count == other.count &&
		first_primitive == other.first_primitive && base == other.base &&
		(packed == other.packed || (packed && other.packed && packed->key == other.packed->key));
}

static std::atomic<UINT64> packed_bytes;

IndexBlock::IndexBlock(IndexKey key) : key(key) {}

IndexBlock::~IndexBlock()
{
	packed_bytes -= reserved;
}

IndexBlock::Result IndexBlock::Create(IndexKey key, std::span<const BYTE> bytes)
{
	if (!key.id || !key.vertices || !key.count || key.count % 3 || (key.width != 2 && key.width != 4) ||
			key.offset % key.width || key.offset > bytes.size() || key.count > (bytes.size() - key.offset) / key.width)
		return std::unexpected(IndexError{IndexError::SourceRange});
	auto block = std::shared_ptr<IndexBlock>(new IndexBlock(key));
	const UINT64 size = UINT64(key.count) * sizeof(UINT);
	if (packed_bytes.fetch_add(size) + size > (32 << 20)) {
		packed_bytes -= size;
		return std::unexpected(IndexError{IndexError::Budget});
	}
	block->reserved = size;
	block->data = std::make_unique_for_overwrite<UINT[]>(key.count);
	const BYTE *src = bytes.data() + key.offset;
	auto pack = [&]<typename Index>() -> Result {
		for (UINT i = 0; i < key.count; ++i) {
			Index value;
			memcpy(&value, src, sizeof(Index));
			src += sizeof(Index);
			INT64 vertex = INT64(value) + key.base;
			if (vertex < 0 || vertex >= key.vertices)
				return std::unexpected(IndexError{IndexError::VertexRange, i, vertex});
			block->data[i] = UINT(vertex);
			block->min_vertex = (std::min)(block->min_vertex, UINT(vertex));
			block->max_vertex = (std::max)(block->max_vertex, UINT(vertex));
		}
		return block;
	};
	return key.width == 2 ? pack.operator()<UINT16>() : pack.operator()<UINT>();
}

bool Selection::HasPackedIndices(UINT vertices) const
{
	UINT written = 0;
	for (const auto &run : runs) {
		if (!run.packed || run.packed->key.vertices != vertices || run.packed->key.count != run.count ||
				run.count > indices - written || run.first_primitive != written / 3)
			return false;
		written += run.count;
	}
	return indices && written == indices;
}

bool Selection::CopyIndices(UINT vertices, std::span<UINT> output) const
{
	if (output.size() != indices || !HasPackedIndices(vertices))
		return false;
	for (const auto &run : runs)
		memcpy(output.data() + run.first_primitive * 3, run.packed->Values().data(), run.count * sizeof(UINT));
	return true;
}

}
