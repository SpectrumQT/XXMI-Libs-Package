#include "RayTrace.h"
#include "RasterCapture.h"
#include "IndexBuffer.h"

#include <algorithm>
#include <bit>
#include <d3d11.h>
#include <format>
#include <mutex>
#include <ranges>
#include <set>
#include <span>
#include <unordered_set>
#include <wincrypt.h>
#include <wrl/implements.h>

#include "../../ThirdPartyLibs/nlohmann/json.hpp"
#include "../ResourceHash.h"
#include "../globals.h"
#include "../profiling.h"
#include "Dx12CommandList.h"
#include "Dx12Device.h"
#include "DrawPath.h"
#include "Dxc.h"
#include "HashDump.h"
#include "ReadbackRing.h"
#include "ResourceTracker.h"
#include "TextureHash.h"
#include "ShimObjects.h"
#include "util.h"

#pragma comment(lib, "crypt32.lib")

using Microsoft::WRL::ComPtr;
using nlohmann::json;

std::atomic<bool> dx12_sample_rays;
std::atomic<bool> dx12_track_scene;
std::atomic<bool> dx12_track_ray_materials;
std::atomic<bool> dx12_track_ray_commands;
std::atomic<bool> dx12_track_rays;
std::atomic<bool> dx12_track_ray_meshes;
static std::atomic<bool> trace_enabled;
static std::atomic<bool> ray_visibility;
static std::atomic<bool> ray_materials;
static std::atomic<bool> ray_registration;
static std::atomic<bool> ray_raster;
std::atomic<UINT> dx12_ray_session;
static std::atomic<bool> dxr_submitted;
static std::atomic<UINT> last_ray_frame;
static constexpr UINT idle_limit = 120;
static UINT idle_frames;
static bool automatic;
static bool capture_frames;
static std::atomic<UINT64> next_id;
static std::atomic<UINT> config_generation;
static std::atomic<size_t> trace_bytes;
static std::atomic<size_t> recorded_bytes;
static constexpr size_t trace_limit = 192 << 20;
static constexpr size_t recording_limit = 128 << 20;

struct IndexRequest {
	UINT64 resource, address;
	UINT count, width;
	auto operator<=>(const IndexRequest &) const = default;
};

static std::mutex index_lock;
static std::set<IndexRequest> pending_indices;
static std::map<Dx12Ray::IndexKey, std::shared_ptr<const Dx12Ray::IndexBlock>> packed_draws;

static void publish(std::string_view records)
{
	if (!trace_enabled)
		return;
	auto before = trace_bytes.fetch_add(records.size(), std::memory_order_relaxed);
	if (before >= trace_limit)
		return;
	Dx12WriteRayTrace(records);
	if (before + records.size() >= trace_limit)
		Dx12WriteRayTrace(json{{"type", "limit"}}.dump() + '\n');
}

static INT64 ray_ticks()
{
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return now.QuadPart;
}

static void publish_event(const json &event)
{
	publish(event.dump() + '\n');
}

void Dx12RaySubmitted()
{
	dxr_submitted.store(true, std::memory_order_relaxed);
}

void Dx12RayRecording::RecordDXR()
{
	has_dxr = true;
	const UINT frame = dx12_frame;
	if (last_ray_frame.load(std::memory_order_relaxed) != frame)
		last_ray_frame.store(frame, std::memory_order_relaxed);
}

static bool track_skin_cache()
{
	return ray_raster || ray_registration;
}

static void sampling(bool enabled, bool active)
{
	dx12_sample_rays = active && enabled && trace_bytes < trace_limit && recorded_bytes < recording_limit;
	dx12_track_scene = active && (dx12_sample_rays || ray_visibility);
	dx12_track_ray_materials = active && (ray_materials || (dx12_sample_rays && dx12_track_ray_meshes));
	dx12_track_ray_commands = active && (dx12_track_scene || track_skin_cache());
}

void Dx12ConfigureRayTrace(const Dx12RayOptions &options)
{
	std::lock_guard lock(index_lock);
	const bool resume = automatic && options.automatic && dx12_ray_session;
	dx12_ray_session = 0;
	pending_indices.clear();
	packed_draws.clear();
	++config_generation;
	automatic = options.automatic;
	if (!resume)
		idle_frames = idle_limit;
	trace_enabled = options.trace;
	ray_visibility = options.visibility;
	ray_materials = options.visibility && options.materials;
	ray_registration = options.registration;
	ray_raster = options.raster;
	dx12_track_ray_meshes = options.trace_meshes || options.visibility || track_skin_cache();
	dx12_track_rays = options.trace || dx12_track_ray_meshes;
	Dx12RasterLog::Configure(options.raster && options.diagnostics);
	capture_frames = options.capture && Dx12RasterLog::enabled;
	const bool active = dx12_track_rays && (!automatic || resume);
	Dx12RasterLog::Capture::Configure(capture_frames ? config_generation.load() : 0, active);
	sampling(options.trace, active);
	if (active)
		dx12_ray_session = config_generation.load();
}

void Dx12TraceRasterSection(const TextureOverride &source, const std::wstring &path, UINT hash, const PaletteDeclaration &range)
{
	Dx12RasterLog::Write(Dx12RasterLog::Section{config_generation, range.owner, hash, range.first, range.count, uintptr_t(&source),
		to_utf8(path), to_utf8(source.ini_section), range.pixel_checks, range.unsupported_pixels,
		range.registration ? UINT(range.registration->textures.size()) : 0u, UINT(range.pixel_bindings.size())});
}

static bool available(Dx12RayRecording &record)
{
	if (dx12_sample_rays ? record.events.size() < (8 << 20) && recorded_bytes < recording_limit :
			dx12_track_ray_commands && record.ordinal < 65536)
		return true;
	record.dropped++;
	return false;
}

static void advance(Dx12RayRecording &record)
{
	if (!record.id) {
		record.id = ++next_id;
		record.first_frame = dx12_frame;
		record.meshes.generation = record.session;
	}
	if (record.predicated)
		record.meshes.commands.push_back({record.ordinal + 1, Dx12Ray::Invalidate{}});
	++record.ordinal;
}

static void record_event(Dx12GraphicsCommandList *list, json event)
{
	auto &record = list->mRays;
	advance(record);
	if (!dx12_sample_rays || !event.contains("type"))
		return;
	event["record"] = record.id;
	event["ordinal"] = record.ordinal;
	event["frame"] = UINT(dx12_frame);
	if (record.predicated)
		event["predicated"] = true;
	auto line = event.dump();
	if (recorded_bytes.fetch_add(line.size() + 1) + line.size() + 1 >= recording_limit) {
		sampling(false, dx12_ray_session != 0);
		publish_event({{"type", "limit"}});
	}
	record.events += line;
	record.events += '\n';
}

struct SkinBindings {
	struct Buffer {
		Dx12RayRecording::CacheDispatch::View view;
		UINT reg;
		UINT64 address, bytes;
		size_t trace_index;
		std::optional<std::pair<UINT, UINT>> hashes;
	};
	struct ConstantBuffer {
		UINT reg;
		UINT64 address;
	};
	std::vector<Buffer> buffers;
	std::vector<ConstantBuffer> constants;
	bool partial = false;
};

static bool bindings(json *event, Dx12GraphicsCommandList *list, bool compute, bool details,
		std::vector<UINT64> *writes = nullptr, UINT64 uavs = UINT64_MAX, SkinBindings *skin = nullptr)
{
	bool partial_writes = false;
	const bool writes_only = writes && !details;
	auto writable = [uavs](UINT space, UINT reg) {
		return space || reg >= 64 || (uavs & (1ull << reg));
	};
	const auto &state = list->mState;
	UINT64 tables = compute ? list->mRays.compute_tables : list->mRays.graphics_tables;
	const auto &root = compute ? state.compute : state.graphics;
	auto *signature = Dx12ListRootSignature(list, compute);
	if (!signature) {
		if (event)
			(*event)["unknown_root"] = true;
		return false;
	}
	auto *heap = state.view_heap;
	if (event && !writes_only) {
		(*event)["heap"] = uintptr_t(heap);
		(*event)["signature"] = uintptr_t(root.signature);
		(*event)["root_flags"] = signature->flags;
	}
	if (event && !writes_only && compute && root.constants_set) {
		for (UINT i = 0; i < signature->parameters.size(); ++i) {
			auto &param = signature->parameters[i];
			if (param.type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
				continue;
			auto mask = param.constant_mask(0, param.constant_count);
			if (mask && (root.constants_set & mask) == mask)
				(*event)["constants"].push_back({{"space", param.space}, {"reg", param.reg},
					{"data", std::span(root.constants + param.constant_offset, param.constant_count)}});
		}
	}
	unsigned long index;
	UINT budget = 256;
	const auto parameters = writes_only ? root.set & signature->uav_parameters : root.set;
	for (UINT64 mask = parameters; _BitScanForward64(&index, mask); mask &= mask - 1) {
		if (index >= signature->parameters.size())
			continue;
		const auto &param = signature->parameters[index];
		UINT64 value = root.values[index];
		if (param.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
			if (param.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS || !value)
				continue;
			if (skin && !param.space && param.type == D3D12_ROOT_PARAMETER_TYPE_CBV)
				skin->constants.push_back({param.reg, value});
			const bool written = writes && param.type == D3D12_ROOT_PARAMETER_TYPE_UAV && writable(param.space, param.reg);
			if (written)
				writes->push_back(Dx12BufferSerial(value));
			if (!event || writes_only || (!details && param.type != D3D12_ROOT_PARAMETER_TYPE_SRV))
				continue;
			json binding = {{"param", index}, {"type", param.type}, {"space", param.space},
				{"reg", param.reg}, {"address", value}};
			if (written)
				binding["resource"] = writes->back();
			(*event)["roots"].push_back(std::move(binding));
			continue;
		}
		for (const auto &range : param.ranges) {
			if (range.type == D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER || (!details &&
					range.type != (writes_only ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV)))
				continue;
			const bool resolve = event && event->contains("inline_candidates") && range.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV &&
				(range.flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE);
			const bool readable = heap && (heap->mRayVersions || (skin && !writes && !event));
			auto *first = readable && (tables & (1ull << index)) ? Dx12SlotFromGpuHandle(heap, value, range.offset) : nullptr;
			if (!first || !range.count || range.count > budget || range.count > heap->mCount - (first - heap->mSlots) ||
					range.base > UINT_MAX - (range.count - 1) || (value - heap->mGpuStart) % heap->mIncrement) {
				if (skin)
					skin->partial = true;
				if (event)
					(*event)["partial_tables"] = true;
				if (writes) {
					// A truncated read-only table cannot overwrite a cached pose.
					partial_writes |= uavs == UINT64_MAX || (range.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV &&
						(range.space || !range.count || range.base >= 64 || (uavs >> range.base) &
							(range.count >= 64 ? UINT64_MAX : (1ull << range.count) - 1)));
				}
				if (resolve)
					(*event)["partial_volatile_srvs"] = true;
				continue;
			}
			if (resolve) {
				auto &record = list->mRays;
				if (record.volatile_srvs.size() >= 4096) {
					(*event)["partial_volatile_srvs"] = true;
				} else {
					(*event)["volatile_srvs"] = true;
					record.volatile_srvs.push_back({heap, {first, range.count}, value, record.ordinal + 1,
						index, range.base, range.space, range.offset});
				}
			}
			budget -= range.count;
			for (UINT i = 0; i < range.count; ++i) {
				const bool written = writes && range.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && writable(range.space, range.base + i);
				if (writes_only && !written)
					continue;
				Dx12RayRecording::VolatileUav *target = nullptr;
				if (written && (range.flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE)) {
					auto &targets = list->mRays.volatile_uavs;
					if (targets.size() >= 65536)
						partial_writes = true;
					else {
						const auto version = heap->mRayVersions[first + i - heap->mSlots].load(std::memory_order_acquire);
						target = &targets.emplace_back(heap, first + i, version, 0);
					}
				}
				const auto slot = heap->ReadSlot(first + i);
				if ((range.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && slot.kind != DX12_VIEW_SRV) ||
						(range.type == D3D12_DESCRIPTOR_RANGE_TYPE_UAV && slot.kind != DX12_VIEW_UAV) ||
						(range.type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV && slot.kind != DX12_VIEW_CBV))
					continue;
				if (writes_only && slot.dimension && slot.dimension != D3D12_UAV_DIMENSION_BUFFER)
					continue;
				bool as = range.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV &&
					slot.dimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
				if (!as && ((!details && !writes_only) || !slot.resource))
					continue;
				Dx12ResourceInfo info;
				if (!as) {
					if (!Dx12GetResourceInfo(slot.resource, &info))
						continue;
					if (info.va) {
						if (written) {
							writes->push_back(info.serial);
							if (target)
								target->resource = info.serial;
						}
						if (skin && !range.space)
							skin->buffers.push_back({{first + i, info.serial, slot.offset, slot.size, slot.format, slot.kind},
								range.base + i, info.va, info.desc.Width, event ? (*event)["views"].size() : 0});
					}
				}
				if (!event || writes_only)
					continue;
				json binding = {{"param", index}, {"space", range.space}, {"reg", range.base + i},
					{"table", value}, {"index", range.offset + i}, {"flags", range.flags}};
				if (as) {
					binding["address"] = slot.offset;
					(*event)["as"].push_back(std::move(binding));
				} else {
					binding["resource"] = info.serial;
					binding["kind"] = slot.kind;
					if (info.va) {
						binding["va"] = info.va;
						binding["bytes"] = info.desc.Width;
						binding["first"] = slot.offset;
						binding["elements"] = slot.size;
						binding["format"] = slot.format;
					}
					(*event)["views"].push_back(std::move(binding));
				}
			}
		}
	}
	if (event && writes && event->contains("partial_tables"))
		(*event)["partial_writes"] = partial_writes;
	return !partial_writes;
}

static std::optional<UINT64> compute_uavs(Dx12GraphicsCommandList *list, const Dx12ShaderInfo &shader)
{
	auto *signature = Dx12ListRootSignature(list, true);
	if (!signature || (signature->flags & D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED))
		return {};
	if (!shader.unmasked)
		return shader.uav;
	// A scene in a nonzero register space can exceed the reflection mask.
	if (ray_visibility && shader.queries)
		return UINT64_MAX;
	return {};
}

static std::optional<UINT64> shaders(json &event, Dx12GraphicsCommandList *list, bool dispatch = false)
{
	std::optional<UINT64> uavs;
	auto *pipeline = Dx12ListPipeline(list);
	if (pipeline) {
		for (auto *shader : pipeline->shaders) {
			if (!shader)
				continue;
			auto *stage = dx12_stage_names[shader->stage];
			if (dx12_sample_rays)
				event[stage] = shader->hash;
			if (dispatch && shader->stage == DX12_STAGE_CS && shader->reflected) {
				uavs = compute_uavs(list, *shader);
				if (dx12_sample_rays && uavs && !shader->unmasked)
					event["cs_uav"] = *uavs;
			}
			if (!dx12_sample_rays || !shader->queries)
				continue;
			const bool compute = shader->stage == DX12_STAGE_CS;
			const auto &root = compute ? list->mState.compute : list->mState.graphics;
			auto *signature = Dx12ListRootSignature(list, compute);
			event["inline_candidates"].push_back(stage);
			auto &sites = event["inline_queries"][stage] = json::array();
			for (const auto &query : *shader->queries) {
				json site = {{"operations", query.operations}};
				switch (query.Classify()) {
				case DxilRayQuery::Access::Unresolved: site["access"] = "unresolved"; break;
				case DxilRayQuery::Access::Status: site["access"] = "status_only"; break;
				case DxilRayQuery::Access::Distance: site["access"] = "distance"; break;
				case DxilRayQuery::Access::HitAttributes: site["access"] = "hit_attributes"; break;
				case DxilRayQuery::Access::CandidateHandling: site["access"] = "candidate_handling"; break;
				}
				if (query.scene) {
					site["space"] = query.scene->space;
					site["reg"] = query.scene->reg;
					Dx12RegisterLocation location;
					if (signature && Dx12LocateRegister(signature, shader->stage, D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
							query.scene->space, query.scene->reg, &location) && (root.set & (1ull << location.parameter))) {
						site["param"] = location.parameter;
						if (location.table)
							site["index"] = location.offset;
					}
				}
				if (query.constant_flags)
					site["constant_flags"] = *query.constant_flags;
				if (query.flags)
					site["flags"] = *query.flags;
				if (query.mask)
					site["mask"] = *query.mask;
				sites.push_back(std::move(site));
			}
		}
	}
	return uavs;
}

static Dx12Ray::IndexBlock::Result create_indices(Dx12Ray::IndexKey key, std::span<const BYTE> bytes)
{
	auto block = Dx12Ray::IndexBlock::Create(key, bytes);
	if (block || block.error().reason != Dx12Ray::IndexError::Budget)
		return block;
	// Cached draws must yield the shared index budget to live scenes, including raster poses.
	{
		std::lock_guard lock(index_lock);
		packed_draws.clear();
	}
	return Dx12Ray::IndexBlock::Create(key, bytes);
}

static Dx12Ray::IndexBlock::Result pack_draw(Dx12RayRecording &record, const Dx12Ray::Draw &draw,
		ShimBuffer *buffer)
{
	using Dx12Ray::IndexError;
	if (!buffer || !record.ib.BufferLocation || !draw.vertices.StrideInBytes)
		return std::unexpected(IndexError{IndexError::SourceUnavailable});
	auto &r = buffer->r;
	if (r.foreign || r.mapped_for_write || r.shadow_pending || r.upload_pending || ShimNotReady(&r) ||
			!r.byte_width || r.shadow.size() < r.byte_width ||
			(r.cpu_only ? !r.game_upload || r.game_upload_version != r.version : !r.resource || r.shadow_version != r.version))
		return std::unexpected(IndexError{IndexError::SourceUnavailable});
	auto address = r.cpu_only ? r.game_upload_va : r.resource->GetGPUVirtualAddress();
	const UINT width = Dx12IndexWidth(draw.indices.Format);
	if (!address || draw.indices.BufferLocation < address ||
			draw.indices.BufferLocation - address >= r.byte_width ||
			!Dx12ContainsIndices(draw.indices, draw.start, draw.count))
		return std::unexpected(IndexError{IndexError::SourceRange});
	UINT64 offset = draw.indices.BufferLocation - address + UINT64(draw.start) * width;
	if (offset >= r.byte_width)
		return std::unexpected(IndexError{IndexError::SourceRange});
	Dx12Ray::IndexKey key{buffer->id, r.version, UINT(offset), width, draw.count,
		draw.vertices.SizeInBytes / draw.vertices.StrideInBytes, draw.base};
	auto [it, inserted] = record.blocks.try_emplace(key);
	if (!inserted)
		return it->second;
	{
		std::lock_guard lock(index_lock);
		auto previous = packed_draws.find(key);
		if (previous != packed_draws.end()) {
			it->second = previous->second;
			return it->second;
		}
	}
	it->second = create_indices(key, {r.shadow.data(), r.byte_width});
	if (it->second) {
		std::lock_guard lock(index_lock);
		if (packed_draws.size() >= 4096)
			packed_draws.clear();
		packed_draws.try_emplace(key, *it->second);
	}
	return it->second;
}

static json attribute(const Dx12InputElement &element, const D3D12_VERTEX_BUFFER_VIEW &stream)
{
	return {{"slot", element.slot}, {"semantic", element.semantic}, {"index", element.index},
		{"format", element.format}, {"offset", element.offset}, {"instance", element.per_instance},
		{"address", stream.BufferLocation}, {"stride", stream.StrideInBytes}, {"bytes", stream.SizeInBytes}};
}

static const char *vertex_fetch(json *inputs, Dx12GraphicsCommandList *list, const Dx12ShaderInfo &shader)
{
	const auto &layout = *shader.vertex_fetch;
	auto &record = list->mRays;
	const auto &state = list->mState;
	const auto &root = state.graphics;
	auto *signature = root.signature ? Dx12FindRootSignature(root.signature) : nullptr;
	auto *heap = state.view_heap;
	if (!signature || !heap || !heap->mRayVersions)
		return !signature ? "vertex_signature" : "vertex_heap";
	if (record.vertex_fetches.size() >= 4096)
		return "vertex_fetch_limit";
	const auto tables = track_skin_cache() ? record.graphics_view_tables : record.graphics_tables;
	const char *failure = "vertex_table_range";
	auto locate = [&](UINT reg) -> std::optional<Dx12RegisterLocation> {
		Dx12RegisterLocation location;
		if (!Dx12LocateRegister(signature, DX12_STAGE_VS, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, reg, &location) || !location.table) {
			failure = "vertex_register";
			return {};
		}
		const auto bit = 1ull << location.parameter;
		if (!(tables & root.set & bit)) {
			failure = root.set & bit ? "vertex_heap_changed" : "vertex_table_unset";
			return {};
		}
		return location;
	};
	if (inputs) {
		auto &fetch = (*inputs)["vertex_fetch"];
		if (layout.xyz)
			fetch["xyz"] = *layout.xyz;
		if (layout.pair) {
			fetch["pair"] = layout.pair->reg;
			fetch["cb"] = layout.pair->cb;
			fetch["word"] = layout.pair->word;
			if (layout.channels) {
				fetch["channels"] = layout.channels->reg;
				fetch["width_word"] = layout.channels->width_word;
				fetch["channel_mask"] = layout.channels->mask;
			}
			if (layout.masked) {
				fetch["masked"] = layout.masked->reg;
				fetch["mask_word"] = layout.masked->mask_word;
			}
		}
	}
	Dx12RayRecording::VertexFetch item{heap, record.ordinal + 1, G->frame_no, dx12_frame, shader.vertex_fetch};
	if (layout.xyz || layout.pair) {
		if (auto location = locate(layout.xyz ? *layout.xyz : layout.pair->reg)) {
			const UINT parameter = location->parameter;
			const UINT64 handle = root.values[parameter];
			if (layout.xyz)
				item.xyz = Dx12SlotFromGpuHandle(heap, handle, location->offset);
			auto slots = Dx12Ray::RasterSlots::Resolve(layout, signature->parameters[parameter].ranges);
			if (slots && (!layout.xyz || item.xyz) && (handle - heap->mGpuStart) % heap->mIncrement == 0 &&
					Dx12SlotFromGpuHandle(heap, handle, 0)) {
				item.table_parameter = parameter;
				if (inputs) {
					auto &table = (*inputs)["vertex_table"];
					table = {{"parameter", parameter}, {"count", slots->count}, {"vectors", slots->vectors}};
					if (layout.xyz)
						table["xyz"] = slots->xyz;
					if (layout.channels)
						table["channels"] = slots->channels;
					if (layout.masked)
						table["colors"] = slots->colors;
				}
			}
		}
	}
	if (layout.pair) {
		auto slot = [&](UINT reg) -> const Dx12DescriptorSlot* {
			auto location = locate(reg);
			return location ? Dx12SlotFromGpuHandle(heap, root.values[location->parameter], location->offset) : nullptr;
		};
		const auto cb = layout.pair->cb;
		item.pair = slot(layout.pair->reg);
		if (layout.channels)
			item.channels = slot(layout.channels->reg);
		if (layout.masked)
			item.masked = slot(layout.masked->reg);
		Dx12RegisterLocation location;
		if ((item.pair || item.channels || item.masked) && Dx12LocateRegister(signature, DX12_STAGE_VS, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, cb, &location) &&
				!location.table && (root.set & (1ull << location.parameter))) {
			UINT64 base = root.values[location.parameter];
			ID3D12Resource *buffer;
			if (base && Dx12FindBuffer(base, &buffer, &item.offset)) {
				item.resource = Dx12ResourceSerial(buffer);
				item.cb_parameter = location.parameter;
				item.address = base;
				if (cb < DX12_CB_SIZES)
					item.cb_bytes = shader.cb_bytes[cb];
			}
		}
	}
	if (!item.xyz && !item.pair && !item.channels && !item.masked)
		return failure;
	record.vertex_fetches.push_back(std::move(item));
	return nullptr;
}

struct ShimGuard {
	ShimGuard() { Dx12ShimLock(); }
	~ShimGuard() { Dx12ShimUnlock(); }
};

static std::vector<UINT16> group_numbers(const ProjectedDraws::Groups &groups)
{
	std::vector<UINT16> result;
	result.reserve(groups.count());
	for (UINT16 i = 0; i < groups.size(); ++i)
		if (groups[i])
			result.push_back(i);
	return result;
}

static void projected_draws(json &event, const ProjectedDraws &projection)
{
	event["mesh_scale"] = projection.mesh_scale ? json(*projection.mesh_scale) : json(nullptr);
	if (projection.mod_enabled)
		event["mod_enabled"] = *projection.mod_enabled;
	auto &runs = event["projected_draws"] = json::array();
	for (const auto &draw : projection.draws)
		runs.push_back({draw.count, draw.start, draw.base_vertex});
	if (const auto &mesh = projection.mesh) {
		auto &result = event["projected_mesh"];
		result = {{"source", mesh->source}, {"width", mesh->width}, {"indices", mesh->indices},
			{"bounds", projection.bounds}, {"snapshot", bool(mesh->files)}};
		if (mesh->blend_source)
			result["blend_source"] = mesh->blend_source;
		if (mesh->map_width)
			result["remap"] = {{"offset", mesh->map_offset}, {"width", mesh->map_width}};
		if (projection.blend_groups)
			result["blend_groups"] = group_numbers(*projection.blend_groups);
		for (const auto &stream : mesh->streams)
			result["streams"].push_back({{"slot", stream.slot}, {"source", stream.source}, {"stride", stream.stride},
				{"format", stream.format}, {"vertices", stream.vertices}});
	}
}

static void raster_inputs(json *event, Dx12GraphicsCommandList *list, DrawCallInfo call, UINT64 vertex_id)
{
	const auto &state = list->mState;
	auto &positions = state.vertex_buffers[0];
	if (positions.StrideInBytes != 12 || !state.pipeline)
		return;
	auto *pipeline = Dx12ListPipeline(list);
	auto *shader = pipeline ? pipeline->shaders[DX12_STAGE_VS] : nullptr;
	if (!shader || (!event && !shader->vertex_fetch))
		return;
	Profiling::Spike::Scope spike(Profiling::Spike::DX12_RASTER_INPUTS);
	auto *inputs = event ? &(*event)["raster_inputs"] : nullptr;
	const char *failure = dx12_track_ray_meshes && shader->reflected && shader->vertex_fetch ?
		vertex_fetch(inputs, list, *shader) : "vertex_reflection";
	if (inputs)
		(*inputs)["override_hashes"] = json::array();
	std::optional<ShimGuard> guard;
	if (dx12_track_ray_meshes)
		guard.emplace();
	auto &record = list->mRays;
	auto make_draw = [&]() {
		Dx12RasterLog::Draw draw{};
		draw.recorded = dx12_frame;
		draw.ordinal = record.ordinal + 1;
		draw.vertices = positions.SizeInBytes / 12;
		auto &pass = draw.pass;
		pass.vs = shader->hash;
		if (auto *ps = pipeline->shaders[DX12_STAGE_PS])
			pass.ps = ps->hash;
		pass.pipeline = uintptr_t(state.pipeline);
		pass.vb = vertex_id;
		pass.ib = Dx12BufferSerial(state.index_buffer.BufferLocation);
		pass.start = call.FirstIndex;
		pass.count = call.IndexCount;
		if (state.viewport_count) {
			const auto &view = state.viewports[0];
			pass.viewport = {view.TopLeftX, view.TopLeftY, view.Width, view.Height};
		}
		pass.target_count = (std::min)(state.render_target_count, UINT(pass.targets.size()));
		for (UINT i = 0; i < pass.target_count; ++i)
			pass.targets[i] = Dx12ResourceSerial(state.render_targets[i].resource);
		if (state.has_depth_stencil)
			pass.depth = Dx12ResourceSerial(state.depth_stencil.resource);
		return draw;
	};
	std::optional<Dx12RasterLog::Draw> unmatched;
	bool missing_views = false;
	for (auto &match : indexed_overrides(&call, guard.has_value())) {
		if (inputs) {
			auto &hashes = (*inputs)["override_hashes"];
			if (hashes.empty() || hashes.back() != match.hash)
				hashes.push_back(match.hash);
			if (match.count) {
				json request = {{"hash", match.hash}, {"owner", match.owner}, {"first", match.first}, {"count", match.count}};
				if (match.projected_draws)
					projected_draws(request, *match.projected_draws);
				(*inputs)["palette_ranges"].push_back(std::move(request));
			}
		}
		if (!match.count)
			continue;
		const bool fetched = !record.vertex_fetches.empty() && record.vertex_fetches.back().ordinal == record.ordinal + 1;
		const bool files = match.projected_draws && match.projected_draws->mesh && match.projected_draws->mesh->files;
		const bool eligible = files && !record.predicated && call.InstanceCount == 1 && !call.FirstInstance && !call.FirstVertex &&
				state.topology == D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST && !(positions.SizeInBytes % 12);
		if (fetched && eligible) {
			auto &fetch = record.vertex_fetches.back();
			fetch.native_vertices = positions.SizeInBytes / 12;
			if (Dx12RasterLog::enabled && !fetch.diagnostic) {
				fetch.diagnostic = std::make_unique<Dx12RasterLog::Draw>(make_draw());
				fetch.diagnostic->retained_view_table = fetch.table_parameter != UINT_MAX &&
					!(record.graphics_tables & (1ull << fetch.table_parameter));
			}
			fetch.requests.push_back({match.hash, match.owner, match.first, match.count, {match.source}});
		} else if (Dx12RasterLog::enabled && shader->vertex_fetch) {
			missing_views |= !fetched && eligible;
			if (!unmatched) {
				unmatched = make_draw();
				unmatched->fallback = !fetched ? failure : !files ? "mesh_projection" : "draw_parameters";
			}
			unmatched->candidates.push_back({uintptr_t(match.source), match.owner, match.hash, match.first, match.count,
				match.projected_draws ? match.projected_draws->mod_enabled : std::nullopt});
		}
	}
	if (missing_views)
		record.pending_unmatched = std::make_unique<Dx12RasterLog::Draw>(std::move(*unmatched));
	else if (unmatched) {
		Dx12RasterLog::Batch batch{config_generation, UINT(dx12_frame), 0, 0, record.id};
		batch.draws.push_back(std::move(*unmatched));
		Dx12RasterLog::Write(std::move(batch));
	}
	if (!inputs)
		return;
	for (auto &element : pipeline->input_layout) {
		if (element.slot >= ARRAYSIZE(state.vertex_buffers))
			continue;
		(*inputs)["layout"].push_back(attribute(element, state.vertex_buffers[element.slot]));
	}
	for (UINT reg = 0; reg < DX12_CB_SIZES; ++reg)
		if (shader->cbv & (1ull << reg))
			(*inputs)["constants"].push_back({reg, shader->cb_bytes[reg]});
	(*inputs)["srv"] = {shader->srv[0], shader->srv[1]};
	if (pipeline->vb_reads_known)
		(*inputs)["vertex_buffer_mask"] = pipeline->vb_read_slots;
}

void Dx12RayRecording::ResetOverrides()
{
	vb = {};
	ib = {};
	skin = 0;
	textures.clear();
	streams.clear();
}

static Dx12Ray::TextureView texture_view(const Dx12DescriptorSlot &slot)
{
	return {slot.format, slot.texture.first_mip, slot.size, slot.texture.min_mip, slot.texture.component_mapping};
}

void Dx12RayRecording::BindTexture(Dx12GraphicsCommandList *list, UINT slot, UINT parameter, UINT offset, const ShimView &view)
{
	const auto &state = list->mState;
	auto *heap = state.view_heap;
	UINT64 original = 0;
	Dx12Ray::TextureView source_view = {};
	if (heap && heap->mRayVersions && (graphics_tables & (1ull << parameter))) {
		const auto source = heap->ReadSlot(Dx12SlotFromGpuHandle(heap, state.graphics.values[parameter], offset));
		if (source.kind == DX12_VIEW_SRV && source.resource) {
			original = Dx12ResourceSerial(source.resource);
			if (source.dimension == D3D12_SRV_DIMENSION_TEXTURE2D)
				source_view = texture_view(source);
		}
	}
	auto *texture = static_cast<ShimTexture2D*>(view.resource11);
	const bool generated = !view.resource->foreign && (view.resource->desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
	if (!texture->ray_id || (generated && texture->ray_version != view.resource->version)) {
		texture->ray_id = ShimNextId();
		texture->ray_version = view.resource->version;
		texture->ray_texture.reset();
	}
	const auto &range = view.range;
	auto *resource = !generated && view.resource->read_only_file && !view.resource->foreign ? view.resource->resource : nullptr;
	textures.push_back({{original, texture->ray_id, slot, resource, view.desc12.srv, source_view},
		range.mip, range.mips, range.slice, range.slices, generated ? texture : nullptr});
}

struct Dx12RayTexture {
	ComPtr<ID3D12Resource> resource;
	UINT64 fence;
};

static bool reserve_bytes(std::atomic<UINT64> &budget, UINT64 required)
{
	auto available = budget.load();
	do {
		if (available < required)
			return false;
	} while (!budget.compare_exchange_weak(available, available - required));
	return true;
}

static std::atomic<UINT64> texture_budget{64ull << 20};

static std::shared_ptr<Dx12RayTexture> capture_texture(ShimTexture2D *texture, UINT64 replacement)
{
	auto &source = texture->r;
	if (!source.version || source.version != texture->ray_version || texture->ray_id != replacement || source.desc.DepthOrArraySize != 1 ||
			source.desc.SampleDesc.Count != 1 || ShimPlaneCount(&source) != 1)
		return {};
	if (auto existing = texture->ray_texture.lock())
		return existing;
	auto *device = dx12_shim->device;
	auto desc = source.desc;
	desc.Flags = D3D12_RESOURCE_FLAG_NONE;
	const UINT64 bytes = device->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
	if (!bytes || !reserve_bytes(texture_budget, bytes))
		return {};
	auto copy = std::make_shared<Dx12RayTexture>();
	D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
	const GUID lifetime = {0x12e28db5,0x1753,0x4e87,{0x9d,0x41,0x4f,0x7b,0xb6,0xa0,0x6f,0x68}};
	// Hit surfaces can retain the D3D12 resource after the recording retires.
	auto charge = std::make_unique<UINT64>(bytes);
	if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
			D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&copy->resource))) ||
			!Dx12NotifyDestruction(copy->resource.Get(), lifetime, [](void *context) {
				std::unique_ptr<UINT64> size(static_cast<UINT64*>(context));
				texture_budget += *size;
			}, charge.get())) {
		texture_budget += bytes;
		return {};
	}
	charge.release();
	if (!Dx12ShimTransition(&source, D3D12_RESOURCE_STATE_COPY_SOURCE))
		return {};
	auto *list = Dx12ShimList();
	list->CopyResource(copy->resource.Get(), source.resource);
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {copy->resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
	list->ResourceBarrier(1, &barrier);
	Dx12ShimSetState(&source, D3D12_RESOURCE_STATE_COMMON);
	Dx12ShimDeferRelease(copy->resource.Get());
	copy->fence = Dx12ShimPendingFence();
	texture->ray_texture = copy;
	return copy;
}

static UINT64 texture_id(const Dx12DescriptorSlot &slot)
{
	return slot.kind == DX12_VIEW_SRV && slot.dimension == D3D12_SRV_DIMENSION_TEXTURE2D && slot.resource
		? Dx12ResourceSerial(slot.resource) : 0;
}

static void native_inputs(json *event, Dx12RayRecording &record, const Dx12CmdState &state)
{
	auto &pass = record.raster_passes.emplace_back();
	pass.ordinal = record.ordinal + 1;
	pass.surface = record.meshes.commands.size() - 1;
	auto *pipeline = state.pipeline ? Dx12FindPipeline(state.pipeline) : nullptr;
	if (!pipeline)
		return;
	if (event) {
		for (const auto &element : pipeline->input_layout) {
			if (element.per_instance || element.slot >= ARRAYSIZE(state.vertex_buffers))
				continue;
			const auto &view = state.vertex_buffers[element.slot];
			ID3D12Resource *resource;
			UINT64 offset;
			if (!view.BufferLocation || !view.StrideInBytes || !Dx12FindBuffer(view.BufferLocation, &resource, &offset))
				continue;
			auto input = attribute(element, view);
			input["resource"] = Dx12ResourceSerial(resource);
			input["buffer_offset"] = offset;
			(*event)["native_attributes"].push_back(std::move(input));
		}
	}
	const auto *pixel = pipeline->shaders[DX12_STAGE_PS];
	const auto &root = state.graphics;
	auto *signature = root.signature ? Dx12FindRootSignature(root.signature) : nullptr;
	auto *heap = state.view_heap;
	if (!pixel || !pixel->reflected || !signature || !heap || !heap->mRayVersions)
		return;
	pass.heap = heap;
	for (UINT word = 0; word < ARRAYSIZE(pixel->srv); ++word) {
		for (auto mask = pixel->srv[word]; mask; mask &= mask - 1) {
			UINT slot = word * 64 + std::countr_zero(mask);
			Dx12RegisterLocation location;
			if (!Dx12LocateRegister(signature, DX12_STAGE_PS, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, slot, &location) ||
					!location.table || !(record.graphics_tables & root.set & (1ull << location.parameter)))
				continue;
			auto *view = Dx12SlotFromGpuHandle(heap, root.values[location.parameter], location.offset);
			if (!view)
				continue;
			const auto snapshot = heap->ReadSlot(view);
			const auto id = texture_id(snapshot);
			pass.sources.push_back({view, id, slot, id ? texture_view(snapshot) : Dx12Ray::TextureView{}});
		}
	}
	std::ranges::sort(pass.sources, {}, &Dx12RayRecording::RasterPass::Source::resource);
}

static Dx12Ray::HitCoordinates raster_overrides(json *event, const Dx12RayRecording &record,
		const Dx12CmdState &state, UINT vertices)
{
	Dx12Ray::HitCoordinates coordinates;
	if (event) {
		for (const auto &texture : record.textures) {
			const auto &binding = texture.binding;
			(*event)["textures"].push_back({{"slot", binding.slot}, {"original", binding.original},
				{"replacement", binding.replacement}, {"dimension", binding.view.ViewDimension}, {"format", binding.view.Format},
				{"mip", texture.mip}, {"mips", texture.mips}, {"slice", texture.slice}, {"slices", texture.slices}});
		}
	}
	auto *pipeline = record.streams.empty() ? nullptr : Dx12FindPipeline(state.pipeline);
	if (!pipeline)
		return coordinates;
	for (const auto &element : pipeline->input_layout) {
		auto stream = std::ranges::find(record.streams, element.slot, &Dx12RayRecording::Stream::slot);
		if (stream == record.streams.end())
			continue;
		if (event) {
			auto input = attribute(element, stream->view);
			input["id"] = stream->id;
			input["version"] = stream->version;
			input["buffer_offset"] = stream->offset;
			input["buffer_bytes"] = stream->bytes;
			(*event)["attributes"].push_back(std::move(input));
		}
		if (vertices && stream->resource && stream->offset < stream->bytes && !element.per_instance &&
				!_stricmp(element.semantic.c_str(), "TEXCOORD")) {
			auto view = stream->view;
			view.SizeInBytes = (std::min)(view.SizeInBytes, stream->bytes - stream->offset);
			coordinates.Add(element.index, element.format, element.offset, {stream->resource.Get(), view}, vertices);
		}
	}
	return coordinates;
}

void Dx12RayRecording::Draw(Dx12GraphicsCommandList *list, DrawKind kind, UINT count, UINT instances, UINT start, INT base,
		UINT first, ShimBuffer *buffer, const Dx12ShaderInfo *pixel)
{
	if (!available(*this))
		return;
	auto &state = list->mState;
	bool original = kind == DrawKind::Original;
	if (pending_unmatched && (kind == DrawKind::Native || kind == DrawKind::ProcessedNative)) {
		native_unmatched.push_back(std::move(*pending_unmatched));
		pending_unmatched.reset();
	}
	if (original) {
		pending_unmatched.reset();
		ResetOverrides();
		color_coordinates.reset();
		material_runs.clear();
	}
	auto &vertices = vb.BufferLocation ? vb : state.vertex_buffers[0];
	auto &indices = ib.BufferLocation ? ib : state.index_buffer;
	const bool capture = dx12_sample_rays;
	// Only prepare draws within the scene pairing window.
	const UINT last = last_ray_frame.load(std::memory_order_relaxed);
	const bool scene = capture || (ray_visibility && dx12_frame - last <= 2);
	const bool raster = original && track_skin_cache() && vertices.StrideInBytes == 12 && count && !base && !first &&
		instances == 1 && !predicated;
	if (!scene && !raster)
		return;
	json event;
	if (capture)
		event = {{"type", original ? "draw" : kind == DrawKind::Mod ? "mod" :
			kind == DrawKind::Auxiliary ? "auxiliary_draw" : kind == DrawKind::Unsupported ? "unsupported_draw" : "native"},
			{"draw", list->mDraws + original}, {"count", count}, {"instances", instances},
			{"start", start}, {"base", base}, {"first_instance", first}, {"vb", vertices.BufferLocation},
			{"vb_bytes", vertices.SizeInBytes}, {"stride", vertices.StrideInBytes}, {"ib", indices.BufferLocation},
			{"ib_bytes", indices.SizeInBytes}, {"format", indices.Format}};
	if (original) {
		D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
		const auto vertex_id = Dx12BufferSerial(vertices.BufferLocation, &flags);
		const bool writable = vertex_id && (flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		if (writable && (capture || raster))
			raster_inputs(capture ? &event : nullptr, list, {DrawCall::DrawIndexedInstanced, 0, count, instances, UINT(base), start, first, nullptr, 0}, vertex_id);
		const bool fetched = !vertex_fetches.empty() && vertex_fetches.back().ordinal == ordinal + 1;
		if (!scene && (!fetched || vertex_fetches.back().requests.empty())) {
			if (fetched)
				vertex_fetches.pop_back();
			if (pending_unmatched)
				advance(*this);
			return;
		}
		auto index_id = Dx12BufferSerial(indices.BufferLocation);
		const Dx12Ray::Draw draw{vertices, indices, start, count, base};
		if (auto key = draw.Key(vertex_id, index_id)) {
			meshes.commands.push_back({ordinal + 1, Dx12Ray::Surface{*key, UINT(list->mDraws + 1), {},
				instances != 1 || first || state.topology != D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST}});
		} else if (!capture && fetched)
			vertex_fetches.pop_back();
		if (!capture) {
			advance(*this);
			return;
		}
		event["vb_id"] = vertex_id;
		event["ib_id"] = index_id;
		shaders(event, list);
		bindings(&event, list, false, event.contains("inline_candidates"));
		for (UINT i = 0; i < state.render_target_count && i < ARRAYSIZE(state.render_targets); i++)
			event["targets"].push_back(Dx12ResourceSerial(state.render_targets[i].resource));
	} else if (!meshes.commands.empty()) {
		if (capture && (kind == DrawKind::Native || kind == DrawKind::ProcessedNative))
			event["processed"] = kind == DrawKind::ProcessedNative;
		auto *surface = std::get_if<Dx12Ray::Surface>(&meshes.commands.back().command);
		if (surface && surface->number == list->mDraws) {
			if (capture && !vertex_fetches.empty() && vertex_fetches.back().ordinal == ordinal) {
				const auto &fetch = vertex_fetches.back();
				if (fetch.raster)
					event["raster_prepared"] = true;
				else if (ray_raster && !fetch.requests.empty() && (kind == DrawKind::Native || kind == DrawKind::ProcessedNative))
					event["raster_fallback"] = fetch.raster_fallback;
			}
			// A custom effect can accompany ordinary draws in just one pass.
			// History requires a second, complete pass with exactly the same base mesh.
			if (kind == DrawKind::Auxiliary && skin && instances == 1 && !first)
				surface->auxiliary = true;
			else if (kind != DrawKind::Mod || instances != 1 || first)
				surface->unsupported = true;
			else {
				Dx12Ray::Draw draw{vertices, indices, start, count, base, skin};
				if (skin) {
					auto packed = pack_draw(*this, draw, buffer);
					if (!capture && !ray_materials) {
						if (packed)
							draw.packed = std::move(*packed);
						surface->outputs.push_back(std::move(draw));
						advance(*this);
						return;
					}
					const auto targets = pixel ? pixel->target_mask & ((1u << state.render_target_count) - 1) : 0;
					if (capture) {
						event["skin_write"] = skin;
						event["color_targets"] = targets;
						event["record_qpc"] = ray_ticks();
						if (pixel)
							event["ps"] = pixel->hash;
					}
					auto uv = raster_overrides(capture ? &event : nullptr, *this, state, targets && packed ? (*packed)->key.vertices : 0);
					auto &run = material_runs.emplace_back();
					if (targets) {
						if (color_coordinates)
							color_coordinates->Intersect(uv);
						else {
							native_inputs(capture ? &event : nullptr, *this, state);
							color_coordinates = std::move(uv);
						}
						run.reserve(textures.size());
						const auto &sources = raster_passes.back().sources;
						for (const auto &texture : textures) {
							auto matches = std::ranges::equal_range(sources, texture.binding.original, {}, &RasterPass::Source::resource);
							if (!texture.binding.original || matches.size() != 1 || matches.front().slot != texture.binding.slot ||
									matches.front().view != texture.binding.source)
								continue;
							auto &binding = run.emplace_back(texture.binding);
							if (!texture.generated || !packed || predicated || list->mBundle || list->mInRenderPass ||
									binding.view.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D)
								continue;
							auto [copy, inserted] = texture_copies.try_emplace(binding.replacement);
							if (inserted) {
								copy->second = capture_texture(static_cast<ShimTexture2D*>(texture.generated.Get()), binding.replacement);
								if (copy->second)
									Dx12ShimPin(list, copy->second->resource.Get());
							}
							if (copy->second)
								binding.resource = copy->second->resource;
						}
					}
					if (packed)
						draw.packed = std::move(*packed);
					if (capture && draw.packed) {
						event["index_id"] = draw.packed->key.id;
						event["index_version"] = draw.packed->key.version;
						event["index_offset"] = draw.packed->key.offset;
					} else if (capture) {
						const auto &error = packed.error();
						switch (error.reason) {
						case Dx12Ray::IndexError::SourceUnavailable: event["index_error"] = "source"; break;
						case Dx12Ray::IndexError::SourceRange: event["index_error"] = "source_range"; break;
						case Dx12Ray::IndexError::Budget: event["index_error"] = "budget"; break;
						case Dx12Ray::IndexError::VertexRange:
							event["index_error"] = "vertex_range";
							event["index_position"] = error.position;
							event["vertex"] = error.vertex;
							break;
						}
					}
				}
				surface->outputs.push_back(std::move(draw));
			}
		}
	}
	if (capture)
		record_event(list, std::move(event));
	else
		advance(*this);
}

void Dx12RayRecording::RejectedIndices(Dx12GraphicsCommandList *list, const D3D12_INDEX_BUFFER_VIEW &view, UINT start, UINT count)
{
	if (!meshes.commands.empty()) {
		auto *surface = std::get_if<Dx12Ray::Surface>(&meshes.commands.back().command);
		if (surface && surface->number == list->mDraws)
			surface->unsupported = true;
	}
	if (!available(*this))
		return;
	if (dx12_sample_rays)
		record_event(list, {{"type", "rejected_indices"}, {"draw", list->mDraws}, {"start", start}, {"count", count},
			{"ib", view.BufferLocation}, {"ib_bytes", view.SizeInBytes}, {"format", view.Format}});
	else
		advance(*this);
}

void Dx12RayRecording::Skipped(Dx12GraphicsCommandList *list)
{
	if (meshes.commands.empty())
		return;
	auto *surface = std::get_if<Dx12Ray::Surface>(&meshes.commands.back().command);
	if (surface && surface->number == list->mDraws && surface->outputs.empty() && !surface->unsupported && !surface->auxiliary && available(*this)) {
		surface->skipped = true;
		if (dx12_sample_rays)
			record_event(list, {{"type", "skipped_draw"}, {"draw", list->mDraws}});
		else
			advance(*this);
	}
}

void Dx12RayRecording::Graphics(Dx12GraphicsCommandList *list)
{
	if (!available(*this))
		return;
	if (!dx12_sample_rays) {
		advance(*this);
		return;
	}
	json event = {{"type", "graphics"}, {"draw", list->mDraws + 1}};
	auto &state = list->mState;
	shaders(event, list);
	bindings(&event, list, false, true);
	for (UINT i = 0; i < state.render_target_count && i < ARRAYSIZE(state.render_targets); i++)
		event["targets"].push_back(Dx12ResourceSerial(state.render_targets[i].resource));
	record_event(list, std::move(event));
}

static std::optional<Dx12RayRecording::CacheDispatch> sample_constants(Dx12GraphicsCommandList *list, SkinBindings &inputs, UINT groups, json *event);
static void capture_deformation(Dx12GraphicsCommandList *list, Dx12RayRecording::CacheDispatch &dispatch);

static void record_visibility(json &event, Dx12RayRecording::Visibility decision)
{
	using enum Dx12RayRecording::Visibility::Kind;
	switch (decision.kind) {
	case Native: break;
	case Private: event["private_visibility_tlas"] = decision.address; break;
	case VerifyDescriptor: event["pending_visibility_tlas"] = decision.address; break;
	case ResolveScene: event["pending_visibility_source"] = decision.address; break;
	}
}

void Dx12RayRecording::Dispatch(Dx12GraphicsCommandList *list, UINT x, UINT y, UINT z, bool overrides)
{
	auto issue = [&] { list->mOrig->Dispatch(x, y, z); };
	auto visibility = overrides || !x || !y || !z ? Visibility{} : DispatchVisibility(list, false, issue);
	if (visibility.kind == Visibility::Native)
		issue();
	if (!available(*this))
		return;
	const bool capture = dx12_sample_rays;
	bool details = capture;
	std::optional<UINT64> uavs;
	if (!capture) {
		auto *pso = Dx12ListPipeline(list);
		auto *cs = pso ? pso->shaders[DX12_STAGE_CS] : nullptr;
		if (overrides || !cs || !cs->reflected || (cs->unmasked && (!ray_visibility || !cs->queries))) {
			Unsupported(list, "dispatch");
			return;
		}
		if (!cs->has_uav || !x || !y || !z) {
			if (ray_visibility)
				advance(*this);
			return;
		}
		uavs = compute_uavs(list, *cs);
		if (!uavs) {
			Unsupported(list, "dispatch");
			return;
		}
		details = track_skin_cache() && cs->skin_cache && y == 1 && z == 1;
	}
	json event;
	if (capture) {
		event = {{"type", "dispatch"}, {"groups", {x,y,z}}, {"dispatch", list->mDispatches}};
		record_visibility(event, visibility);
		if (overrides)
			event["overrides"] = true;
		uavs = shaders(event, list, !overrides);
	}
	auto &writes = dispatch_writes;
	writes.clear();
	SkinBindings inputs;
	const bool skin = details && y == 1 && z == 1;
	const bool complete = bindings(capture ? &event : nullptr, list, true, details, &writes, uavs.value_or(UINT64_MAX), skin ? &inputs : nullptr);
	if (overrides || !complete || std::ranges::contains(writes, UINT64(0)))
		meshes.commands.push_back({ordinal + 1, Dx12Ray::Invalidate{}});
	else if (x && y && z) {
		if (skin && !writes.empty()) {
			auto dispatch = sample_constants(list, inputs, x, capture ? &event : nullptr);
			if (dispatch && cache_dispatches.size() < 4096) {
				if (dispatch->layout->extra && !written_deltas.empty())
					capture_deformation(list, *dispatch);
				dispatch->unique_output = uavs && *uavs != UINT64_MAX && std::ranges::count(writes, dispatch->output.resource) == 1;
				if (dx12_track_ray_meshes)
					cache_outputs[dispatch->output].push_back(UINT(cache_dispatches.size()));
				cache_dispatches.push_back(std::move(*dispatch));
			}
		}
		for (auto resource : writes)
			if (resource)
				meshes.commands.push_back({ordinal + 1, Dx12Ray::Write{resource, UINT(list->mDispatches)}});
	}
	record_event(list, std::move(event));
}

UINT64 Dx12RayRecording::Skin(Dx12GraphicsCommandList *list, UINT64 native, ID3D12Resource *replacement, UINT count, UINT stride)
{
	if (!available(*this))
		return 0;
	auto serial = Dx12BufferSerial(native);
	UINT64 address = replacement->GetGPUVirtualAddress();
	UINT64 write = ++next_id;
	if (serial && address && count && stride) {
		const Dx12Ray::Range source{serial, native};
		skin_writes.insert_or_assign(source, write);
		meshes.commands.push_back({ordinal + 1, Dx12Ray::Skin{{source, address, count, stride, write}, UINT(list->mDispatches)}});
	}
	if (dx12_sample_rays)
		record_event(list, {{"type", "skin"}, {"record_qpc", ray_ticks()}, {"dispatch", list->mDispatches}, {"native", native}, {"skin_write", write},
			{"native_id", serial}, {"mod", address}, {"count", count}, {"stride", stride}});
	else
		advance(*this);
	return write;
}

void Dx12RayRecording::TrackGeometry(Dx12Ray::GeometryHistory::Change change)
{
	if (geometry_changes.empty())
		geometry_generation = session;
	if (geometry_changes.size() == Dx12Ray::GeometryHistory::limit) {
		geometry_changes.clear();
		geometry_changes.push_back({});
	}
	geometry_changes.push_back(change);
}

void Dx12RayRecording::CopyAS(Dx12GraphicsCommandList *list, UINT64 dst, UINT64 src, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode)
{
	if (!ray_visibility && (trace_bytes >= trace_limit || recorded_bytes >= recording_limit))
		return;
	if (trace_enabled) {
		const bool copy = !predicated && (mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE ||
			mode == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
		TrackGeometry({{Dx12BufferSerial(dst), dst}, copy ? Dx12Ray::Range{Dx12BufferSerial(src), src} : Dx12Ray::Range{}});
	}
	if (!dx12_track_scene || !available(*this))
		return;
	meshes.commands.push_back({ordinal + 1, Dx12Ray::Bottom{{0, dst}}});
	if (dx12_sample_rays)
		record_event(list, {{"type", "copy_as"}, {"dst", dst}, {"src", src}, {"mode", mode}});
	else
		advance(*this);
}

void Dx12RayRecording::Unsupported(Dx12GraphicsCommandList *list, const char *reason)
{
	if (!available(*this))
		return;
	meshes.commands.push_back({ordinal + 1, Dx12Ray::Invalidate{}});
	if (dx12_sample_rays)
		record_event(list, {{"type", "unsupported"}, {"reason", reason}});
	else
		advance(*this);
}

static Dx12Ray::Write buffer_write(const Dx12ResourceInfo &info, UINT64 offset, UINT64 bytes)
{
	Dx12Ray::Write write{info.serial, 0};
	if (bytes && info.va && !info.placed && offset <= info.desc.Width && bytes <= info.desc.Width - offset) {
		write.address = info.va + offset;
		write.bytes = bytes;
	}
	return write;
}

void Dx12RayRecording::Clear(Dx12GraphicsCommandList *list, ID3D12Resource *resource, UINT64 offset, UINT64 bytes)
{
	Dx12ResourceInfo info;
	if (!available(*this) || !Dx12GetResourceInfo(resource, &info) || !info.va)
		return;
	meshes.commands.push_back({ordinal + 1, buffer_write(info, offset, bytes)});
	if (dx12_sample_rays)
		record_event(list, {{"type", "clear"}, {"dst_id", info.serial}, {"dst_offset", offset}, {"bytes", bytes}});
	else
		advance(*this);
}

void Dx12RayRecording::Copy(Dx12GraphicsCommandList *list, ID3D12Resource *dst, ID3D12Resource *src,
		UINT64 dst_offset, UINT64 src_offset, UINT64 bytes)
{
	if (!available(*this))
		return;
	Dx12ResourceInfo info;
	const UINT64 id = Dx12GetResourceInfo(dst, &info) ? info.serial : 0;
	if (id) {
		auto write = buffer_write(info, dst_offset, bytes);
		if (dx12_track_ray_materials && info.va && bytes)
			write.copy = Dx12Ray::Write::Copy{src, src_offset, dst_offset, bytes};
		meshes.commands.push_back({ordinal + 1, write});
	}
	if (!dx12_sample_rays) {
		if (id || ray_visibility)
			advance(*this);
		return;
	}
	if (bytes && !(bytes % D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT) &&
			!(dst_offset % D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT) && table_uploads.size() < 64 &&
			!std::ranges::contains(table_uploads, id))
		table_uploads.push_back(id);
	record_event(list, {{"type", "copy"}, {"dst_id", id}, {"src_id", Dx12ResourceSerial(src)},
		{"dst_offset", dst_offset}, {"src_offset", src_offset}, {"bytes", bytes}});
}

void Dx12RayRecording::Barrier(Dx12GraphicsCommandList *list, const D3D12_RESOURCE_BARRIER &barrier)
{
	if (!available(*this))
		return;
	if (!dx12_track_scene && barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_ALIASING)
		return;
	if (!predicated && (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV || barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION))
		++barrier_events;
	if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_UAV) {
		auto id = Dx12ResourceSerial(barrier.UAV.pResource);
		if (id || !barrier.UAV.pResource)
			meshes.commands.push_back({ordinal + 1, Dx12Ray::Barrier{id}});
		if (dx12_sample_rays)
			record_event(list, {{"type", "uav"}, {"resource", id}});
		else
			advance(*this);
	} else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
		meshes.commands.push_back({ordinal + 1, Dx12Ray::Invalidate{}});
		if (dx12_sample_rays)
			record_event(list, {{"type", "alias"}, {"before", Dx12ResourceSerial(barrier.Aliasing.pResourceBefore)},
				{"after", Dx12ResourceSerial(barrier.Aliasing.pResourceAfter)}});
		else
			advance(*this);
	} else if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
		if (!dx12_sample_rays) {
			advance(*this);
			return;
		}
		const auto &t = barrier.Transition;
		record_event(list, {{"type", "transition"}, {"resource", Dx12ResourceSerial(t.pResource)},
			{"before", t.StateBefore}, {"after", t.StateAfter}, {"subresource", t.Subresource}, {"flags", barrier.Flags}});
	}
}

void Dx12TraceFence(ID3D12CommandQueue *queue, ID3D12Fence *fence, UINT64 value, UINT64 order, bool signal)
{
	publish_event({{"type", signal ? "signal" : "wait"}, {"queue", uintptr_t(queue)}, {"fence", uintptr_t(fence)},
		{"order", order}, {"value", value}, {"frame", UINT(dx12_frame)}, {"record_qpc", ray_ticks()}});
}

static std::atomic<UINT64> allocated;
struct RaygenScene {
	UINT space, reg, count, offset;
};

using RaygenScenes = std::map<std::string, RaygenScene>;

struct Dx12Ray::ScenePool::Readback {
	Dx12ReadbackRing ring;
	ComPtr<ID3D12Fence> fence;
	UINT64 last = 0;
	~Readback() { ring.Release(); }
};

struct Dx12RaySamples {
	enum class Kind { Instances, Raygen, Hits, Arguments, Table, Groups, Constants, Indices, Mesh, Selector, Material,
		RasterDecision, DispatchDecision };
	struct Sample {
		Kind kind;
		UINT ordinal;
		UINT count;
		UINT stride;
		UINT64 offset;
		UINT64 address;
		UINT64 resource = 0;
		const BYTE *tables = nullptr;
	};
	std::shared_ptr<Dx12Ray::ScenePool::Readback> readback;
	std::weak_ptr<Dx12Ray::ScenePool> owner;
	Dx12ReadbackRing &ring;
	std::vector<Sample> reads;
	struct UploadSelector {
		UINT slot, stride;
		bool cbv;
		UINT64 resource, base, width, start, offset;
	};
	struct RayUpload {
		D3D12_DISPATCH_RAYS_DESC desc{};
		std::array<BYTE, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES + sizeof(UINT64)> prefix;
		UINT64 address;
	};
	struct LocalHeap {
		ComPtr<ID3D12DescriptorHeap> heap;
		std::vector<UploadSelector> uploads;
		std::vector<std::pair<UINT, UINT>> structured_fields;
		std::shared_ptr<const RaygenScenes> raygens;
		std::map<UINT64, UINT64> scenes;
		UINT owner = 0;
		std::optional<RayUpload> submitted;
	};
	std::map<UINT, LocalHeap> local_heaps;
	std::vector<Dx12Ray::Scene> scenes;
	Dx12Ray::GeometryHistory::Snapshots layouts;
	std::vector<std::shared_ptr<Dx12Ray::SceneStorage>> storage;
	UINT64 generation;
	UINT64 record = 0, order = 0;
	UINT index = 0, submitted_frame = 0;
	const char *raster_rejection = nullptr;
	std::optional<Dx12RasterLog::Batch> diagnostics;
	UINT hit_objects = 0, hit_draws = 0, paired_streams = 0;
	bool pending = false;
	UINT64 index_bytes = 0;
	UINT index_count = 0;
	std::unique_ptr<Dx12Ray::IndexBounds> index_bounds;
	std::unique_ptr<Dx12Ray::IndirectTables> tables;
	std::deque<Dx12ReadbackRing> table_pages;
	UINT64 table_bytes = 0;
	struct PoseRead {
		std::vector<UINT> builds;
		UINT vertex;
		UINT64 offset;
		bool vectors;
	};
	std::vector<PoseRead> poses;
	std::optional<UINT64> material_offset;
	UINT material_ordinal = 0;
	std::vector<Dx12Ray::MaterialProbe::Batch> material_batches;
	std::vector<std::weak_ptr<const Dx12Ray::SkinIndexCheck>> deferred_checks;

	std::pair<UINT, UINT> Bounds(const Sample &sample) const
	{
		const auto *data = ring.data + sample.offset;
		auto bounds = [&](auto *values) -> std::pair<UINT, UINT> {
			auto [low, high] = std::minmax_element(values, values + sample.count);
			return {*low, *high};
		};
		if (sample.stride == 2)
			return bounds(reinterpret_cast<const UINT16*>(data));
		return bounds(reinterpret_cast<const UINT*>(data));
	}

	Dx12RaySamples(std::shared_ptr<Dx12Ray::ScenePool::Readback> storage, const std::shared_ptr<Dx12Ray::ScenePool> &pool)
		: readback(std::move(storage)), owner(pool), ring(readback->ring), generation(readback->last) {}

	bool FirstSubmission() const { return generation == readback->last + 1; }

	~Dx12RaySamples()
	{
		for (auto &page : table_pages)
			page.Release();
		allocated -= ring.size + table_bytes;
		if (index_bounds)
			allocated -= D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
		if (auto pool = owner.lock(); pool && !pending && generation < UINT64_MAX - 1) {
			ring.head = 0;
			ring.starts.clear();
			readback->last = generation;
			std::lock_guard guard(pool->lock);
			auto &cache = pool->Readbacks(ring.size);
			if (cache.idle.size() < cache.limit)
				cache.idle.push_back(std::move(readback));
		}
	}
};

static std::mutex pending_lock;
static std::vector<std::shared_ptr<Dx12RaySamples>> pending;

static const char *reserve_sample(Dx12GraphicsCommandList *list, Dx12RaySamples::Kind kind, UINT64 bytes, UINT64 *dst)
{
	auto &samples = list->mRays.samples;
	if (!samples) {
		const auto context = list->mDevice->RayScene();
		const bool large = kind == Dx12RaySamples::Kind::Instances || kind == Dx12RaySamples::Kind::Arguments ||
			kind == Dx12RaySamples::Kind::Constants || kind == Dx12RaySamples::Kind::Indices;
		auto &cache = large ? context.pool->large_readbacks : context.pool->Readbacks(bytes);
		const UINT64 capacity = cache.capacity;
		if (allocated.fetch_add(capacity) + capacity > (32 << 20)) {
			allocated -= capacity;
			return "budget";
		}
		std::shared_ptr<Dx12Ray::ScenePool::Readback> readback;
		{
			std::lock_guard guard(context.pool->lock);
			if (!cache.idle.empty()) {
				readback = std::move(cache.idle.back());
				cache.idle.pop_back();
			}
		}
		if (!readback) {
			readback = std::make_shared<Dx12Ray::ScenePool::Readback>();
			if (!readback->ring.Create(context.device, capacity)) {
				allocated -= capacity;
				return "readback";
			}
			if (FAILED(context.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&readback->fence)))) {
				allocated -= capacity;
				return "fence";
			}
		}
		samples = std::make_shared<Dx12RaySamples>(std::move(readback), context.pool);
	}
	return samples->ring.Alloc(bytes, dst) ? nullptr : "full";
}

static Dx12Ray::DecisionReadback sample_decision(Dx12GraphicsCommandList *list, Dx12RaySamples::Kind kind,
		UINT ordinal, bool feedback = false)
{
	UINT64 offset;
	if ((!feedback && (!trace_enabled || trace_bytes >= trace_limit)) ||
			reserve_sample(list, kind, sizeof(UINT64), &offset))
		return {};
	auto &samples = *list->mRays.samples;
	samples.reads.push_back({kind, ordinal, 1, sizeof(UINT64), offset, 0});
	return {samples.ring.resource, offset};
}

// Preparation runs under the shim lock. Queue retirement may release pins on
// other threads, including after the recording was reset.
static constexpr UINT64 in_flight_scenes = 3;
static std::atomic<UINT64> mesh_bytes;

static UINT64 available_mesh_bytes()
{
	constexpr UINT64 limit = 64ull << 20;
	const UINT64 capacity = ray_visibility ? in_flight_scenes * limit : limit;
	const UINT64 used = mesh_bytes.load();
	return used >= capacity ? 0 : (std::min)(limit, capacity - used);
}

struct SkinSource {
	Dx12Device *device;
	std::shared_ptr<Dx12Ray::SkinProgram> program;
	Dx12Ray::SkinStreams streams;
	Dx12Ray::RasterFormat format;
	mutable std::unique_ptr<Dx12Ray::IndexBounds> bounds;
	UINT64 bytes = 0;
	~SkinSource() { mesh_bytes -= bytes; }
};

struct SkinAttributes {
	Dx12Ray::RasterStreams streams;
	UINT64 bytes = 0;

	bool Complete(const Dx12Ray::SkinFiles &files) const {
		return (!files.channels || streams.channels) && (!files.colors || streams.rgba8);
	}
	~SkinAttributes() { mesh_bytes -= bytes; }
};

struct Dx12ProjectedSkin {
	std::shared_ptr<const SkinAttributes> full_attributes;
	std::shared_ptr<const SkinSource> source;
	std::shared_ptr<const Dx12Ray::SkinWeights> weights;
	std::shared_ptr<const Dx12Ray::SkinFiles> files;
	UINT owner, hash;
	std::vector<Dx12Ray::SkinPlan::Section> sections;
	std::vector<Dx12Ray::Selection> parts;
	std::vector<bool> shape_sections;
	UINT vertex;
	UINT64 bytes = 0;
	const Dx12Ray::RasterStreams &Attributes() const {
		return full_attributes ? full_attributes->streams : weights->CompactAttributes();
	}
	~Dx12ProjectedSkin() { mesh_bytes -= bytes; }
};

struct CapturedPose {
	Dx12Ray::VertexStream positions;
	UINT64 bytes = 0;
	~CapturedPose() { mesh_bytes -= bytes; }
};

struct Dx12Ray::SceneStorage {
	std::unique_ptr<Dx12Ray::BottomLevel> bottom;
	std::shared_ptr<CapturedPose> pose;
	std::vector<std::unique_ptr<Dx12Ray::BottomLevel>> native;
	std::unique_ptr<Dx12Ray::GeometrySnapshot> original;
	Geometry first_geometry = {};
	UINT first_vertices = 0, part_count = 0;
	D3D12_RAYTRACING_GEOMETRY_FLAGS first_flags = {};
	std::unique_ptr<Dx12Ray::PrivateScene> scene;
	std::shared_ptr<ID3D12Resource> instances;
	UINT64 bytes = 0;
	const BottomLevel *VisibilityLevel(const SceneDevice &context, UINT64 &budget, std::unique_ptr<BottomLevel> &build) const
	{
		if (bottom->Address())
			return bottom.get();
		Replacement part{0, CapturedMesh{*bottom, pose->positions}};
		build = BottomLevel::Prepare(context, {}, {&part, 1}, budget);
		return build.get();
	}
	~SceneStorage()
	{
		scene.reset();
		bottom.reset();
		native.clear();
		original.reset();
		instances.reset();
		mesh_bytes -= bytes;
	}
};

class RayMeshPin : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
public:
	std::shared_ptr<Dx12Ray::SceneStorage> storage = std::make_shared<Dx12Ray::SceneStorage>();
};

void Dx12RayRecording::BuildMesh(Dx12GraphicsCommandList *list, ID3D12Resource *positions, UINT64 skin_write,
		UINT count, UINT stride)
{
	if (meshes.commands.empty() || dropped || predicated || list->mBundle || list->mInRenderPass ||
			list->mVersion < 4 || list->mDevice->mVersion < 5 || !available(*this))
		return;
	auto *surface = std::get_if<Dx12Ray::Surface>(&meshes.commands.back().command);
	if (!surface || surface->number != list->mDraws || surface->outputs.empty() || surface->unsupported)
		return;
	Dx12Ray::Pose pose{surface->original.vertices, positions->GetGPUVirtualAddress(), count, stride, skin_write};
	Dx12Ray::Selection selection;
	const bool capture = dx12_sample_rays;
	json event;
	if (capture)
		event = {{"type", "mesh_build"}, {"selection_qpc", ray_ticks()}, {"draw", surface->number}, {"skin_write", skin_write}};
	selection.runs.reserve(surface->outputs.size());
	for (auto &draw : surface->outputs) {
		if (!draw.packed || !selection.Add(pose, draw)) {
			if (capture)
				event["sample"] = draw.packed ? "pose_or_layout" : "index_data";
			record_event(list, std::move(event));
			return;
		}
	}
	if (color_coordinates) {
		auto &pass = raster_passes.back();
		auto materials = std::make_shared<Dx12Ray::HitMaterials>(material_runs, std::move(*color_coordinates));
		for (const auto &source : pass.sources)
			if (source.resource)
				materials->Observe(source.resource);
		pass.materials = std::move(materials);
	}
	auto cached = std::ranges::find_if(built, [&](auto &entry) { return entry.skin == skin_write && entry.selection == selection; });
	if (cached != built.end()) {
		surface->replacement = cached->pin;
		return;
	}
	auto *device = list->mDevice->mOrig;
	D3D12_FEATURE_DATA_D3D12_OPTIONS5 options = {};
	if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) ||
			options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
		return;
	const UINT64 available_bytes = available_mesh_bytes();
	UINT64 budget = available_bytes;
	Dx12Ray::Replacement replacement{0, Dx12Ray::TriangleMesh{positions, surface->outputs.front().vertices, selection, true}};
	auto pin = Microsoft::WRL::Make<RayMeshPin>();
	if (!pin)
		return;
	auto &storage = *pin->storage;
	const auto context = list->mDevice->RayScene();
	storage.bottom = Dx12Ray::BottomLevel::Pack(context, {}, {&replacement, 1}, budget);
	if (capture && storage.bottom && !storage.bottom->Allocate(context, budget))
		storage.bottom.reset();
	UINT64 offset = 0;
	bool readback = false;
	if (capture && storage.bottom) {
		const char *failure = storage.bottom->EnableSizeQuery(device, budget) ?
			reserve_sample(list, Dx12RaySamples::Kind::Mesh, sizeof(UINT64), &offset) : "allocation_or_layout";
		readback = !failure;
		if (failure) {
			event["sample"] = failure;
			if (!ray_visibility) {
				record_event(list, std::move(event));
				return;
			}
		}
	}
	if (!storage.bottom) {
		if (capture)
			event["sample"] = "allocation_or_layout";
	} else if (!Dx12ShimPin(list, pin.Get())) {
		if (readback)
			samples->ring.FreeNewest();
		if (capture)
			event["sample"] = "lifetime";
	} else {
		storage.bytes = available_bytes - budget;
		mesh_bytes += storage.bytes;
		if (ray_visibility) {
			auto previous = std::ranges::find_if(built, [&](const auto &entry) {
				return entry.skin == skin_write && entry.pin->pose;
			});
			if (previous != built.end()) {
				storage.pose = previous->pin->pose;
			} else {
				// Parallel command lists can record the draw before the native BLAS.
				// Per-draw hit records need the positions consumed by this draw.
				bool needed = ray_materials;
				if (!needed) {
					std::lock_guard lock(pending_lock);
					needed = list->mDevice->mRayHistory.NeedsSnapshot(surface->original, skin_write, dx12_frame, meshes.generation);
				}
				if (needed) {
					const UINT64 before = budget;
					Dx12Ray::VertexStream stream{positions, surface->outputs.front().vertices};
					if (auto captured = stream.Capture(context, list->mOrig, count, budget)) {
						storage.pose = std::make_shared<CapturedPose>();
						storage.pose->positions = std::move(*captured);
						storage.pose->bytes = before - budget;
						mesh_bytes += storage.pose->bytes;
					}
				}
			}
		}
		// A snapshot lets the consumer build only its requested layout. Without
		// one the vertex buffer can be overwritten immediately after this draw.
		if (!capture && !storage.pose) {
			const UINT64 before = budget;
			if (!storage.bottom->Allocate(context, budget))
				return;
			storage.bytes += before - budget;
			mesh_bytes += before - budget;
		}
		if (storage.bottom->Address())
			storage.bottom->Record(list->mOrig, readback ? samples->ring.resource : nullptr, offset);
		if (readback) {
			samples->reads.push_back({Dx12RaySamples::Kind::Mesh, ordinal + 1, 1, sizeof(UINT64), offset, 0});
			event["sample"] = "queued";
			event["allocated"] = storage.bytes;
			event["capacity"] = storage.bottom->Capacity();
			event["indices"] = selection.indices;
			event["draws"] = selection.runs.size();
		}
		surface->replacement = pin->storage;
		if (samples && ray_visibility)
			samples->storage.push_back(pin->storage);
		built.push_back({skin_write, std::move(selection), pin->storage});
	}
	record_event(list, std::move(event));
}

static bool visibility_query(const DxilRayQuery &query)
{
	if (!query.scene || !query.mask || !*query.mask || !query.constant_flags || !query.flags ||
			query.Classify() != DxilRayQuery::Access::Status)
		return false;
	const UINT required = D3D12_RAY_FLAG_FORCE_OPAQUE | D3D12_RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES;
	const UINT flags = *query.constant_flags | *query.flags;
	const UINT faces = D3D12_RAY_FLAG_CULL_BACK_FACING_TRIANGLES | D3D12_RAY_FLAG_CULL_FRONT_FACING_TRIANGLES;
	const UINT optional = faces | D3D12_RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | D3D12_RAY_FLAG_SKIP_CLOSEST_HIT_SHADER;
	return (flags & faces) != faces && (flags & ~optional) == required;
}

bool Dx12RayRecording::VisibilityTable::Matches() const
{
	auto *views = static_cast<Dx12DescriptorHeap*>(heap.Get());
	const auto descriptor = views->ReadSlot(Dx12SlotFromGpuHandle(views, source, slot));
	return descriptor.kind == DX12_VIEW_SRV &&
		descriptor.dimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE && descriptor.offset == expected;
}

bool Dx12RayRecording::VisibilityTable::Resolve(UINT64 address) const
{
	auto *views = static_cast<Dx12DescriptorHeap*>(heap.Get());
	auto *device = views->mDevice->mOrig;
	std::unique_lock snapshot(views->mDevice->mRayDescriptors);
	device->CopyDescriptorsSimple(count, destination, views->MirrorCpuHandle(source), views->mType);
	if (!address || !Matches())
		return false;
	D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
	view.RaytracingAccelerationStructure.Location = address;
	auto target = destination;
	target.ptr += SIZE_T(slot) * views->mIncrement;
	device->CreateShaderResourceView(nullptr, &view, target);
	return true;
}

template<class Issue>
Dx12RayRecording::Visibility Dx12RayRecording::DispatchVisibility(Dx12GraphicsCommandList *list, bool indirect, Issue issue)
{
	using namespace Dx12Ray;
	if (!ray_visibility || predicated || dropped || pipeline || list->mVersion < 4 || list->mDevice->mVersion < 5 ||
			list->mInRenderPass || list->mBundle || (id && first_frame != dx12_frame))
		return {};
	// ExecuteIndirect increments the draw counter even for a compute signature.
	const UINT draws = indirect ? list->mDraws - 1 : list->mDraws;
	const UINT dispatches = indirect ? list->mDispatches : list->mDispatches - 1;
	const bool deferred = built.empty();
	if (late_visibility || built.size() > 1)
		return {};

	auto *pso = Dx12ListPipeline(list);
	auto *shader = pso ? pso->shaders[DX12_STAGE_CS] : nullptr;
	if (!shader || !shader->queries || shader->queries->size() != 1 || Dx12ShimQueueUnordered(list->mQueue))
		return {};
	auto *signature = Dx12ListRootSignature(list, true);
	if (!signature || signature->parameters.size() > DX12_MAX_ROOT_ARGUMENTS)
		return {};
	const auto &query = shader->queries->front();
	const auto &root = list->mState.compute;
	Dx12RegisterLocation location;
	if (!visibility_query(query) || !Dx12LocateRegister(signature, DX12_STAGE_CS, D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
			query.scene->space, query.scene->reg, &location) || !(root.set & (1ull << location.parameter)))
		return {};
	const auto source = root.values[location.parameter];
	auto *views = list->mState.view_heap;
	bool late = false;
	UINT count = 0;
	if (location.table) {
		const auto &ranges = signature->parameters[location.parameter].ranges;
		if (ranges.size() != 1 || ranges[0].offset || !ranges[0].count || ranges[0].count > 256 ||
				location.offset >= ranges[0].count || !views || !views->mRayVersions || !views->mReserve ||
				!Dx12SlotFromGpuHandle(views, source, ranges[0].count - 1) || (source - views->mGpuStart) % views->mIncrement)
			return {};
		count = ranges[0].count;
		late = ranges[0].flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
	}
	for (UINT i = 0; i < signature->parameters.size(); ++i)
		if (signature->parameters[i].type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE &&
				(root.set & ~compute_tables & (1ull << i)))
			return {};

	if (deferred) {
		if (!late || !available(*this) || !std::ranges::all_of(meshes.commands, [](const auto &entry) {
				return std::holds_alternative<Write>(entry.command) || std::holds_alternative<Dx12Ray::Barrier>(entry.command);
			}))
			return {};
		UINT64 expected;
		{
			const auto descriptor = views->ReadSlot(Dx12SlotFromGpuHandle(views, source, location.offset));
			if (descriptor.kind != DX12_VIEW_SRV || descriptor.dimension != D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE ||
					!descriptor.offset)
				return {};
			expected = descriptor.offset;
		}
		ShimGuard guard;
		D3D12_GPU_DESCRIPTOR_HANDLE table;
		VisibilityTable binding{views, source, expected, 0, {}, ordinal + 1, count, location.offset};
		if (!views->AllocReserved(list, count, &binding.destination, &table))
			return {};
		UINT64 offset;
		if (dx12_sample_rays && ray_materials && (!samples || !samples->material_offset) &&
				!reserve_sample(list, Dx12RaySamples::Kind::Material, MaterialProbe::bytes, &offset))
			samples->material_offset = offset;
		late_visibility = std::move(binding);
		list->mOrig->SetComputeRootDescriptorTable(location.parameter, table);
		issue();
		list->mOrig->SetComputeRootDescriptorTable(location.parameter, {source});
		return {Visibility::ResolveScene, expected};
	}

	const auto &mesh = built.front();
	auto inputs = meshes.VisibilityInputs(mesh.skin, draws, dispatches, ordinal);
	if (!inputs || mesh.pin->scene || !available(*this) || (!location.table && source != inputs->top.result.address))
		return {};
	auto resolve = [&](Range range, UINT64 &offset, Dx12ResourceInfo &info) -> ID3D12Resource* {
		ID3D12Resource *buffer;
		if (!Dx12FindBuffer(range.address, &buffer, &offset) || !Dx12GetResourceInfo(buffer, &info) ||
				info.serial != range.resource || info.placed || info.device != list->mDevice)
			return nullptr;
		return buffer;
	};
	UINT64 offset;
	Dx12ResourceInfo info;
	for (auto range : {inputs->original.vertices, inputs->original.indices, inputs->bottom, inputs->top.result})
		if (!resolve(range, offset, info))
			return {};
	auto *buffer = resolve(inputs->top.instances, offset, info);
	if (!buffer || info.heap_type != D3D12_HEAP_TYPE_UPLOAD)
		return {};

	D3D12_RAYTRACING_INSTANCE_DESC expected = {};
	expected.AccelerationStructure = inputs->bottom.address;
	ShimGuard guard;
	if (meshes.generation != config_generation)
		return {};
	const UINT64 remaining = available_mesh_bytes();
	UINT64 budget = remaining;
	auto context = list->mDevice->RayScene();
	std::unique_ptr<BottomLevel> build;
	auto *level = mesh.pin->VisibilityLevel(context, budget, build);
	if (!level)
		return {};
	InstancePatch change{0, expected, *level, InstancePatch::Match::UniqueActiveAddress};
	auto scene = PrivateScene::Prepare(context, {buffer, offset, inputs->top.count}, {&change, 1}, budget, nullptr, std::move(build));
	if (!scene)
		return {};
	D3D12_GPU_DESCRIPTOR_HANDLE table = {};
	if (location.table) {
		VisibilityTable binding{views, source, inputs->top.result.address, scene->Address(), {}, ordinal + 1, count, location.offset};
		if (!views->AllocReserved(list, count, &binding.destination, &table))
			return {};
		if (late)
			late_visibility = std::move(binding);
		else if (!binding.Resolve(scene->Address()))
			return {};
	}
	mesh.pin->bytes += remaining - budget;
	mesh_bytes += remaining - budget;
	scene->Record(list->mOrig);
	Dx12RestoreCompute(list);
	if (location.table)
		list->mOrig->SetComputeRootDescriptorTable(location.parameter, table);
	else
		list->mOrig->SetComputeRootShaderResourceView(location.parameter, scene->Address());
	issue();
	if (location.table)
		list->mOrig->SetComputeRootDescriptorTable(location.parameter, {source});
	else
		list->mOrig->SetComputeRootShaderResourceView(location.parameter, source);
	mesh.pin->scene = std::move(scene);
	return {late ? Visibility::VerifyDescriptor : Visibility::Private, mesh.pin->scene->Address()};
}

// A BLAS index input is shader-readable even when this list never established COPY_SOURCE.
static bool reduce_indices(Dx12GraphicsCommandList *list, const Dx12ResourceInfo &info,
		UINT64 address, UINT count, UINT width)
{
	auto &record = list->mRays;
	const UINT64 bytes = UINT64(count) * width;
	if (!dx12_track_ray_meshes || list->mDevice->mVersion < 5 || record.pipeline ||
			info.heap_type != D3D12_HEAP_TYPE_DEFAULT || (info.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
			address % width || (address & ~15ull) < info.va || address - info.va + bytes > (info.desc.Width & ~3ull) ||
			!Dx12CanRestoreCompute(list))
		return false;
	UINT64 dst;
	if (reserve_sample(list, Dx12RaySamples::Kind::Indices, 2 * sizeof(UINT), &dst))
		return false;
	auto &samples = *record.samples;
	if (!samples.index_bounds) {
		constexpr UINT64 size = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
		if (allocated.fetch_add(size) + size <= (32 << 20))
			samples.index_bounds = Dx12Ray::IndexBounds::Create(list->mDevice->mOrig);
		if (!samples.index_bounds) {
			allocated -= size;
			return false;
		}
	}
	samples.index_bounds->Record(list->mOrig, address, count, width, samples.ring.resource, dst);
	Dx12RestoreCompute(list);
	samples.index_bytes += 2 * sizeof(UINT);
	samples.index_count += count;
	samples.reads.push_back({Dx12RaySamples::Kind::Indices, record.ordinal + 1, 2, sizeof(UINT), dst, address, info.serial});
	return true;
}

static constexpr UINT hit_table_limit = 2 << 20;
static constexpr UINT hit_prefix = 64;
static constexpr UINT table_capacity = hit_table_limit + D3D12_RAYTRACING_MAX_SHADER_RECORD_STRIDE;

static Dx12ReadbackRing *table_page(Dx12RaySamples &samples, ID3D12Device *device, UINT64 bytes, UINT64 &offset)
{
	auto &ring = samples.ring;
	if (ring.size - ring.head >= bytes + 64 * Dx12ReadbackRing::ALIGNMENT && ring.Alloc(bytes, &offset))
		return &ring;
	auto &pages = samples.table_pages;
	if (!pages.empty() && pages.back().Alloc(bytes, &offset))
		return &pages.back();
	constexpr UINT64 alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	const UINT64 size = (bytes + alignment - 1) / alignment * alignment;
	if (allocated.fetch_add(size) + size > (32 << 20)) {
		allocated -= size;
		return nullptr;
	}
	auto &page = pages.emplace_back();
	if (!page.Create(device, size)) {
		allocated -= size;
		pages.pop_back();
		return nullptr;
	}
	samples.table_bytes += size;
	return page.Alloc(bytes, &offset) ? &page : nullptr;
}

static const BYTE *capture_tables(Dx12GraphicsCommandList *list, ID3D12Resource *arguments, UINT64 offset)
{
	auto &record = list->mRays;
	auto &samples = *record.samples;
	if (!dx12_track_ray_meshes || !record.pipeline || list->mDevice->mVersion < 5 ||
			!Dx12CanRestoreCompute(list))
		return nullptr;
	constexpr UINT64 alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	constexpr UINT64 page_size = (table_capacity + alignment - 1) / alignment * alignment;
	auto *device = list->mDevice->mOrig;
	// Reuse the GPU scratch in command order. Each dispatch needs distinct
	// readback storage until the submission fence completes.
	if (!samples.tables) {
		constexpr UINT64 cost = page_size + 2 * alignment;
		UINT64 budget = cost;
		if (allocated.fetch_add(cost) + cost <= (32 << 20))
			samples.tables = Dx12Ray::IndirectTables::Create(device, table_capacity, budget);
		if (!samples.tables) {
			allocated -= cost;
			return nullptr;
		}
		samples.table_bytes += cost - budget;
		allocated -= budget;
	}
	UINT64 dst;
	auto *page = table_page(samples, device, table_capacity, dst);
	if (!page)
		return nullptr;
	samples.tables->Record(list->mOrig, arguments, offset, page->resource, dst);
	Dx12RestoreCompute(list);
	return page->data + dst;
}

static const char *snapshot(Dx12GraphicsCommandList *list, Dx12RaySamples::Kind kind, UINT64 address, UINT count, UINT stride,
		json &source_info, ID3D12Resource *source = nullptr, Dx12RayRecording::CacheDispatch::Constants *constants = nullptr)
{
	auto &record = list->mRays;
	if (record.predicated || list->mInRenderPass || list->mBundle)
		return "scope";
	UINT64 bytes = UINT64(count) * stride;
	if (!address || !bytes || bytes > (2 << 20))
		return "range";
	const bool indices = kind == Dx12RaySamples::Kind::Indices;
	constexpr UINT index_limit = 1 << 20;
	if (indices && count + (record.samples ? record.samples->index_count : 0) > index_limit / sizeof(UINT16))
		return "budget";
	Dx12ResourceInfo info;
	UINT64 offset = 0;
	const bool direct = source != nullptr;
	if ((!direct && !Dx12FindBuffer(address, &source, &offset)) || !Dx12GetResourceInfo(source, &info))
		return "untracked";
	if (direct)
		offset = address - info.va;
	if (!constants || dx12_sample_rays)
		source_info = {{"resource", info.serial}, {"placed", info.placed}, {"heap_type", info.heap_type},
			{"offset", offset}, {"bytes", info.desc.Width}};
	if (info.device != list->mDevice)
		return "device";
	if (address != info.va + offset || offset >= info.desc.Width || bytes > info.desc.Width - offset)
		return "bounds";
	if (!direct && info.placed) {
		// The index shader loads the DWORDs enclosing the first and last index.
		const UINT64 first = indices ? address & ~3ull : address;
		const UINT64 end = indices ? (address + bytes + 3) & ~3ull : address + bytes;
		if (!Dx12UniquePlacement(info, first, end - first))
			return "alias";
	}
	if (constants && !info.placed && info.cpu_accessible && info.heap_type == D3D12_HEAP_TYPE_UPLOAD)
		*constants = {address, info.serial, offset, count};
	if (constants && !dx12_sample_rays)
		return "unsampled";
	D3D12_RESOURCE_BARRIER barrier = {};
	const UINT64 remaining = indices ? index_limit - (record.samples ? record.samples->index_bytes : 0) : 0;
	if (info.heap_type != D3D12_HEAP_TYPE_UPLOAD && info.heap_type != D3D12_HEAP_TYPE_GPU_UPLOAD) {
		auto states = std::span(list->mTransitions).subspan(list->mAfterAliasing);
		auto it = std::find_if(states.rbegin(), states.rend(), [source](auto &s) { return s.resource == source; });
		if (it != states.rend()) {
			if (it->state < 0)
				return "copy_state";
			source_info["state"] = it->state;
		}
		const bool copy = it != states.rend() && (it->state & D3D12_RESOURCE_STATE_COPY_SOURCE);
		const bool readable = it == states.rend() || ((it->state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) &&
			!(it->state & ~D3D12_RESOURCE_STATE_GENERIC_READ));
		if (indices && !direct && (!copy || bytes > remaining) && readable && remaining >= 2 * sizeof(UINT) &&
				reduce_indices(list, info, address, count, stride)) {
			source_info["reduced"] = true;
			return "queued";
		}
		if (!copy) {
			if (indices || it == states.rend())
				return "copy_state";
			const auto reads = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			if (!it->state || (it->state & ~reads) || info.heap_type != D3D12_HEAP_TYPE_DEFAULT)
				return "copy_state";
			auto before = D3D12_RESOURCE_STATES(it->state);
			barrier.Transition = {source, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, before | D3D12_RESOURCE_STATE_COPY_SOURCE};
		}
	}

	if (indices && bytes > remaining)
		return "budget";
	UINT64 dst;
	auto &samples = record.samples;
	Dx12ReadbackRing *page = nullptr;
	if (kind == Dx12RaySamples::Kind::Hits && count > hit_prefix && samples) {
		page = table_page(*samples, list->mDevice->mOrig, bytes, dst);
		if (!page) {
			count = hit_prefix;
			bytes = UINT64(count) * stride;
		}
	}
	if (!page) {
		if (auto failure = reserve_sample(list, kind, bytes, &dst))
			return failure;
		page = &samples->ring;
	}
	if (indices) {
		samples->index_bytes += bytes;
		samples->index_count += count;
	}
	samples->reads.push_back({kind, record.ordinal + 1, count, stride, dst, address, info.serial,
		kind == Dx12RaySamples::Kind::Hits ? page->data + dst : nullptr});
	if (kind == Dx12RaySamples::Kind::Arguments ||
			((kind == Dx12RaySamples::Kind::Raygen || (dx12_track_ray_meshes && kind == Dx12RaySamples::Kind::Hits)) &&
				stride > D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES)) {
		auto *heap = list->mState.view_heap;
		if (heap && heap->mRayVersions && heap->mSlots && heap->mGpuStart && heap->mIncrement &&
				samples->local_heaps.size() < 16)
			samples->local_heaps[record.ordinal + 1].heap = heap;
	}
	if (barrier.Transition.pResource)
		list->mOrig->ResourceBarrier(1, &barrier);
	list->mOrig->CopyBufferRegion(page->resource, dst, source, offset, bytes);
	if (kind == Dx12RaySamples::Kind::Arguments) {
		samples->reads.back().tables = capture_tables(list, source, offset);
		source_info["tables"] = samples->reads.back().tables != nullptr;
	}
	if (barrier.Transition.pResource) {
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->mOrig->ResourceBarrier(1, &barrier);
	}
	return "queued";
}

static UINT sample_indices(Dx12GraphicsCommandList *list, IndexRequest request, ID3D12Resource *source = nullptr)
{
	json info;
	const std::string_view status = snapshot(list, Dx12RaySamples::Kind::Indices, request.address, request.count,
		request.width, info, source);
	if (dx12_sample_rays) {
		if (!source && status == "copy_state") {
			// Only the offline analyzer can relate a later COPY_SOURCE transition to an executed build.
			std::lock_guard lock(index_lock);
			if (pending_indices.size() < 512)
				pending_indices.insert(request);
		}
		record_event(list, {{"type", "indices"}, {"resource", request.resource}, {"address", request.address},
			{"count", request.count}, {"width", request.width}, {"deferred", source != nullptr},
			{"source", std::move(info)}, {"sample", status}});
	}
	if (status != "queued")
		return UINT_MAX;
	const auto &reads = list->mRays.samples->reads;
	return reads.back().resource == request.resource ? UINT(reads.size() - 1) : UINT_MAX;
}

void Dx12RayRecording::IndexRead(Dx12GraphicsCommandList *list, ID3D12Resource *resource)
{
	auto id = Dx12ResourceSerial(resource);
	if (!id)
		return;
	std::vector<IndexRequest> requests;
	{
		std::lock_guard lock(index_lock);
		auto it = pending_indices.lower_bound({id});
		while (it != pending_indices.end() && it->resource == id) {
			requests.push_back(*it);
			it = pending_indices.erase(it);
		}
	}
	for (auto &request : requests)
		if (available(*this))
			sample_indices(list, request, resource);
}

class DeformationPin : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
public:
	Dx12Ray::VertexStream stream;
	UINT64 bytes = 0;
	~DeformationPin() { mesh_bytes -= bytes; }
};

static void capture_deformation(Dx12GraphicsCommandList *list, Dx12RayRecording::CacheDispatch &dispatch)
{
	using Cache = Dx12RayRecording::CacheDispatch;
	const auto &extra = dispatch.views[Cache::Extra];
	const Dx12Ray::BufferSpan span{{extra.resource, dispatch.extra_base + extra.first * 4}, UINT64(extra.elements) * 4};
	auto &writes = list->mRays.written_deltas;
	auto found = writes.find(span);
	if (found == writes.end())
		return;
	auto &write = found->second;
	dispatch.deformation.emplace(write.scope, write.fence);
	if (list->mDevice->mVersion < 5 || extra.elements != UINT64(dispatch.views[Cache::Positions].elements) * 2)
		return;
	ShimGuard guard;
	if (!dx12_shim || dx12_shim->device != list->mDevice->mOrig || write.fence != Dx12ShimPendingFence())
		return;
	auto *buffer = Dx12WrittenDeltas(span, write.scope);
	if (!buffer || !buffer->byte_width || buffer->byte_width % 24)
		return;
	if (!write.stream) {
		auto pin = Microsoft::WRL::Make<DeformationPin>();
		if (!pin || !Dx12ShimTransition(buffer, D3D12_RESOURCE_STATE_COPY_SOURCE))
			return;
		const UINT64 available = available_mesh_bytes();
		UINT64 budget = available;
		Dx12Ray::VertexStream source{buffer->resource, {buffer->resource->GetGPUVirtualAddress(), buffer->byte_width, 24}};
		auto snapshot = source.Capture(list->mDevice->mOrig, Dx12ShimList(), buffer->byte_width / 24, budget);
		if (!snapshot)
			return;
		pin->stream = std::move(*snapshot);
		pin->bytes = available - budget;
		mesh_bytes += pin->bytes;
		// The shim copy can execute even if the game discards this recording.
		Dx12ShimDeferRelease(pin.Get());
		if (!Dx12ShimPin(list, pin.Get()))
			return;
		write.stream = &pin->stream;
	}
	dispatch.deformation->stream = write.stream;
}

static std::optional<Dx12RayRecording::CacheDispatch> cache_dispatch(Dx12GraphicsCommandList *list, const SkinBindings &inputs, UINT groups, json *event,
		std::shared_ptr<const DxilSkinCache> shader,
		Dx12RayRecording::CacheDispatch::Constants constants)
{
	auto &record = list->mRays;
	auto *heap = list->mState.view_heap;
	if (!heap || inputs.partial)
		return {};
	const auto &layout = *shader;
	Dx12RayRecording::CacheDispatch dispatch{heap, record.ordinal + 1, {}, std::move(shader),
		constants, groups};
	using Role = Dx12RayRecording::CacheDispatch::Role;
	using enum Dx12RayRecording::CacheDispatch::Role;
	UINT position_reg = 0;
	for (const auto &buffer : inputs.buffers) {
		const auto &view = buffer.view;
		const UINT reg = buffer.reg, kind = view.kind, format = view.format;
		Role role;
		if (kind == DX12_VIEW_UAV && reg == layout.output && format == DXGI_FORMAT_R32_FLOAT)
			role = Output;
		else if (kind == DX12_VIEW_UAV && layout.vectors && reg == layout.vectors->output && format == DXGI_FORMAT_R16G16B16A16_SNORM)
			role = VectorOutput;
		else if (kind != DX12_VIEW_SRV)
			continue;
		else if (reg == layout.palette && format == DXGI_FORMAT_R32G32B32A32_FLOAT)
			role = Palette;
		else if (reg == layout.blends && format == DXGI_FORMAT_R32_UINT)
			role = Blends;
		else if (layout.extra && reg == layout.extra->reg && format == DXGI_FORMAT_R32_FLOAT)
			role = Extra;
		else if (layout.vectors && reg == layout.vectors->input && format == DXGI_FORMAT_R8G8B8A8_SNORM)
			role = VectorInput;
		else if (format == DXGI_FORMAT_R32_FLOAT && std::ranges::contains(layout.positions, reg)) {
			role = Positions;
			position_reg = reg;
		} else
			continue;
		if (dispatch.views[role].slot)
			return {};
		const UINT64 capacity = buffer.bytes / (role == Palette ? 16 : role == VectorOutput ? 8 : 4);
		if (!view.elements || view.first > capacity || view.elements > capacity - view.first)
			return {};
		dispatch.views[role] = view;
		if (role == Palette)
			dispatch.palette_address = buffer.address + view.first * 16;
		else if (role == Extra)
			dispatch.extra_base = buffer.address;
		else if (role == Output)
			dispatch.output = {view.resource, buffer.address + view.first * 4};
		else if (role == Positions && buffer.hashes) {
			dispatch.source = {view.resource, buffer.address + view.first * 4};
			dispatch.hash_vb = buffer.hashes->first;
			dispatch.hash_vb_srv = buffer.hashes->second;
		}
	}
	const auto &views = dispatch.views;
	if (!views[Palette].slot || !views[Blends].slot || !views[Positions].slot || !views[Output].slot ||
			(layout.extra && !views[Extra].slot) || (layout.vectors && (!views[VectorInput].slot || !views[VectorOutput].slot)) ||
			views[Palette].elements % 3 || views[Output].elements % 3 || views[Output].elements != views[Positions].elements)
		return {};
	if (event) {
		(*event)["skin_cache"] = {{"threads", layout.threads}, {"input_first", layout.input_first},
			{"output_first", layout.output_first}, {"count", layout.count}, {"blend_first", layout.blend_first},
			{"blend_stride", layout.blend_stride}, {"positions", position_reg}, {"blends", layout.blends},
			{"palette", layout.palette}, {"output", layout.output}};
		if (layout.extra) {
			(*event)["skin_cache"]["extra"] = layout.extra->reg;
			(*event)["skin_cache"]["extra_first"] = layout.extra->first;
		}
		if (layout.vectors) {
			(*event)["skin_cache"]["vector_input"] = layout.vectors->input;
			(*event)["skin_cache"]["vector_output"] = layout.vectors->output;
		}
	}
	return dispatch;
}

static std::optional<Dx12RayRecording::CacheDispatch> sample_constants(Dx12GraphicsCommandList *list, SkinBindings &inputs, UINT groups, json *event)
{
	auto *pipeline = Dx12ListPipeline(list);
	auto *shader = pipeline ? pipeline->shaders[DX12_STAGE_CS] : nullptr;
	if (!shader || !shader->reflected || inputs.constants.empty())
		return {};
	UINT64 elements = 0;
	for (const auto &buffer : inputs.buffers) {
		const auto &view = buffer.view;
		if (view.kind == DX12_VIEW_UAV && buffer.reg < 64 && (shader->uav & (1ull << buffer.reg)) &&
				view.format == DXGI_FORMAT_R32_FLOAT) {
			if (elements)
				return {};
			elements = view.elements;
		}
	}
	if (!elements)
		return {};
	for (auto &buffer : inputs.buffers) {
		const auto &view = buffer.view;
		UINT reg = buffer.reg;
		if (view.kind != DX12_VIEW_SRV || reg >= 128 || !(shader->srv[reg / 64] & (1ull << (reg % 64))) ||
				view.format != DXGI_FORMAT_R32_FLOAT || view.elements != elements ||
				view.first > buffer.bytes / sizeof(float) || elements > buffer.bytes / sizeof(float) - view.first)
			continue;
		ID3D12Resource *resource;
		UINT64 offset;
		Dx12BufferHash hash;
		bool own;
		if (Dx12FindBuffer(buffer.address + view.first * sizeof(float), &resource, &offset) &&
				Dx12ResourceSerial(resource) == view.resource &&
				Dx12FindListBufferHash(&list->mBufferWrites, resource, offset, &hash, &own) &&
				hash.bytes == elements * sizeof(float)) {
			buffer.hashes.emplace(Dx12BufferDescHash(&hash, D3D11_BIND_VERTEX_BUFFER),
				Dx12BufferDescHash(&hash, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE));
			if (event) {
				auto &logged = (*event)["views"][buffer.trace_index];
				logged["hash_vb"] = buffer.hashes->first;
				logged["hash_vb_srv"] = buffer.hashes->second;
			}
		}
	}
	for (const auto &[reg, address] : inputs.constants) {
		if (reg >= DX12_CB_SIZES || !(shader->cbv & (1ull << reg)))
			continue;
		UINT bytes = shader->cb_bytes[reg];
		if (!bytes || bytes > 256 || bytes % sizeof(UINT))
			continue;
		json source;
		Dx12RayRecording::CacheDispatch::Constants constants{};
		auto status = snapshot(list, Dx12RaySamples::Kind::Constants, address,
			bytes / sizeof(UINT), sizeof(UINT), source, nullptr, &constants);
		if (event) {
			(*event)["cb_reg"] = reg;
			(*event)["cb_source"] = std::move(source);
			(*event)["cb_sample"] = status;
		}
		if (shader->skin_cache && shader->skin_cache->constants == reg && !list->mRays.predicated)
			return cache_dispatch(list, inputs, groups, event, shader->skin_cache, constants);
		break;
	}
	return {};
}

std::optional<Dx12RayRecording::CacheDispatch> Dx12RayRecording::SkinCacheSource(Dx12GraphicsCommandList *list, UINT groups)
{
	// A trace already sampled this dispatch. Never enqueue a second constants readback.
	if (dx12_sample_rays)
		return {};
	const auto &shader = *Dx12ListPipeline(list)->shaders[DX12_STAGE_CS];
	auto mask = compute_uavs(list, shader);
	if (!mask || *mask == UINT64_MAX)
		return {};
	SkinBindings inputs;
	bindings(nullptr, list, true, true, nullptr, *mask, &inputs);
	auto dispatch = sample_constants(list, inputs, groups, nullptr);
	if (!dispatch)
		return {};
	for (const auto &buffer : inputs.buffers)
		if (buffer.view.kind == DX12_VIEW_UAV && buffer.view.resource == dispatch->output.resource &&
				buffer.reg != shader.skin_cache->output && buffer.reg < 64 && (*mask & (1ull << buffer.reg)))
			return {};
	return dispatch;
}

static bool readable_triangles(Dx12Device *device, std::span<const Dx12Ray::Triangle> triangles,
		const D3D12_RAYTRACING_GEOMETRY_DESC *geometry)
{
	std::map<UINT64, Dx12ResourceInfo> resources;
	auto readable = [&](Dx12Ray::Range range, UINT64 bytes) {
		auto [it, inserted] = resources.try_emplace(range.resource);
		auto &info = it->second;
		if (inserted) {
			ID3D12Resource *buffer;
			UINT64 offset;
			if (!Dx12FindBuffer(range.address, &buffer, &offset) || !Dx12GetResourceInfo(buffer, &info) ||
					info.serial != range.resource || info.device != device || info.va % 16 ||
					(info.desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
					(info.placed && !Dx12UniquePlacement(info, info.va, info.desc.Width)))
				return false;
		}
		// Raw SRV reads include both halves of the boundary DWORDs for R16.
		const UINT64 limit = info.desc.Width & ~3ull;
		return bytes <= limit && range.address - info.va <= limit - bytes;
	};
	for (const auto &[part, slot] : triangles) {
		if (part.stride < 12 || part.stride % 4 || part.vertices.address % 4 || part.indices.address % part.width ||
				!readable(part.vertices, part.PositionBytes(geometry[slot].Triangles.VertexCount)) ||
				!readable(part.indices, part.IndexBytes()))
			return false;
	}
	return true;
}

// A later draw can leave some slots native. When a snapshot is unavailable,
// the game's geometry is only guaranteed to be readable at the native build.
static void capture_parts(Dx12GraphicsCommandList *list, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS &inputs,
		Dx12Ray::Bottom &build)
{
	if (inputs.NumDescs == 1 && (!ray_materials ||
			!(inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE)))
		return;
	UINT64 skins[64];
	if (!inputs.NumDescs || inputs.NumDescs > ARRAYSIZE(skins) || inputs.DescsLayout != D3D12_ELEMENTS_LAYOUT_ARRAY ||
			build.triangle_count != inputs.NumDescs || list->mBundle || list->mInRenderPass ||
			list->mRays.predicated || list->mDevice->mVersion < 5)
		return;
	auto &record = list->mRays;
	const auto triangles = record.meshes.Triangles(build);
	const UINT generation = record.id ? record.meshes.generation : config_generation.load();
	{
		std::unique_lock lock(pending_lock, std::defer_lock);
		for (UINT i = 0; i < inputs.NumDescs; ++i) {
			const auto vertices = triangles[i].geometry.vertices;
			auto local = record.skin_writes.find(vertices);
			if (local != record.skin_writes.end()) {
				skins[i] = local->second;
				continue;
			}
			if (!lock.owns_lock())
				lock.lock();
			skins[i] = list->mDevice->mRayHistory.SkinWrite(vertices, dx12_frame, generation);
			if (!skins[i])
				return;
		}
	}
	ShimGuard guard;
	auto pin = Microsoft::WRL::Make<RayMeshPin>();
	if (!pin)
		return;
	auto &data = *pin->storage;
	data.first_geometry = triangles.front().geometry;
	data.first_vertices = inputs.pGeometryDescs[0].Triangles.VertexCount;
	data.first_flags = inputs.pGeometryDescs[0].Flags;
	data.part_count = inputs.NumDescs;
	const UINT64 remaining = available_mesh_bytes();
	UINT64 budget = remaining;
	if (!Dx12ShimPin(list, pin.Get()))
		return;
	if (data.part_count > 1 && !record.pipeline && Dx12CanRestoreCompute(list) &&
			readable_triangles(list->mDevice, triangles, inputs.pGeometryDescs)) {
		data.original = Dx12Ray::GeometrySnapshot::Capture(list->mDevice->RayScene(), list->mOrig,
			{inputs.pGeometryDescs, inputs.NumDescs}, triangles, budget);
		if (data.original)
			Dx12RestoreCompute(list);
	}
	// A single replacement has no adjacent native geometry to preserve.
	if (data.part_count > 1 && !data.original) {
		const auto context = list->mDevice->RayScene();
		data.native.reserve(data.part_count);
		for (const auto &part : std::span(inputs.pGeometryDescs, inputs.NumDescs)) {
			const auto *previous = data.native.empty() ? nullptr : data.native.back().get();
			auto level = Dx12Ray::BottomLevel::Prepare(context, {&part, 1}, {}, budget, previous);
			if (!level) {
				data.native.clear();
				return;
			}
			data.native.push_back(std::move(level));
		}
	}
	data.bytes = remaining - budget;
	mesh_bytes += data.bytes;
	for (auto &level : data.native)
		level->Record(list->mOrig);
	build.native = pin->storage;
	{
		std::lock_guard lock(pending_lock);
		list->mDevice->mRayHistory.RequestSnapshots({skins, inputs.NumDescs}, build, dx12_frame, generation);
	}
	if (record.samples)
		record.samples->storage.push_back(pin->storage);
}

static void capture_instances(Dx12GraphicsCommandList *list, Dx12Ray::Top &top)
{
	ID3D12Resource *source;
	Dx12ResourceInfo info;
	UINT64 offset;
	const auto address = top.instances.address;
	const UINT64 bytes = UINT64(top.count) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
	if (!top.result.resource || !top.instances.resource || list->mBundle || list->mInRenderPass ||
			list->mRays.predicated || list->mDevice->mVersion < 5 || !Dx12FindBuffer(address, &source, &offset) ||
			!Dx12GetResourceInfo(source, &info) || info.device != list->mDevice || info.serial != top.instances.resource ||
			info.heap_type != D3D12_HEAP_TYPE_UPLOAD || offset > info.desc.Width || bytes > info.desc.Width - offset ||
			(info.placed && !Dx12UniquePlacement(info, address, bytes)))
		return;
	ShimGuard guard;
	auto pin = Microsoft::WRL::Make<RayMeshPin>();
	if (!pin || !Dx12ShimPin(list, pin.Get()))
		return;
	const UINT64 remaining = available_mesh_bytes();
	UINT64 budget = remaining;
	auto &data = *pin->storage;
	data.instances = Dx12Ray::CaptureInstances(list->mDevice->RayScene(), list->mOrig, {source, offset, top.count}, budget);
	if (!data.instances)
		return;
	data.bytes = remaining - budget;
	mesh_bytes += data.bytes;
	top.snapshot = pin->storage;
	if (list->mRays.samples)
		list->mRays.samples->storage.push_back(pin->storage);
}

struct CacheGeometry {
	Dx12Ray::Range output;
	IndexRequest indices;
	UINT slot, vertices, read;
};

static bool matches_draws(const ProjectedDraws &projection, const Dx12Ray::Selection &selection)
{
	return std::ranges::equal(projection.draws, selection.runs, [&](const auto &draw, const auto &run) {
		return draw.instances == 1 && !draw.start_instance && draw.count == run.count &&
			projection.mesh->width == run.width && UINT64(draw.start) * run.width == run.packed->key.offset &&
			draw.base_vertex == run.base;
	});
}

static std::shared_ptr<const SkinSource> upload_skin_source(Dx12Device *proxy, const Dx12Ray::SkinFiles &files, UINT64 budget)
{
	using namespace Dx12Ray;
	if (auto source = files.upload.lock(); source && source->device == proxy)
		return source;
	auto *device = proxy->mOrig;
	UINT64 remaining = budget;
	auto positions = VertexStream::Upload(device, std::as_bytes(std::span(files.positions)), 12, remaining);
	if (!positions)
		return {};
	auto source = std::make_shared<SkinSource>();
	source->device = proxy;
	source->streams.positions = std::move(*positions);
	if (files.vectors) {
		const auto &vectors = *files.vectors;
		source->streams.vectors = VertexStream::Upload(device, std::as_bytes(std::span(vectors.data)), vectors.stride, remaining);
		if (!source->streams.vectors)
			return {};
	}
	source->format = RasterFormat::From(files, UINT(files.positions.size() / 3));
	source->program = SkinProgram::Create(device);
	if (!source->program)
		return {};
	source->bytes = budget - remaining;
	mesh_bytes += source->bytes;
	files.upload = source;
	return source;
}

// Bound the number of snapshots sharing one process-wide barrier so writers can resume between batches.
class DescriptorSnapshotBatch {
	std::unique_lock<Dx12Ray::DescriptorLock> lock;
	UINT remaining = 0;
public:
	void Next(Dx12Device *device)
	{
		auto &descriptors = device->mRayDescriptors;
		if (!remaining || lock.mutex() != &descriptors) {
			lock = {};
			lock = std::unique_lock(descriptors);
			remaining = 32;
		}
		--remaining;
	}
};

class Dx12RasterPin final : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
public:
	std::shared_ptr<const SkinSource> source;
	std::shared_ptr<const SkinAttributes> full_attributes;
	std::unique_ptr<Dx12Ray::SkinRaster> raster;
	std::unique_ptr<Dx12Ray::SkinGuard> guard;
	bool enabled = false;
	const TextureOverride *override_source = nullptr;
	std::optional<UINT64> detection_offset;
	Dx12Ray::RasterSlots slots;
	D3D12_CPU_DESCRIPTOR_HANDLE destination;
	UINT64 table, bytes = 0;
	struct PixelSource {
		UINT offset;
		UINT64 serial;
		UINT generation;
		Dx12Ray::TextureView original;
		bool Matches(Dx12DescriptorHeap *heap, UINT64 base) const
		{
			const auto slot = heap->ReadSlot(Dx12SlotFromGpuHandle(heap, base, offset));
			Dx12ResourceInfo info;
			return slot.kind == DX12_VIEW_SRV && slot.dimension == D3D12_SRV_DIMENSION_TEXTURE2D &&
				texture_view(slot) == original && (slot.resource ? Dx12GetResourceInfo(slot.resource, &info) &&
				info.serial == serial && info.hash_generation == generation : !serial);
		}
	};
	UINT filter_parameter = UINT_MAX;
	std::vector<PixelSource> filter_sources;
	PaletteDeclaration::Texture::FilterValues filters;
	struct Texture : PixelSource {
		ID3D12Resource *replacement;
		D3D12_SHADER_RESOURCE_VIEW_DESC view;
		UINT diagnostic_index = UINT_MAX;
		bool applied = false;
	};
	struct PixelGroup {
		D3D12_CPU_DESCRIPTOR_HANDLE destination{};
		D3D12_GPU_DESCRIPTOR_HANDLE table{};
		std::vector<Texture> textures;
	};
	std::vector<PixelGroup> groups;
	std::vector<UINT> materials;
	struct TextureSelection {
		const PaletteDeclaration::Texture *rule;
		UINT run;
		std::optional<PaletteDeclaration::Texture::Binding> binding;
	};
	std::vector<TextureSelection> selections;
	Dx12Ray::SkinRaster::PixelTable material{};
	Dx12SkinPixelTable callback;
	UINT64 pixel_source = 0;
	UINT pixel_count = 0;

	void PrepareTextures(Dx12GraphicsCommandList *list, const Dx12RootSignatureInfo &signature,
			const Dx12ShaderInfo &ps, bool patched, const PaletteDeclaration &range, UINT start, UINT count, Dx12RasterLog::Draw *draw)
	{
		if (range.filter_slots && !range.registration->filters.empty()) {
			auto *heap = list->mState.view_heap;
			const auto &root = list->mState.graphics;
			for (UINT mask = range.filter_slots; mask; mask &= mask - 1) {
				const UINT slot = std::countr_zero(mask);
				const auto [offset, parameter] = signature.pixel_srvs[slot];
				if (parameter == UINT_MAX || !(root.set & (1ull << parameter)) ||
						(filter_parameter != UINT_MAX && parameter != filter_parameter))
					continue;
				const auto entry = heap->ReadSlot(Dx12SlotFromGpuHandle(heap, root.values[parameter], offset));
				Dx12ResourceInfo info{};
				if (entry.kind != DX12_VIEW_SRV || entry.dimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
						(entry.resource && (!Dx12GetResourceInfo(entry.resource, &info) || info.device != list->mDevice)))
					continue;
				D3D11_TEXTURE2D_DESC desc{};
				if (entry.resource)
					Dx12TextureDesc(&info, DX12_FORMAT_UNREAL, &desc);
				std::optional<float> index;
				for (const auto *filter : std::views::reverse(range.registration->filters)) {
					const auto &ov = *filter->texture_override;
					if (!ov.match_first_index.matches_uint(start) || !ov.match_index_count.matches_uint(count))
						continue;
					index = 0.0f;
					if (entry.resource && filter->matches(&desc)) {
						index = ov.filter_index;
						break;
					}
				}
				if (index) {
					filters.emplace(slot, *index);
					filter_sources.push_back({offset, info.serial, info.hash_generation, texture_view(entry)});
					filter_parameter = parameter;
				}
			}
		}
		if (!range.material_starts.empty()) {
			auto projection = range.Project();
			if (!projection || projection->draws.empty())
				return;
			materials = std::move(projection->materials);
		}
		if (materials.empty()) {
			PrepareGroup(list, signature, ps, patched, range, 0, draw);
			material.replacements.push_back(groups.back().table);
			return;
		}
		for (UINT i = 0; i < materials.size(); ++i) {
			if (!i || materials[i] != materials[i - 1])
				PrepareGroup(list, signature, ps, patched, range, materials[i], draw);
			material.replacements.push_back(groups.back().table);
		}
		for (auto &handle : material.replacements)
			if (!handle.ptr)
				handle = material.original;
	}

	void PrepareGroup(Dx12GraphicsCommandList *list, const Dx12RootSignatureInfo &signature,
			const Dx12ShaderInfo &ps, bool patched, const PaletteDeclaration &range, UINT run, Dx12RasterLog::Draw *draw)
	{
		auto &group = groups.emplace_back();
		auto *heap = list->mState.view_heap;
		const auto &root = list->mState.graphics;
		auto choose = [&](const PaletteDeclaration::Texture &rule) {
			auto binding = rule.Resolve(run, filters);
			if (rule.choices.size() > 1 || !rule.choices.front().guards.empty())
				selections.push_back({&rule, run, binding});
			return binding;
		};
		UINT mask = range.pixel_checks;
		for (UINT slot : range.pixel_bindings | std::views::keys)
			mask |= 1u << slot;
		const UINT textures_read = UINT(patched ? ps.retained_textures[0] : ps.srv[0]);
		if (draw)
			draw->pixel_reads = textures_read;
		for (mask &= textures_read & ~range.unsupported_pixels; mask; mask &= mask - 1) {
			const UINT slot = std::countr_zero(mask);
			const auto [offset, parameter] = signature.pixel_srvs[slot];
			if (ps.srv_dimension[slot] != D3D12_SRV_DIMENSION_TEXTURE2D || parameter == UINT_MAX ||
					!(root.set & (1ull << parameter)) || (pixel_count && parameter != material.parameter) ||
					(filter_parameter != UINT_MAX && parameter != filter_parameter))
				continue;
			const auto &layout = signature.parameters[parameter];
			const UINT64 base = root.values[parameter];
			if (!pixel_count) {
				if (layout.visibility != D3D12_SHADER_VISIBILITY_PIXEL || layout.ranges.size() != 1)
					continue;
				const auto &r = layout.ranges.front();
				if (r.offset || r.count > 256 || !(r.flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE) ||
						!Dx12SlotFromGpuHandle(heap, base, r.count - 1))
					continue;
			}
			const auto original = heap->ReadSlot(Dx12SlotFromGpuHandle(heap, base, offset));
			Dx12ResourceInfo info{};
			if (original.kind != DX12_VIEW_SRV || original.dimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
					(original.resource && (!Dx12GetResourceInfo(original.resource, &info) || info.device != list->mDevice)))
				continue;
			std::optional<PaletteDeclaration::Texture::Binding> binding;
			if (auto it = range.pixel_bindings.find(slot); it != range.pixel_bindings.end())
				binding = choose(it->second);
			const bool inspect = draw && groups.size() == 1;
			const bool check = !binding && (range.pixel_checks & (1u << slot));
			const bool ready = info.has_data_hash && !info.hash_pending;
			const UINT hash = ready && (check || draw) ? Dx12PickTextureHash(&info, &range) : 0u;
			const auto &overrides = range.registration->textures;
			if (check && ready)
				if (auto it = overrides.find(hash); it != overrides.end())
					binding = choose(it->second);
			if (inspect)
				draw->pixel_inputs.push_back({slot, original.format, UINT(info.desc.Width), info.desc.Height, hash,
					!original.resource ? "null" : info.hash_pending ? "pending" : !ready ? "unknown" :
					overrides.contains(hash) ? "matched" : "unmatched"});
			if (!binding || (!binding->resource && !binding->clear))
				continue;
			Texture texture{{offset, info.serial, info.hash_generation, texture_view(original)}};
			if (draw && draw->texture_count++ < 32) {
				texture.diagnostic_index = UINT(draw->textures.size());
				draw->textures.push_back({run, slot, offset,
					hash,
					info.hash_generation, info.serial, binding->resource ? to_utf8(binding->resource->name) : std::string{},
					"unavailable"});
			}
			texture.view.Format = DXGI_FORMAT(original.format);
			auto resource = Dx12SkinTexture(list, parameter, offset, binding->resource, texture.view, callback);
			if (!resource)
				continue;
			texture.replacement = *resource;
			if (group.textures.empty()) {
				material.parameter = parameter;
				pixel_source = base;
				material.original.ptr = callback.shadow ? callback.bound.ptr : base;
				const UINT count = callback.shadow ? callback.shadow->GetDesc().NumDescriptors : layout.ranges.front().count;
				if (!heap->AllocReserved(list, count, &group.destination, &group.table))
					return;
				pixel_count = count;
			}
			group.textures.push_back(texture);
		}
	}
	~Dx12RasterPin() { mesh_bytes -= bytes; }

	void CopyDescriptors(Dx12DescriptorHeap *heap, DescriptorSnapshotBatch &batch)
	{
		auto *device = heap->mDevice->mOrig;
		batch.Next(heap->mDevice);
		if (pixel_count) {
			const auto base = pixel_source;
			const bool filters_valid = std::ranges::all_of(filter_sources, [&](const auto &input) { return input.Matches(heap, base); });
			const auto source = callback.shadow ? callback.shadow->GetCPUDescriptorHandleForHeapStart() : heap->MirrorCpuHandle(base);
			for (auto &group : groups) {
				if (group.textures.empty())
					continue;
				device->CopyDescriptorsSimple(pixel_count, group.destination, source, heap->mType);
				for (auto &texture : group.textures) {
					texture.applied = filters_valid && texture.Matches(heap, base);
					if (texture.applied)
						device->CreateShaderResourceView(texture.replacement, &texture.view,
							{group.destination.ptr + SIZE_T(texture.offset) * heap->mIncrement});
				}
			}
		}
		auto src = heap->MirrorCpuHandle(table);
		auto dst = destination;
		UINT first = 0;
		for (UINT i = 0; i <= slots.count; ++i) {
			if (i != slots.count && i != slots.xyz && i != slots.vectors && i != slots.channels && i != slots.colors)
				continue;
			if (i > first) {
				const SIZE_T offset = SIZE_T(first) * heap->mIncrement;
				device->CopyDescriptorsSimple(i - first, {dst.ptr + offset}, {src.ptr + offset}, heap->mType);
			}
			first = i + 1;
		}
	}
};

bool Dx12RayRecording::DrawRaster(Dx12GraphicsCommandList *list, UINT count, UINT start, PixelPatch patch)
{
	using namespace Dx12Ray;
	if (!track_skin_cache() || dropped || predicated ||
			vertex_fetches.empty() || meshes.commands.empty())
		return false;
	auto &fetch = vertex_fetches.back();
	auto *surface = std::get_if<Surface>(&meshes.commands.back().command);
	if (fetch.ordinal != ordinal || !surface || surface->number != list->mDraws || surface->unsupported)
		return false;
	// Both callers have excluded skips and geometry changes. A read-only override
	// can reach this point even when the disabled mod cannot prepare a private draw.
	fetch.native_geometry = true;
	auto reject = [&](const char *reason) {
		fetch.raster_fallback = reason;
		return false;
	};
	if (!ray_raster || fetch.requests.empty())
		return reject("raster_disabled");
	Profiling::Spike::Scope spike(Profiling::Spike::DX12_RASTER_DRAW);
	if (pipeline)
		return reject("ray_pipeline");
	if (list->mInRenderPass || list->mBundle || list->mDevice->mVersion < 5)
		return reject("command_list");
	if (fetch.table_parameter == UINT_MAX)
		return reject("vertex_table_binding");
	if (fetch.cb_parameter == UINT_MAX || !fetch.resource)
		return reject("vertex_constants_binding");
	if (!fetch.cb_bytes || fetch.cb_bytes > 256)
		return reject("vertex_constants_size");
	if (!Dx12CanRestoreCompute(list))
		return reject("compute_restore");
	const auto &state = list->mState;
	auto *heap = state.view_heap;
	auto *signature = Dx12ListRootSignature(list, false);
	auto *pso = Dx12ListPipeline(list);
	if (!heap || !heap->mMirror || !signature || !pso || !pso->shaders_known || !pso->vb_reads_known ||
			pso->vb_read_slots != 1 || pso->shaders[DX12_STAGE_GS] || pso->shaders[DX12_STAGE_HS] || pso->shaders[DX12_STAGE_DS] ||
			!std::ranges::any_of(pso->input_layout, [](const auto &v) {
				return !v.slot && !v.offset && !v.per_instance && v.format == DXGI_FORMAT_R32G32B32_FLOAT;
			}))
		return reject("vertex_input");
	const auto &parameter = signature->parameters[fetch.table_parameter];
	std::span<const Dx12RootRange> ranges = parameter.ranges;
	auto slots = RasterSlots::Resolve(*fetch.layout, ranges);
	if (!slots || slots->count > 256 || std::ranges::any_of(ranges, [](const auto &range) {
			return !(range.flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE);
		}))
		return reject("vertex_table");
	const auto *ps = patch.pipeline ? patch.shader : pso->shaders[DX12_STAGE_PS];
	const UINT reserved_count = slots->count;
	const UINT available = heap->mCount - UINT((state.graphics.values[fetch.table_parameter] - heap->mGpuStart) / heap->mIncrement);
	std::vector<Dx12RootRange> prefix;
	if (reserved_count > available) {
		const auto *vs = pso->shaders[DX12_STAGE_VS];
		if (!vs || !vs->reflected || vs->unmasked || vs->unbounded_srv)
			return reject("vertex_table_tail");
		// The arena follows the application's heap. Never copy its descriptors
		// into a private table or drop any slot visible to an active shader.
		for (auto range : ranges) {
			const UINT count = range.offset < available ? (std::min)(range.count, available - range.offset) : 0;
			if (count != range.count) {
				if (range.type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || range.space || range.base >= 128 || range.count > 128 - range.base)
					return reject("vertex_table_tail");
				for (UINT reg = range.base + count; reg < range.base + range.count; ++reg) {
					auto reads = vs->srv[reg / 64];
					if (ps && parameter.visibility != D3D12_SHADER_VISIBILITY_VERTEX)
						reads |= ps->srv[reg / 64];
					if (reads & (1ull << (reg % 64)))
						return reject("vertex_table_tail");
				}
			}
			if (count) {
				range.count = count;
				prefix.push_back(range);
			}
		}
		ranges = prefix;
		slots = RasterSlots::Resolve(*fetch.layout, ranges);
		if (!slots)
			return reject("vertex_table_tail");
	}
	if (ps) {
		const auto &layout = *fetch.layout;
		if (!ps->reflected || ps->unmasked || ps->unbounded_srv || ps->has_uav || ps->uav)
			return reject("pixel_shader");
		if (signature->parameters[fetch.cb_parameter].visibility != D3D12_SHADER_VISIBILITY_VERTEX &&
				(layout.pair->cb >= 64 || (ps->cbv & (1ull << layout.pair->cb))))
			return reject("shared_cbv");
		if (signature->parameters[fetch.table_parameter].visibility != D3D12_SHADER_VISIBILITY_VERTEX) {
			auto reads = [ps](UINT reg) { return reg >= 128 || (ps->srv[reg / 64] & (1ull << (reg % 64))); };
			if ((layout.xyz && reads(*layout.xyz)) || reads(layout.pair->reg) || (layout.channels && reads(layout.channels->reg)) ||
					(layout.masked && reads(layout.masked->reg)))
				return reject("shared_srv");
		}
	}
	ID3D12Resource *constants, *indices;
	Dx12ResourceInfo cb, ib;
	UINT64 offset;
	const auto &view = state.index_buffer;
	if (!Dx12FindBuffer(fetch.address, &constants, &offset) || !Dx12GetResourceInfo(constants, &cb) ||
			cb.serial != fetch.resource || cb.placed || cb.heap_type != D3D12_HEAP_TYPE_UPLOAD ||
			!Dx12FindBuffer(view.BufferLocation, &indices, &offset) || !Dx12GetResourceInfo(indices, &ib) ||
			ib.placed || ib.serial != surface->original.indices.resource)
		return reject("buffer_source");
	if (ib.heap_type != D3D12_HEAP_TYPE_UPLOAD && ib.heap_type != D3D12_HEAP_TYPE_GPU_UPLOAD) {
		const auto &states = list->mTransitions;
		auto last = std::find_if(states.rbegin(), states.rend(), [&](auto &s) { return s.resource == indices; });
		if (last == states.rend())
			fetch.inherited_indices = indices;
		else if (!VertexFetch::CanReadIndices(last->state))
			return reject("index_state");
	}
	ShimGuard lock;
	if (meshes.generation != config_generation || !G->fix_enabled || dx12_mods_disabled)
		return reject("configuration");
	Microsoft::WRL::ComPtr<Dx12RasterPin> pin;
	UINT limit;
	bool detects_object;
	{
		CriticalSectionGuard(&G->mCriticalSection);
		const PaletteDeclaration *range = nullptr;
		const TextureOverride *source = nullptr;
		bool registered = false;
		for (const auto &request : fetch.requests) {
			auto it = G->dx12_palette_ranges.find(request.projection.source);
			if (it == G->dx12_palette_ranges.end() || !it->second.registration)
				continue;
			registered = true;
			if (!it->second.registration->enabled->fval)
				continue;
			if (range)
				return reject("ambiguous_registration");
			range = &it->second;
			source = request.projection.source;
		}
		if (!range)
			return reject(registered ? "mod_inactive" : "registration_missing");
		const auto &mesh = range->skip_source ? range->skip_source->mesh : range->mesh;
		if (!mesh || !mesh->files)
			return reject("registered_mesh_missing");
		pin = Microsoft::WRL::Make<Dx12RasterPin>();
		if (!pin)
			return reject("allocation");
		pin->override_source = source;
		if (fetch.diagnostic)
			fetch.diagnostic->source = uintptr_t(source);
		detects_object = range->detects_object;
		limit = UINT(range->runs.size());
		pin->source = upload_skin_source(list->mDevice, *mesh->files, available_mesh_bytes());
		if (pin->source && ps && (!range->pixel_bindings.empty() ||
				(range->pixel_checks && !range->registration->textures.empty())))
			pin->PrepareTextures(list, *signature, *ps, patch.pipeline != nullptr, *range, start, count, fetch.diagnostic.get());
	}
	if (fetch.diagnostic && pin->source) {
		fetch.diagnostic->channels = pin->source->format.channels;
		fetch.diagnostic->channel_stride = pin->source->format.channel_stride;
		fetch.diagnostic->colors = pin->source->format.colors;
	}
	if (!pin->source || !pin->source->streams.vectors)
		return reject("source_streams");
	auto *device = list->mDevice->mOrig;
	if (!pin->source->bounds)
		pin->source->bounds = IndexBounds::Create(device);
	D3D12_GPU_DESCRIPTOR_HANDLE reserved;
	if (!pin->source->bounds || !heap->AllocReserved(list, reserved_count, &pin->destination, &reserved) || !Dx12ShimPin(list, pin.Get()))
		return reject("descriptor_allocation");
	pin->slots = *slots;
	pin->table = state.graphics.values[fetch.table_parameter];
	const UINT slot = UINT((reserved.ptr - heap->mGpuStart) / heap->mIncrement);
	const RasterBindings native{state.vertex_buffers[0], view, {pin->table}, fetch.address};
	const RasterTable table{heap->mOrig, slot, ranges, fetch.table_parameter, fetch.cb_parameter};
	const UINT64 remaining = available_mesh_bytes();
	UINT64 budget = remaining;
	const auto context = list->mDevice->RayScene();
	pin->raster = SkinRaster::Prepare(context, pin->source->streams.positions, {&limit, 1},
		*fetch.layout, pin->source->format, constants, fetch.cb_bytes, table, native, budget,
		fetch.diagnostic ? &fetch.diagnostic->fallback : nullptr);
	if (!pin->raster)
		return reject("raster_layout");
	const SkinWindow window{start, count, 0, 0, fetch.native_vertices, native.positions};
	pin->guard = SkinGuard::Prepare(context, indices, view, {&window, 1}, *pin->raster, budget);
	pin->bytes = remaining - budget;
	mesh_bytes += pin->bytes;
	if (!pin->guard)
		return reject("index_guard");
	const bool detect = ray_registration && detects_object;
	const auto decision = sample_decision(list, Dx12RaySamples::Kind::RasterDecision, ordinal, detect || fetch.diagnostic);
	if (fetch.diagnostic && decision.buffer)
		fetch.diagnostic->decision = decision.offset;
	if (detect && decision.buffer)
		pin->detection_offset = decision.offset;
	pin->guard->Record(list->mOrig, *pin->source->bounds, true, decision);
	// The guard changes the compute pipeline. Both draw alternatives must
	// resume the PSO compatible with the bound graphics root signature.
	Dx12RestoreCompute(list, patch.pipeline);
	if (!pin->raster->Record(list->mOrig, *pin->guard, 0, pin->pixel_count ? &pin->material : nullptr))
		return reject("draw_recording");
	fetch.raster = pin.Get();
	return true;
}

static bool has_skin_draws(const std::shared_ptr<const ProjectedDraws> &selection)
{
	return selection && !selection->draws.empty() && selection->mesh && selection->mesh->files && selection->blend_groups;
}

static std::shared_ptr<const Dx12ProjectedSkin> project_skin(Dx12Device *proxy,
		const Dx12RayRecording::CacheBuild &build, const std::shared_ptr<const Dx12ProjectedSkin> &prior = {})
{
	using namespace Dx12Ray;
	auto *device = proxy->mOrig;
	if (proxy->mVersion < 5 || (!build.readback && !ray_raster))
		return {};
	const SkinFiles *files = nullptr;
	for (const auto &[slot, projection] : build.projections) {
		if (!has_skin_draws(projection.selection))
			continue;
		const auto &mesh = projection.selection->mesh;
		if (files && files != mesh->files.get())
			return {};
		files = mesh->files.get();
	}
	if (!files)
		return {};
	auto cached = prior ? prior : files->projection.lock();
	if (cached && cached->source->device != proxy)
		cached.reset();
	// The native output can rotate while the file selection stays constant.
	const bool same_layout = cached && cached->owner == build.owner && cached->hash == build.hash &&
		std::ranges::equal(build.sections, cached->sections, [](auto section, const auto &prior) {
			section.output = prior.output;
			return section == prior;
		});
	std::map<IndexKey, std::shared_ptr<const IndexBlock>> blocks;
	if (same_layout) {
		if (std::ranges::equal(build.sections, cached->parts, [&](const auto &section, const auto &part) {
				const auto &selected = build.projections.at(section.slot).selection;
				return has_skin_draws(selected) ? matches_draws(*selected, part) : part.runs.empty();
			}))
			return cached;
		for (const auto &part : cached->parts)
			for (const auto &run : part.runs)
				blocks.try_emplace(run.packed->key, run.packed);
	}
	auto skin = std::make_shared<Dx12ProjectedSkin>();
	skin->owner = build.owner;
	skin->hash = build.hash;
	skin->sections = build.sections;
	skin->parts.resize(build.sections.size());
	if (!files->shape_vertices.empty())
		skin->shape_sections.resize(build.sections.size());
	std::vector<SkinSlot> slots;
	for (const auto &section : build.sections) {
		const auto &selected = build.projections.at(section.slot).selection;
		if (!has_skin_draws(selected)) {
			// No private indices. Only an explicit skip can suppress the native draw.
			slots.emplace_back(Hidden{});
			continue;
		}
		const auto &projection = *selected;
		const auto &mesh = projection.mesh;
		const bool first = !skin->files;
		if (first)
			skin->files = mesh->files;
		auto &part = skin->parts[slots.size()];
		part.runs.reserve(projection.draws.size());
		for (const auto &draw : projection.draws) {
			if (draw.instances != 1 || draw.start_instance ||
					UINT64(draw.start) * mesh->width > UINT_MAX)
				return {};
			IndexKey key{mesh->source, config_generation, draw.start * mesh->width, mesh->width,
				draw.count, UINT(files->positions.size() / 3), draw.base_vertex};
			auto &block = blocks[key];
			if (!block) {
				auto packed = create_indices(key, files->indices);
				if (!packed)
					return {};
				block = std::move(*packed);
			}
			if (first && !part.indices)
				skin->vertex = block->Values().front();
			if (!skin->shape_sections.empty() && !skin->shape_sections[slots.size()] &&
					std::ranges::any_of(block->Values(), [&](UINT v) { return bool(files->shape_vertices[v]); }))
				skin->shape_sections[slots.size()] = true;
			if (!part.AddPacked(block))
				return {};
		}
		std::visit([&](const auto &values) {
			SkinSection input{part, std::span(values)};
			if (mesh->map_width) {
				input.full_groups = files->full_groups;
				input.forward = std::span(files->forward).subspan(mesh->map_offset, mesh->map_width);
				input.reverse = std::span(files->reverse).subspan(mesh->map_offset, mesh->map_width);
			}
			slots.emplace_back(input);
		}, files->blends);
	}
	const UINT64 remaining = available_mesh_bytes();
	UINT64 budget = remaining;
	skin->weights = SkinWeights::Create(device, slots, budget, files);
	if (!skin->weights)
		return {};
	skin->bytes = remaining - budget;
	mesh_bytes += skin->bytes;
	skin->source = cached ? cached->source : upload_skin_source(proxy, *files, available_mesh_bytes());
	if (!skin->source)
		return {};
	// Recording only needs the file layout. Upload full attributes only if
	// the submitted weights still address vertices in the original order.
	if (skin->weights->CompactIndices().empty() && (files->channels || files->colors)) {
		if (cached && cached->full_attributes && cached->full_attributes->Complete(*files)) {
			skin->full_attributes = cached->full_attributes;
		} else {
			auto attributes = std::make_shared<SkinAttributes>();
			const UINT64 available = available_mesh_bytes();
			UINT64 space = available;
			auto upload = [&](const SkinFiles::Attribute &attribute) {
				return VertexStream::Upload(device, std::as_bytes(std::span(attribute.data)), attribute.stride, space);
			};
			if (files->channels) {
				if (auto stream = upload(*files->channels))
					attributes->streams.channels = ChannelStream{std::move(*stream), files->channels->format};
			}
			if (files->colors)
				attributes->streams.rgba8 = upload(*files->colors);
			attributes->bytes = available - space;
			mesh_bytes += attributes->bytes;
			skin->full_attributes = std::move(attributes);
			if (!skin->full_attributes->Complete(*files))
				return skin;
		}
	}
	if (!prior)
		files->projection = skin;
	return skin;
}

// Index addresses propose a zero-base draw layout. The GPU index bounds
// and the eventual draws must independently confirm this association.
static void cache_build(Dx12GraphicsCommandList *list, std::vector<CacheGeometry> &geometry)
{
	auto &record = list->mRays;
	using Cache = Dx12RayRecording::CacheDispatch;
	if (geometry.empty() || record.predicated || record.meshes.generation != config_generation)
		return;
	std::ranges::sort(geometry, {}, [](const auto &g) { return g.indices.address; });
	const auto &ib = geometry.front().indices;
	const auto &first = record.cache_dispatches[record.cache_outputs.at(geometry.front().output).front()];
	if (!first.source.resource || first.views[Cache::Positions].elements > UINT_MAX / 4)
		return;
	Dx12RayRecording::CacheBuild build{record.ordinal + 1, G->frame_no};
	build.index_resource = ib.resource;
	ShimGuard guard;
	build.indices = {ib.address, 0, ib.width == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
	std::set<Dx12Ray::Range> outputs;
	UINT end = 0;
	for (const auto &[output, input, slot, vertices, read] : geometry) {
		if (input.resource != ib.resource || input.width != ib.width || input.address != ib.address + build.indices.SizeInBytes ||
				input.count % 3 || input.count > (UINT_MAX - build.indices.SizeInBytes) / ib.width ||
				UINT64(vertices) * 3 != first.views[Cache::Positions].elements)
			return;
		if (outputs.insert(output).second) {
			for (UINT writer : record.cache_outputs.at(output)) {
				const auto &dispatch = record.cache_dispatches[writer];
				if (dispatch.source != first.source || dispatch.hash_vb != first.hash_vb ||
						dispatch.hash_vb_srv != first.hash_vb_srv || dispatch.views[Cache::Positions].elements != vertices * 3)
					return;
				build.writers.push_back(writer);
			}
		}
		const UINT start = build.indices.SizeInBytes / ib.width;
		DrawCallInfo call{DrawCall::DrawIndexedInstanced, 0, input.count, 1, 0, start, 0, nullptr, 0};
		std::optional<IndexedOverride> match;
		for (auto &candidate : indexed_overrides(&call, false)) {
			if (candidate.hash != first.hash_vb && candidate.hash != first.hash_vb_srv)
				continue;
			if (match || !candidate.count)
				return;
			match = std::move(candidate);
		}
		if (!match || match->first < end || (build.owner && (match->owner != build.owner || match->hash != build.hash)))
			return;
		build.owner = match->owner;
		build.hash = match->hash;
		build.sections.push_back({slot, start, input.count, match->first, match->count, output});
		build.index_reads.push_back(read);
		build.projections.emplace(slot, Dx12RayRecording::Projection{match->source});
		end = match->first + match->count;
		build.indices.SizeInBytes += input.count * ib.width;
	}
	if (build.sections.size() > build.writers.size())
		return;
	std::ranges::sort(build.writers);
	const auto begin = record.cache_dispatches[build.writers.front()].ordinal;
	const UINT64 position_bytes = first.views[Cache::Positions].elements * 4;
	for (auto it = record.meshes.commands.rbegin(); it != record.meshes.commands.rend() && it->ordinal >= begin; ++it) {
		if (std::holds_alternative<Dx12Ray::Invalidate>(it->command))
			return;
		auto *write = std::get_if<Dx12Ray::Write>(&it->command);
		if (!write)
			continue;
		if (write->Overlaps({{ib.resource, ib.address}, build.indices.SizeInBytes}) ||
				write->Overlaps({first.source, position_bytes}))
			return;
		auto out = outputs.lower_bound({write->resource, 0});
		for (; out != outputs.end() && out->resource == write->resource; ++out) {
			if (write->Overlaps({*out, position_bytes}) &&
					!std::ranges::binary_search(build.writers, it->ordinal, {}, [&](UINT i) { return record.cache_dispatches[i].ordinal; }))
				return;
		}
	}
	if (!dx12_sample_rays && ray_registration && G->fix_enabled && !dx12_mods_disabled) {
		bool inactive;
		{
			CriticalSectionGuard(&G->mCriticalSection);
			auto it = G->dx12_skin_registrations.find(build.owner);
			inactive = it != G->dx12_skin_registrations.end() && !it->second.enabled->fval && !it->second.detected->fval;
		}
		if (inactive)
			for (size_t i = 0; i < geometry.size(); ++i) {
				build.index_reads[i] = sample_indices(list, geometry[i].indices);
				if (build.index_reads[i] == UINT_MAX)
					break;
			}
	}
	const auto *prior = record.cache_builds.empty() ? nullptr : &record.cache_builds.back();
	if (prior && prior->owner == build.owner && prior->hash == build.hash &&
			prior->writers == build.writers && prior->sections == build.sections) {
		build.readback = prior->readback;
	} else if (dx12_sample_rays) {
		UINT64 offset;
		const UINT bytes = sizeof(UINT64) + 3 * sizeof(float) + 8 * sizeof(INT16);
		if (!reserve_sample(list, Dx12RaySamples::Kind::Mesh, bytes, &offset))
			build.readback = offset;
	}
	record.cache_builds.push_back(std::move(build));
}

void Dx12RayRecording::Build(Dx12GraphicsCommandList *list, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC &desc)
{
	if (!dx12_track_ray_commands && (trace_bytes >= trace_limit || recorded_bytes >= recording_limit))
		return;
	auto &inputs = desc.Inputs;
	auto dst = desc.DestAccelerationStructureData;
	const bool bottom = inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	const bool capture = dx12_sample_rays;
	const bool scene = dx12_track_scene;
	const bool layouts = capture || trace_enabled;
	const auto result_id = scene || layouts ? Dx12BufferSerial(dst) : 0;
	if (layouts)
		TrackGeometry({{result_id, dst}, {}, bottom && !predicated ? inputs.NumDescs : 0});
	if (!scene && (!track_skin_cache() || !bottom || cache_outputs.empty() || inputs.NumDescs <= 1 ||
			inputs.NumDescs > 4096 || !(inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE)))
		return;
	if (!available(*this))
		return;
	json event;
	if (capture)
		event = {{"type", bottom ? "blas" : "tlas"}, {"record_qpc", ray_ticks()}, {"dst", dst}, {"dst_id", result_id},
			{"src", desc.SourceAccelerationStructureData}, {"flags", inputs.Flags},
			{"layout", inputs.DescsLayout}, {"count", inputs.NumDescs}};
	if (inputs.Type == D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL) {
		Dx12Ray::Top top{{result_id, dst}};
		if (capture) {
			event["instances"] = inputs.InstanceDescs;
			event["sample"] = inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY && inputs.NumDescs ?
				snapshot(list, Dx12RaySamples::Kind::Instances, inputs.InstanceDescs, inputs.NumDescs,
					sizeof(D3D12_RAYTRACING_INSTANCE_DESC), event["source"]) : "layout";
			if (event["sample"] == "queued")
				geometry_changes.back().snapshot = ordinal + 1;
		}
		if (ray_visibility && inputs.NumDescs && inputs.NumDescs <= (2u << 20) / sizeof(D3D12_RAYTRACING_INSTANCE_DESC) &&
				inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY &&
				!desc.SourceAccelerationStructureData &&
				!(inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE)) {
			top.instances = {Dx12BufferSerial(inputs.InstanceDescs), inputs.InstanceDescs};
			top.count = inputs.NumDescs;
			capture_instances(list, top);
			if (capture)
				event["instance_snapshot"] = !top.snapshot.expired();
		}
		meshes.commands.push_back({ordinal + 1, top});
	} else {
		Dx12Ray::Bottom build{{result_id, dst}, meshes.triangles.size()};
		build.single_build = inputs.NumDescs == 1 && !desc.SourceAccelerationStructureData &&
			!(inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE);
		std::vector<CacheGeometry> cached;
		for (UINT i = 0; i < inputs.NumDescs && i < 4096; ++i) {
			const auto &geometry = inputs.DescsLayout == D3D12_ELEMENTS_LAYOUT_ARRAY ?
				inputs.pGeometryDescs[i] : *inputs.ppGeometryDescs[i];
			json item;
			if (capture)
				item = {{"flags", geometry.Flags}, {"type", geometry.Type}};
			if (geometry.Type == D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES) {
				const auto &t = geometry.Triangles;
				const auto vertex_id = Dx12BufferSerial(t.VertexBuffer.StartAddress);
				auto index_id = Dx12BufferSerial(t.IndexBuffer);
				if (capture) {
					item["vb"] = t.VertexBuffer.StartAddress;
					item["vb_id"] = vertex_id;
					item["stride"] = t.VertexBuffer.StrideInBytes;
					item["vertices"] = t.VertexCount;
					item["position_format"] = t.VertexFormat;
					item["ib"] = t.IndexBuffer;
					item["ib_id"] = index_id;
					item["format"] = t.IndexFormat;
					item["count"] = t.IndexCount;
					item["transform"] = t.Transform3x4;
				}
				UINT width = Dx12IndexWidth(t.IndexFormat);
				if (inputs.NumDescs > 1 && vertex_id && index_id && width && t.IndexCount && t.VertexCount &&
						t.VertexFormat == DXGI_FORMAT_R32G32B32_FLOAT &&
						(inputs.Flags & D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE)) {
					const IndexRequest request{index_id, t.IndexBuffer, t.IndexCount, width};
					const UINT read = capture && available(*this) ? sample_indices(list, request) : UINT_MAX;
					Dx12Ray::Range output{vertex_id, t.VertexBuffer.StartAddress};
					if (t.VertexBuffer.StrideInBytes == 12 && cache_outputs.contains(output))
						cached.push_back({output, request, i, t.VertexCount, read});
				}
				if (scene && vertex_id && index_id && width && t.IndexCount && t.VertexCount && !t.Transform3x4 &&
						t.VertexBuffer.StrideInBytes && t.VertexBuffer.StrideInBytes <= UINT_MAX &&
						t.VertexFormat == DXGI_FORMAT_R32G32B32_FLOAT)
					meshes.triangles.push_back({{{vertex_id, t.VertexBuffer.StartAddress}, {index_id, t.IndexBuffer},
						UINT(t.VertexBuffer.StrideInBytes), width, t.IndexCount}, i});
			}
			if (capture)
				event["geometry"].push_back(std::move(item));
		}
		if (inputs.NumDescs > 4096)
			event["partial"] = true;
		if (inputs.NumDescs <= 4096)
			cache_build(list, cached);
		if (!scene) {
			if (!cache_builds.empty() && cache_builds.back().ordinal == ordinal + 1) {
				meshes.commands.push_back({ordinal + 1, std::move(build)});
				advance(*this);
			}
			return;
		}
		build.triangle_count = UINT(meshes.triangles.size() - build.first_triangle);
		build.geometry_count = inputs.NumDescs;
		if (ray_visibility && (!desc.SourceAccelerationStructureData || desc.SourceAccelerationStructureData == dst)) {
			capture_parts(list, inputs, build);
			if (capture && !build.native.expired())
				event["native_parts"] = inputs.NumDescs;
		}
		meshes.commands.push_back({ordinal + 1, std::move(build)});
	}
	record_event(list, std::move(event));
}

static const GUID state_key = {0x5bdc14e9, 0x9a64, 0x4526, {0x86,0x27,0x98,0xbd,0xc9,0xc8,0x7b,0xa7}};

struct HitLayout {
	UINT count = 0, indices = 0, attributes = 0, streams = 0;
	bool operator==(const HitLayout &) const = default;

	void Resolve(std::span<const DxilRayLibrary::Read> reads, UINT space, UINT base)
	{
		constexpr UINT raw_load = 139;
		if (reads.empty() || reads[0].opcode != raw_load || reads[0].count != 1 || reads[0].inputs != 1 ||
				reads[0].space != space || reads[0].reg < base || reads[0].reg - base >= count)
			return;
		UINT mask = 0;
		bool dynamic = false;
		for (const auto &read : reads.subspan(1)) {
			if (read.opcode != raw_load)
				continue;
			if (!(read.inputs & 2) || read.space != space || read.reg < base || read.reg - base >= count ||
					read.count > count - (read.reg - base))
				return;
			const auto slots = UINT((UINT64(1) << read.count) - 1) << (read.reg - base);
			mask |= slots;
			if (read.selector && read.count > 1) {
				streams = dynamic ? streams & slots : slots;
				dynamic = true;
			}
		}
		indices = reads[0].reg - base;
		if (!(mask & (1u << indices)))
			attributes = mask;
	}
};

using HitLayouts = std::map<std::array<BYTE, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES>, HitLayout>;

struct RayProgram {
	struct Field {
		bool cbuffer;
		UINT element, offset;
		auto operator<=>(const Field &) const = default;
	};
	struct Raygen {
		std::string name;
		std::optional<RaygenScene> scene;
	};
	UINT64 id = ++next_id;
	std::vector<Raygen> raygens;
	bool independent_of_primitive_index = false;
	mutable std::shared_ptr<Dx12Ray::DispatchProgram> dispatch;
	std::shared_ptr<RaygenScenes> bindings = std::make_shared<RaygenScenes>();
	struct Hit {
		std::string name, closest;
		HitLayout layout;
	};
	std::vector<Hit> hits;
	std::shared_ptr<HitLayouts> layouts = std::make_shared<HitLayouts>();
	bool linear_hits = true, traces = false;
	std::set<Field> fields;
};

static const RayProgram *program_of(ID3D12StateObject *state)
{
	const RayProgram *program = nullptr;
	UINT size = sizeof(program);
	if (state)
		state->GetPrivateData(state_key, &size, &program);
	return program;
}

static std::string identifier(const void *data)
{
	std::string result;
	for (BYTE b : std::span(static_cast<const BYTE*>(data), D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES))
		std::format_to(std::back_inserter(result), "{:02x}", b);
	return result;
}

static std::string export_name(LPCWSTR name)
{
	if (!name || !*name)
		return {};
	int size = int(wcslen(name));
	std::string result(WideCharToMultiByte(CP_UTF8, 0, name, size, nullptr, 0, nullptr, nullptr), '\0');
	WideCharToMultiByte(CP_UTF8, 0, name, size, result.data(), int(result.size()), nullptr, nullptr);
	return result;
}

void Dx12TraceStateObject(Dx12Device *device, const D3D12_STATE_OBJECT_DESC *desc, ID3D12StateObject *parent, void **created)
{
	const bool trace = trace_enabled && trace_bytes < trace_limit;
	if (!ray_materials && !trace)
		return;
	ComPtr<ID3D12StateObject> state;
	if (FAILED(static_cast<IUnknown*>(*created)->QueryInterface(IID_PPV_ARGS(&state))))
		return;
	const GUID lifetime = {0x6fa3fb2d,0x4781,0x462b,{0xa7,0xee,0x1d,0xc5,0x14,0xd1,0x88,0x6c}};
	auto *program = new RayProgram;
	if (!Dx12NotifyDestruction(state.Get(), lifetime, [](void *p) { delete static_cast<RayProgram*>(p); }, program)) {
		delete program;
		return;
	}
	auto *base = program_of(parent);
	program->independent_of_primitive_index = !parent || (base && base->independent_of_primitive_index);
	program->linear_hits = !parent || (base && base->linear_hits);
	if (base) {
		program->traces = base->traces;
		program->raygens = base->raygens;
		program->hits = base->hits;
		program->fields = base->fields;
	}
	json event;
	if (trace)
		event = {{"type", "state"}, {"device", uintptr_t(device)}, {"id", program->id},
			{"parent", base ? base->id : 0}, {"kind", desc->Type}};
	std::map<std::string, const Dx12RootSignatureInfo*> local_roots;
	std::map<std::string, std::vector<DxilRayLibrary::Read>> closest_reads;
	ComPtr<ID3D12StateObjectProperties> props;
	if (desc->Type == D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE)
		state.As(&props);
	for (const auto &sub : std::span(desc->pSubobjects, desc->NumSubobjects)) {
		json item;
		if (trace)
			item = {{"type", sub.Type}};
		std::span<const D3D12_EXPORT_DESC> exports;
		std::vector<RayProgram::Raygen> raygens;
		std::vector<RayProgram::Hit> hits;
		if (sub.Type == D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY) {
			auto &lib = *static_cast<const D3D12_DXIL_LIBRARY_DESC*>(sub.pDesc);
			exports = {lib.pExports, lib.NumExports};
			if (trace)
				item["bytes"] = lib.DXILLibrary.BytecodeLength;
			auto analysis = Dx12ReadRayLibrary(Dx12DxilProgram(lib.DXILLibrary), dx12_track_ray_meshes);
			program->independent_of_primitive_index &= analysis && analysis->independent_of_primitive_index;
			program->linear_hits &= analysis && analysis->standard_hit_indexing;
			if (analysis) {
				for (const auto &[name, reads] : analysis->primitive_reads)
					for (const auto &read : reads)
						if (const auto &s = read.selector)
							program->fields.insert({s->cbuffer, s->element, s->offset});
				if (trace)
					item["trace_calls"] = json::array();
				for (auto &call : analysis->calls) {
					if (call.mask != 0u) {
						program->traces = true;
						program->linear_hits &= call.contribution == 0u && call.multiplier == 1u;
					}
					if (!trace)
						continue;
					json site = {{"function", call.function}};
					if (call.flags)
						site["flags"] = *call.flags;
					if (call.mask)
						site["mask"] = *call.mask;
					if (call.contribution)
						site["contribution"] = *call.contribution;
					if (call.multiplier)
						site["multiplier"] = *call.multiplier;
					if (call.miss)
						site["miss"] = *call.miss;
					item["trace_calls"].push_back(std::move(site));
				}
			}
			ComPtr<ID3D12LibraryReflection> reflection;
			D3D12_LIBRARY_DESC library = {};
			if (Dx12DxcReflect(lib.DXILLibrary.pShaderBytecode, lib.DXILLibrary.BytecodeLength, IID_PPV_ARGS(&reflection))
					&& SUCCEEDED(reflection->GetDesc(&library))) {
				for (UINT i = 0; i < library.FunctionCount; ++i) {
					auto *function = reflection->GetFunctionByIndex(i);
					D3D12_FUNCTION_DESC shader = {};
					if (FAILED(function->GetDesc(&shader)) || !shader.Name)
						continue;
					auto stage = D3D12_SHVER_GET_TYPE(shader.Version);
					json function_info;
					if (trace)
						function_info = {{"name", shader.Name}, {"stage", stage}};
					if (analysis) {
						auto reads = analysis->primitive_reads.find(shader.Name);
						if (reads != analysis->primitive_reads.end()) {
							if (stage == D3D12_SHVER_CLOSEST_HIT_SHADER && !analysis->uses_geometry_index) {
								if (exports.empty())
									closest_reads.emplace(shader.Name, reads->second);
								for (const auto &entry : exports) {
									auto source = export_name(entry.ExportToRename ? entry.ExportToRename : entry.Name);
									if (source == shader.Name || std::string_view(shader.Name).starts_with("\1?" + source + "@@"))
										closest_reads.emplace(export_name(entry.Name), reads->second);
								}
							}
							if (trace) {
								for (const auto &read : reads->second) {
									auto inputs = [](UINT64 mask) {
										std::vector<UINT> result;
										for (; mask; mask &= mask - 1)
											result.push_back(std::countr_zero(mask));
										return result;
									};
									json item = {{"op", read.opcode}, {"space", read.space}, {"reg", read.reg},
										{"count", read.count}, {"inputs", inputs(read.inputs)}};
									if (read.descriptor_inputs)
										item["descriptor_inputs"] = inputs(read.descriptor_inputs);
									if (const auto &s = read.selector)
										item["selector"] = {{"cbuffer", s->cbuffer}, {"space", s->space}, {"reg", s->reg},
											{"element", s->element}, {"offset", s->offset}, {"shift", s->shift}, {"mask", s->mask}};
									function_info["primitive_reads"].push_back(std::move(item));
								}
							}
						}
					}
					std::optional<RaygenScene> scene;
					bool unique = true;
					for (UINT r = 0; r < shader.BoundResources; ++r) {
						D3D12_SHADER_INPUT_BIND_DESC b = {};
						if (FAILED(function->GetResourceBindingDesc(r, &b))) {
							unique = false;
							continue;
						}
						if (b.Type == D3D_SIT_RTACCELERATIONSTRUCTURE) {
							if (scene || b.BindCount != 1)
								unique = false;
							scene = RaygenScene{b.Space, b.BindPoint};
						}
						if (trace)
							function_info["bindings"].push_back({{"type", b.Type}, {"reg", b.BindPoint}, {"space", b.Space}, {"count", b.BindCount}});
					}
					if (stage == D3D12_SHVER_RAY_GENERATION_SHADER)
						raygens.push_back({shader.Name, unique ? scene : std::nullopt});
					if (trace)
						item["functions"].push_back(std::move(function_info));
				}
			}
		} else if (sub.Type == D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION) {
			auto &collection = *static_cast<const D3D12_EXISTING_COLLECTION_DESC*>(sub.pDesc);
			exports = {collection.pExports, collection.NumExports};
			auto *imported = program_of(collection.pExistingCollection);
			if (trace)
				item["collection"] = imported ? imported->id : 0;
			program->independent_of_primitive_index &= imported && imported->independent_of_primitive_index;
			program->linear_hits &= imported && imported->linear_hits;
			if (imported) {
				program->traces |= imported->traces;
				raygens = imported->raygens;
				hits = imported->hits;
				program->fields.insert(imported->fields.begin(), imported->fields.end());
			}
		} else if (sub.Type == D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP) {
			auto &hit = *static_cast<const D3D12_HIT_GROUP_DESC*>(sub.pDesc);
			if (trace) {
				item["hit"] = export_name(hit.HitGroupExport);
				item["closest"] = export_name(hit.ClosestHitShaderImport);
				item["any"] = export_name(hit.AnyHitShaderImport);
				item["intersection"] = export_name(hit.IntersectionShaderImport);
			}
			program->hits.push_back({export_name(hit.HitGroupExport), export_name(hit.ClosestHitShaderImport)});
		} else if (trace && sub.Type == D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE) {
			item["root"] = uintptr_t(static_cast<const D3D12_GLOBAL_ROOT_SIGNATURE*>(sub.pDesc)->pGlobalRootSignature);
		} else if (trace && sub.Type == D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE) {
			auto *root = static_cast<const D3D12_LOCAL_ROOT_SIGNATURE*>(sub.pDesc)->pLocalRootSignature;
			item["root"] = uintptr_t(root);
			if (auto *layout = Dx12FindRootSignature(root)) {
				for (auto &param : layout->parameters) {
					json entry = {{"type", param.type}};
					if (param.type == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE) {
						for (auto &range : param.ranges)
							entry["ranges"].push_back({{"type", range.type}, {"space", range.space},
								{"reg", range.base}, {"count", range.count}, {"offset", range.offset}});
					} else {
						entry["space"] = param.space;
						entry["reg"] = param.reg;
						entry["constants"] = param.constant_count;
					}
					item["parameters"].push_back(std::move(entry));
				}
			}
		} else if (sub.Type == D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION) {
			auto &a = *static_cast<const D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION*>(sub.pDesc);
			if (trace)
				item["target"] = a.pSubobjectToAssociate - desc->pSubobjects;
			for (UINT i = 0; i < a.NumExports; ++i) {
				auto name = export_name(a.pExports[i]);
				if (trace)
					item["names"].push_back(name);
				if (a.pSubobjectToAssociate->Type == D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE) {
					auto *root = static_cast<const D3D12_LOCAL_ROOT_SIGNATURE*>(a.pSubobjectToAssociate->pDesc);
					auto [it, inserted] = local_roots.emplace(name, Dx12FindRootSignature(root->pLocalRootSignature));
					if (!inserted)
						it->second = nullptr;
				}
			}
		} else if (trace && sub.Type == D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG1) {
			item["flags"] = static_cast<const D3D12_RAYTRACING_PIPELINE_CONFIG1*>(sub.pDesc)->Flags;
		}
		if (exports.empty()) {
			program->raygens.insert(program->raygens.end(), raygens.begin(), raygens.end());
			program->hits.insert(program->hits.end(), hits.begin(), hits.end());
		}
		for (const auto &entry : exports) {
			auto name = export_name(entry.Name);
			auto source = export_name(entry.ExportToRename ? entry.ExportToRename : entry.Name);
			// DXC may reflect a decorated function even when the library exports its short name.
			auto prefix = "\1?" + source + "@@";
			for (const auto &fn : raygens)
				if (fn.name == source || fn.name.starts_with(prefix))
					program->raygens.push_back({name, fn.scene});
			if (auto it = std::ranges::find(hits, source, &RayProgram::Hit::name); it != hits.end())
				program->hits.push_back({name, it->closest, it->layout});
			if (trace)
				item["exports"].push_back({{"name", name}, {"from", source}});
		}
		if (trace)
			event["subobjects"].push_back(std::move(item));
	}
	for (auto &[name, scene] : program->raygens) {
		auto it = local_roots.find(name);
		if (!scene || it == local_roots.end())
			continue;
		const auto *layout = it->second;
		if (scene->count || !layout || layout->parameters.empty() ||
				layout->parameters.front().type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ||
				layout->parameters.front().ranges.size() != 1) {
			scene.reset();
			continue;
		}
		const auto &range = layout->parameters.front().ranges.front();
		if (range.type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV || range.offset || range.count > 256 ||
				range.space != scene->space || scene->reg < range.base || scene->reg - range.base >= range.count) {
			scene.reset();
			continue;
		}
		scene->count = range.count;
		scene->offset = scene->reg - range.base;
	}
	for (auto &[name, closest, hit] : program->hits) {
		auto it = local_roots.find(name);
		if (it == local_roots.end())
			continue;
		const auto *layout = it->second;
		if (hit.count || !layout || layout->parameters.empty()) {
			hit = {};
			continue;
		}
		const auto &first = layout->parameters.front();
		if (first.type != D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE || first.ranges.size() != 1)
			continue;
		const auto &range = first.ranges.front();
		if (range.type == D3D12_DESCRIPTOR_RANGE_TYPE_SRV && !range.offset && range.count <= 32) {
			hit.count = range.count;
			if (auto reads = closest_reads.find(closest); reads != closest_reads.end())
				hit.Resolve(reads->second, range.space, range.base);
		}
	}
	if (props) {
		std::set<std::string> seen;
		for (const auto &[name, scene] : program->raygens) {
			auto *data = props->GetShaderIdentifier(utf8_to_wstring(name).c_str());
			if (!data)
				continue;
			auto key = identifier(data);
			if (trace)
				event["raygens"].push_back({{"name", name}, {"identifier", key}});
			if (!seen.insert(key).second)
				program->bindings->erase(key);
			else if (scene && scene->count)
				program->bindings->emplace(key, *scene);
		}
		for (const auto &[name, closest, hit] : program->hits) {
			auto *data = props->GetShaderIdentifier(utf8_to_wstring(name).c_str());
			if (!data)
				continue;
			if (trace)
				event["hit_groups"].push_back({{"name", name}, {"identifier", identifier(data)}});
			HitLayouts::key_type key;
			memcpy(key.data(), data, key.size());
			auto [it, inserted] = program->layouts->emplace(key, hit);
			if (!inserted && it->second != hit)
				it->second = {};
		}
	}
	if (FAILED(state->SetPrivateData(state_key, sizeof(program), &program)))
		return;
	if (trace)
		publish_event(event);
}

static void sample_selectors(Dx12GraphicsCommandList *list, const RayProgram *program)
{
	auto &record = list->mRays;
	if (!dx12_track_ray_meshes || !program || !record.samples)
		return;
	auto hit = record.samples->local_heaps.find(record.ordinal + 1);
	if (hit == record.samples->local_heaps.end())
		return;

	hit->second.raygens = program->bindings;
	if (program->fields.empty() || program->fields.size() > 32)
		return;

	for (const auto &field : program->fields)
		if (!field.cbuffer)
			hit->second.structured_fields.emplace_back(field.element, field.offset);

	// Unused descriptors may outlive their resources. Only command operands
	// already needed by the application can be sources of additional copies.
	std::unordered_set<ID3D12Resource*> live;
	for (auto &write : list->mBufferWrites.writes)
		if (write.upload)
			live.insert(write.upload);
	for (auto &transition : std::span(list->mTransitions).subspan(list->mAfterAliasing))
		if (transition.state > 0 && (transition.state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
			live.insert(transition.resource);
	if (live.empty())
		return;

	std::map<UINT64, ID3D12Resource*> copies;
	auto &uploads = hit->second.uploads;
	auto *heap = list->mState.view_heap;
	const bool has_cbvs = program->fields.rbegin()->cbuffer;
	const bool has_structured = !program->fields.begin()->cbuffer && heap->mBufferStrides;
	{
		for (UINT i = 0; i < heap->mCount && copies.size() < 64; ++i) {
			UINT16 buffer_stride = 0;
			const auto slot = heap->ReadSlot(heap->mSlots + i, &buffer_stride);
			const bool cbv = slot.kind == DX12_VIEW_CBV;
			if (!slot.size || (cbv ? !has_cbvs : !has_structured || slot.kind != DX12_VIEW_SRV ||
					slot.dimension != D3D12_SRV_DIMENSION_BUFFER || slot.format))
				continue;
			auto *resource = slot.resource;
			UINT64 start = 0;
			if (cbv && !Dx12FindBuffer(slot.offset, &resource, &start))
				continue;
			Dx12ResourceInfo info;
			if (!live.contains(resource) || !Dx12GetResourceInfo(resource, &info) || info.placed ||
					!info.va || info.device != list->mDevice)
				continue;
			const UINT stride = cbv ? 16 : buffer_stride;
			if (!cbv) {
				if (!stride || slot.offset >= info.desc.Width / stride)
					continue;
				start = slot.offset * stride;
			}
			const UINT64 size = cbv ? slot.size : UINT64(slot.size) * stride;
			if (start >= info.desc.Width || size > info.desc.Width - start)
				continue;
			for (auto &field : program->fields) {
				if (field.cbuffer != cbv || UINT64(field.offset) + sizeof(UINT) > stride)
					continue;
				const UINT64 offset = UINT64(field.element) * stride + field.offset;
				if (offset + sizeof(UINT) > size)
					continue;
				copies.emplace(info.va + start + offset, resource);
				if (info.heap_type == D3D12_HEAP_TYPE_UPLOAD && info.cpu_accessible && uploads.size() < 64)
					uploads.push_back({i, stride, cbv, info.serial, info.va, info.desc.Width, start, offset});
				if (copies.size() == 64)
					break;
			}
		}
	}
	for (auto [address, resource] : copies) {
		json source;
		snapshot(list, Dx12RaySamples::Kind::Selector, address, 1, sizeof(UINT), source, resource);
	}
}

// The handles in GPU shader records are available only after completion.
void Dx12RayRecording::Trace(Dx12GraphicsCommandList *list, const D3D12_DISPATCH_RAYS_DESC &desc)
{
	if (!available(*this))
		return;
	if (!dx12_sample_rays) {
		advance(*this);
		return;
	}
	auto &rg = desc.RayGenerationShaderRecord;
	auto &hit = desc.HitGroupTable;
	auto *program = program_of(pipeline);
	json event = {{"type", "rays"}, {"state", program ? program->id : 0}, {"size", {desc.Width, desc.Height, desc.Depth}},
		{"raygen", rg.StartAddress}, {"raygen_bytes", rg.SizeInBytes}, {"hit", hit.StartAddress},
		{"hit_bytes", hit.SizeInBytes}, {"hit_stride", hit.StrideInBytes}, {"miss", desc.MissShaderTable.StartAddress},
		{"callable", desc.CallableShaderTable.StartAddress}};
	bindings(&event, list, true, true);
	event["sample"] = rg.SizeInBytes >= D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES ?
		snapshot(list, Dx12RaySamples::Kind::Raygen, rg.StartAddress, 1,
			UINT((std::min)(rg.SizeInBytes, UINT64(D3D12_RAYTRACING_MAX_SHADER_RECORD_STRIDE))), event["source"]) : "range";
	if (hit.StrideInBytes >= D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES && hit.StrideInBytes <= D3D12_RAYTRACING_MAX_SHADER_RECORD_STRIDE) {
		const UINT64 limit = dx12_track_ray_meshes ? hit_table_limit / hit.StrideInBytes : hit_prefix;
		const UINT count = UINT((std::min)(hit.SizeInBytes / hit.StrideInBytes, limit));
		event["hit_sample"] = snapshot(list, Dx12RaySamples::Kind::Hits, hit.StartAddress, count, UINT(hit.StrideInBytes), event["hit_source"]);
		sample_selectors(list, program);
	}
	record_event(list, std::move(event));
}

class SubmittedScenePin;
static constexpr UINT hit_stride = 64;
static constexpr UINT private_contribution = hit_table_limit / hit_stride;

class Dx12RayCall final : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
public:
	std::unique_ptr<Dx12Ray::GuardedDispatch> dispatch;
	std::shared_ptr<const RaygenScenes> scenes;
	bool independent_of_primitive_index;
	static constexpr UINT descriptor_limit = 512, draw_limit = 8192;
	bool draw_tables = false;
	std::shared_ptr<const HitLayouts> layouts;
	D3D12_CPU_DESCRIPTOR_HANDLE hit_destination;
	D3D12_GPU_DESCRIPTOR_HANDLE hit_table;
	bool BindMaterials(const Dx12RaySamples::RayUpload &upload, const SubmittedScenePin &scene) const;
	bool BindGeometry(const Dx12RaySamples::RayUpload &upload, const SubmittedScenePin &scene, UINT &paired) const;
	struct Edit {
		decltype(Dx12RaySamples::RayUpload::prefix) prefix;
		Dx12Ray::LocalBinding binding;
		Edit(const HitLayouts::key_type &id, UINT64 handle, UINT64 replacement) : binding{UINT(id.size()), replacement}
		{
			memcpy(prefix.data(), id.data(), id.size());
			memcpy(prefix.data() + id.size(), &handle, sizeof(handle));
		}
	};
	using Edits = std::vector<std::vector<Edit>>;
	bool BindEdits(const Dx12RaySamples::RayUpload &upload, const Dx12Ray::PrivateScene &scene, const Edits &edits,
		std::span<const UINT> counts = {}) const;
	ComPtr<ID3D12DescriptorHeap> heap;
	D3D12_CPU_DESCRIPTOR_HANDLE destination;
	D3D12_GPU_DESCRIPTOR_HANDLE table;
	UINT ordinal;
	UINT64 address, serial, bytes = 0;
	~Dx12RayCall() { mesh_bytes -= bytes; }

	std::optional<Dx12RayRecording::VisibilityTable> Resolve(const Dx12RayRecording &record, Dx12RaySamples::RayUpload &upload) const;

	static Dx12RayCall *Record(Dx12GraphicsCommandList *list, const RayProgram *program,
			ID3D12Resource *args, UINT64 offset)
	{
		auto &record = list->mRays;
		auto *views = list->mState.view_heap;
		if (!program || program->bindings->empty() || record.late_visibility || record.predicated ||
				list->mBundle || list->mInRenderPass || list->mVersion < 4 || list->mDevice->mVersion < 5 ||
				!views || !views->mMirror || !views->mRayVersions || !views->mReserve ||
				!Dx12CanRestoreCompute(list) || Dx12ShimQueueUnordered(list->mQueue))
			return nullptr;
		auto transitions = std::span(list->mTransitions).subspan(list->mAfterAliasing);
		auto last = std::find_if(transitions.rbegin(), transitions.rend(), [&](auto &s) { return s.resource == args; });
		if (last == transitions.rend() || last->state != D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT)
			return nullptr;
		const UINT64 serial = Dx12ResourceSerial(args);
		if (!serial || !std::ranges::any_of(record.meshes.commands, [=](const auto &entry) {
				auto *write = std::get_if<Dx12Ray::Write>(&entry.command);
				return write && write->resource == serial && write->copy;
			}))
			return nullptr;
		auto pin = Microsoft::WRL::Make<Dx12RayCall>();
		if (!pin)
			return nullptr;
		UINT count = 0;
		for (const auto &[key, scene] : *program->bindings)
			count = (std::max)(count, scene.count);
		ShimGuard guard;
		auto *device = list->mDevice->mOrig;
		if (!program->dispatch)
			program->dispatch = Dx12Ray::DispatchProgram::Create(device);
		const UINT64 remaining = available_mesh_bytes();
		UINT64 budget = remaining;
		if (!views->AllocReserved(list, count, &pin->destination, &pin->table))
			return nullptr;
		pin->draw_tables = std::ranges::any_of(*program->layouts, [](const auto &entry) { return entry.second.attributes; });
		if (!program->independent_of_primitive_index && program->linear_hits && program->traces &&
				std::ranges::any_of(*program->layouts, [](const auto &layout) { return layout.second.count; }) &&
				views->AllocReserved(list, pin->draw_tables ? draw_limit : descriptor_limit,
					&pin->hit_destination, &pin->hit_table)) {
			pin->dispatch = Dx12Ray::GuardedDispatch::PrepareIndirect(list->mDevice->RayScene(), program->dispatch, args, offset, budget,
				hit_table_limit + 64 * hit_stride,
				pin->draw_tables ? 1u << 20 : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
			if (pin->dispatch)
				pin->layouts = program->layouts;
		}
		if (!pin->dispatch)
			pin->dispatch = Dx12Ray::GuardedDispatch::PrepareIndirect(list->mDevice->RayScene(), program->dispatch, args, offset, budget);
		if (!pin->dispatch || !Dx12ShimPin(list, pin.Get()))
			return nullptr;
		pin->heap = views;
		pin->scenes = program->bindings;
		pin->independent_of_primitive_index = program->independent_of_primitive_index;
		pin->ordinal = record.ordinal + 1;
		pin->address = args->GetGPUVirtualAddress() + offset;
		pin->serial = serial;
		pin->bytes = remaining - budget;
		mesh_bytes += pin->bytes;
		pin->dispatch->Record(list->mOrig, [&] { Dx12RestoreCompute(list); },
			sample_decision(list, Dx12RaySamples::Kind::DispatchDecision, pin->ordinal));
		return pin.Get();
	}
};

bool Dx12RayRecording::Indirect(Dx12GraphicsCommandList *list, const Dx12IndirectSignature &sig,
		ID3D12CommandSignature *signature, UINT maximum,
		ID3D12Resource *args, UINT64 offset, ID3D12Resource *count, UINT64 count_offset)
{
	if (!available(*this))
		return false;
	if (!sig.arguments) {
		Unsupported(list, "indirect");
		return false;
	}
	const bool capture = dx12_sample_rays;
	const bool dispatch = sig.action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
	const bool rays = sig.action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
	const bool single = sig.arguments == 1 && maximum == 1 && !count;
	const bool redirect = rays && single && ray_materials && sig.stride == sizeof(D3D12_DISPATCH_RAYS_DESC);
	if (!capture && !redirect && (!dispatch || !maximum)) {
		if (ray_visibility)
			advance(*this);
		return false;
	}
	json event;
	if (capture)
		event = {{"type", "indirect"}, {"action", sig.action}, {"stride", sig.stride}, {"arguments", sig.arguments},
			{"maximum", maximum}, {"args_id", Dx12ResourceSerial(args)}, {"offset", offset},
			{"count_id", Dx12ResourceSerial(count)}, {"count_offset", count_offset}};
	Visibility visibility;
	const auto uavs = rays ? std::nullopt : shaders(event, list, dispatch && sig.arguments == 1);
	auto &writes = dispatch_writes;
	writes.clear();
	const bool complete = (capture || uavs) &&
		bindings(capture ? &event : nullptr, list, rays || dispatch, capture, dispatch ? &writes : nullptr, uavs.value_or(UINT64_MAX));
	if (rays && capture) {
		auto *program = program_of(pipeline);
		event["state"] = program ? program->id : 0;
		event["sample"] = single ?
			snapshot(list, Dx12RaySamples::Kind::Arguments, args->GetGPUVirtualAddress() + offset, 1,
				sizeof(D3D12_DISPATCH_RAYS_DESC), event["source"], args) : "dynamic_arguments";
		if (event["sample"] == "queued" && !samples->reads.back().tables) {
			// The argument buffer may be generated on the GPU. Keep only a
			// matching shader record when the two copies become readable.
			auto states = std::span(list->mTransitions).subspan(list->mAfterAliasing);
			UINT queued = 0;
			for (auto it = states.rbegin(); it != states.rend() && queued < 16; ++it) {
				Dx12ResourceInfo info;
				if (it->state < 0 || !(it->state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) ||
						!Dx12GetResourceInfo(it->resource, &info) || !info.va ||
						info.desc.Width < D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES ||
						info.desc.Width > (2 << 20) ||
						(info.desc.Width > D3D12_RAYTRACING_MAX_SHADER_RECORD_STRIDE &&
							!std::ranges::contains(table_uploads, info.serial)))
					continue;
				if (std::ranges::any_of(samples->reads, [&](auto &read) {
						return read.ordinal == ordinal + 1 && read.address == info.va;
					}))
					continue;
				json source;
				if (std::string_view(snapshot(list, Dx12RaySamples::Kind::Table, info.va, 1,
						UINT(info.desc.Width), source)) == "queued")
					++queued;
			}
			event["table_candidates"] = queued;
		}
		if (event["sample"] == "queued") {
			sample_selectors(list, program);
			UINT64 dst;
			if (ray_materials && !samples->material_offset && samples->local_heaps.contains(ordinal + 1) &&
					!reserve_sample(list, Dx12RaySamples::Kind::Material, Dx12Ray::MaterialProbe::bytes, &dst))
				samples->material_offset = dst;
		}
	} else if (single && dispatch && (capture ? event.contains("inline_candidates") : bool(ray_visibility))) {
		if (capture)
			event["sample"] = snapshot(list, Dx12RaySamples::Kind::Groups, args->GetGPUVirtualAddress() + offset,
				1, sizeof(D3D12_DISPATCH_ARGUMENTS), event["source"], args);
		visibility = DispatchVisibility(list, true, [&] {
			list->mOrig->ExecuteIndirect(signature, maximum, args, offset, count, count_offset);
		});
		record_visibility(event, visibility);
	} else if (dx12_track_ray_meshes && maximum && sig.action == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED &&
			!sig.changes_root && list->mState.pipeline) {
		auto *pso = Dx12ListPipeline(list);
		auto *shader = pso ? pso->shaders[DX12_STAGE_VS] : nullptr;
		if (shader && shader->reflected && shader->vertex_fetch)
			vertex_fetch(capture ? &event["raster_inputs"] : nullptr, list, *shader);
	}
	if (dispatch && maximum) {
		// Apply uncertain writes to later consumers only. This command reads the scene at its own ordinal.
		if (!complete || sig.writes_uav || std::ranges::contains(writes, UINT64(0))) {
			event["unknown_writes"] = true;
			meshes.commands.push_back({ordinal + 1, Dx12Ray::Invalidate{}});
		} else {
			for (auto resource : writes)
				meshes.commands.push_back({ordinal + 1, Dx12Ray::Write{resource, 0}});
		}
	}
	if (redirect && !ray_call)
		ray_call = Dx12RayCall::Record(list, program_of(pipeline), args, offset);
	record_event(list, std::move(event));
	return (rays && ray_call && ray_call->ordinal == ordinal) || visibility.kind != Visibility::Native;
}

struct RaygenBinding {
	RaygenScene layout;
	UINT64 table, address;
};

static std::optional<RaygenBinding> raygen_binding(const Dx12RaySamples &samples, UINT ordinal,
		const std::string &key, const BYTE *data, UINT size)
{
	const auto local = samples.local_heaps.find(ordinal);
	if (size < D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES + sizeof(UINT64) || local == samples.local_heaps.end() ||
			!local->second.raygens || !local->second.owner)
		return {};
	const auto match = local->second.raygens->find(key);
	if (match == local->second.raygens->end())
		return {};
	const auto &layout = match->second;
	const auto &owner = samples.local_heaps.at(local->second.owner);
	const auto *heap = static_cast<Dx12DescriptorHeap*>(owner.heap.Get());
	UINT64 table;
	memcpy(&table, data + D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, sizeof(table));
	const auto offset = table - heap->mGpuStart;
	if (table < heap->mGpuStart || offset % heap->mIncrement || offset / heap->mIncrement + layout.count > heap->mCount)
		return {};
	const auto descriptor = owner.scenes.find(table + UINT64(layout.offset) * heap->mIncrement);
	if (descriptor == owner.scenes.end())
		return {};
	return RaygenBinding{layout, table, descriptor->second};
}

static void raygen_record(json &event, const Dx12RaySamples &samples, UINT ordinal, const BYTE *data, UINT size)
{
	const auto key = identifier(data);
	event["identifier"] = key;
	for (UINT i = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES; i + sizeof(UINT) <= size; i += sizeof(UINT)) {
		UINT word;
		memcpy(&word, data + i, sizeof(word));
		event["local"].push_back(word);
	}
	if (auto binding = raygen_binding(samples, ordinal, key, data, size)) {
		const auto &[layout, table, address] = *binding;
		event["raygen_scene"] = {{"address", address}, {"table", table}, {"count", layout.count},
			{"offset", layout.offset}, {"space", layout.space}, {"reg", layout.reg}};
	}
}

static void hit_records(json &event, const Dx12RaySamples &samples, UINT ordinal, const BYTE *data, UINT count, UINT stride)
{
	constexpr UINT identifier_size = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
	event["hit_bytes"] = UINT64(count) * stride;
	event["hit_stride"] = stride;
	const BYTE *previous = nullptr;
	for (UINT i = 0; i < count; ++i) {
		const auto *record = data + i * stride;
		if (!previous || memcmp(previous, record, identifier_size)) {
			event["hit_runs"].push_back({i, identifier(record)});
			previous = record;
		}
	}
	if (stride <= identifier_size || !dx12_track_ray_meshes || !samples.local_heaps.contains(ordinal))
		return;
	const UINT bytes = stride - identifier_size;
	// The export's local signature distinguishes constants from handles.
	// Pack the arguments once and resolve only referenced records offline.
	std::vector<BYTE> packed(count * bytes);
	for (UINT i = 0; i < count; ++i)
		memcpy(packed.data() + i * bytes, data + i * stride + identifier_size, bytes);
	DWORD size = 4 * ((UINT(packed.size()) + 2) / 3) + 1;
	std::string encoded(size, '\0');
	if (!CryptBinaryToStringA(packed.data(), UINT(packed.size()), CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF,
			encoded.data(), &size)) {
		event["partial_hit_args"] = true;
		return;
	}
	encoded.resize(size);
	event["hit_local"] = {{"stride", bytes}, {"data", std::move(encoded)}};
}

struct Dx12Ray::SkinIndexCheck {
	struct Section {
		UINT read, first, count;
		Dx12RayRecording::Projection projection;
	};
	std::vector<Section> sections;
	std::weak_ptr<Dx12RaySamples> samples;
	std::optional<UINT64> raster_decision;
	UINT64 generation;
	enum class Status { Pending, Verified, Unavailable, Replayed, OutsideWindow };
	mutable Status status = Status::Pending;

	void Complete(const Dx12RaySamples &data, UINT64 completed) const
	{
		if (completed == UINT64_MAX || generation == UINT64_MAX) {
			status = Status::Unavailable;
			return;
		}
		if (raster_decision) {
			const auto *decision = data.ring.data + *raster_decision;
			status = *reinterpret_cast<const UINT64*>(decision) ? Status::OutsideWindow : Status::Verified;
			return;
		}
		for (const auto &section : sections) {
			const UINT read = section.read;
			if (read == UINT_MAX) {
				status = Status::Unavailable;
				return;
			}
			auto [low, high] = data.Bounds(data.reads[read]);
			if (low < section.first || high - section.first >= section.count) {
				status = Status::OutsideWindow;
				return;
			}
		}
		status = Status::Verified;
	}
};

static void finish_diagnostics(Dx12RaySamples &samples, bool completed)
{
	if (!samples.diagnostics)
		return;
	if (completed) {
		for (auto &draw : samples.diagnostics->draws)
			if (draw.prepared && draw.decision)
				draw.native = *reinterpret_cast<const UINT64*>(samples.ring.data + *draw.decision) != 0;
	}
	Dx12RasterLog::Write(std::move(*samples.diagnostics));
	samples.diagnostics.reset();
}

static bool collect(Dx12RaySamples &samples)
{
	UINT64 completed = samples.readback->fence->GetCompletedValue();
	if (completed < samples.generation)
		return false;
	samples.pending = false;
	if (completed == UINT64_MAX)
		samples.owner.reset();
	finish_diagnostics(samples, completed != UINT64_MAX);
	// Present can retire the readback before the next registration attempt.
	for (auto &weak : samples.deferred_checks)
		if (auto check = weak.lock(); check && check->generation == samples.generation)
			check->Complete(samples, completed);
	samples.deferred_checks.clear();
	auto layouts = std::move(samples.layouts);
	if (!trace_enabled || completed == UINT64_MAX || trace_bytes >= trace_limit)
		return true;
	if (!samples.record) {
		UINT draws = 0, native = 0, dispatches = 0, replaced = 0;
		for (const auto &sample : samples.reads) {
			if (sample.kind == Dx12RaySamples::Kind::RasterDecision) {
				++draws;
				native += *reinterpret_cast<const UINT64*>(samples.ring.data + sample.offset) != 0;
			} else if (sample.kind == Dx12RaySamples::Kind::DispatchDecision) {
				++dispatches;
				const auto *counts = reinterpret_cast<const UINT*>(samples.ring.data + sample.offset);
				replaced += !counts[0] && counts[1] == 1;
			}
		}
		if (draws || dispatches) {
			json event = {{"type", "frame_selection"}, {"frame", samples.submitted_frame}, {"order", samples.order},
				{"index", samples.index}, {"draws", draws}, {"native_draws", native},
				{"dispatches", dispatches}, {"private_dispatches", replaced}};
			if (dispatches) {
				event["hit_objects"] = samples.hit_objects;
				event["hit_draws"] = samples.hit_draws;
				event["paired_streams"] = samples.paired_streams;
			}
			if (samples.raster_rejection)
				event["raster_rejection"] = samples.raster_rejection;
			publish_event(event);
		}
		return true;
	}
	if (!samples.material_batches.empty()) {
		auto *results = reinterpret_cast<const Dx12Ray::MaterialProbe::Result*>(samples.ring.data + *samples.material_offset);
		json hits = json::array();
		for (const auto &batch : samples.material_batches) {
			json runs = json::array();
			for (UINT i = 0; i < batch.count; ++i) {
				const auto &result = *results++;
				constexpr std::array states{"instance", "degenerate", "miss", "other_hit", "attribute", "hit"};
				json item = {{"status", result.status < states.size() ? states[result.status] : "invalid"},
					{"primitive", result.primitive}};
				if (result.status == 5) {
					item["texel"] = {result.x, result.y};
					item["words"] = result.value;
				}
				runs.push_back(std::move(item));
			}
			hits.push_back({{"slot", batch.slot}, {"channel", batch.channel}, {"source", batch.source},
				{"integer", batch.integer}, {"runs", std::move(runs)}});
		}
		publish_event({{"type", "sample"}, {"record", samples.record}, {"ordinal", samples.material_ordinal},
			{"order", samples.order}, {"index", samples.index}, {"material_hits", std::move(hits)}});
	}
	for (const auto &read : samples.poses) {
		auto *data = samples.ring.data + read.offset;
		UINT64 size;
		memcpy(&size, data, sizeof(size));
		json event = {{"type", "sample"}, {"record", samples.record}, {"ordinal", read.builds.front()}, {"projected_builds", read.builds},
			{"order", samples.order}, {"index", samples.index}, {"projected_vertex", read.vertex},
			{"projected_xyz", std::span(reinterpret_cast<const float*>(data + sizeof(size)), 3)},
			{"projected_blas_bytes", size}};
		if (read.vectors)
			event["projected_vectors"] = std::span(reinterpret_cast<const INT16*>(data + sizeof(size) + 3 * sizeof(float)), 8);
		publish_event(event);
	}
	for (const auto &sample : samples.reads) {
		if (sample.kind == Dx12RaySamples::Kind::Table || sample.kind == Dx12RaySamples::Kind::Selector)
			continue;
		const auto *data = sample.kind == Dx12RaySamples::Kind::Hits ? sample.tables : samples.ring.data + sample.offset;
		json event = {{"type", "sample"}, {"record", samples.record}, {"ordinal", sample.ordinal},
			{"order", samples.order}, {"index", samples.index}};
		if (sample.kind == Dx12RaySamples::Kind::Instances) {
			auto *rows = reinterpret_cast<const D3D12_RAYTRACING_INSTANCE_DESC*>(data);
			auto layout = layouts.find(sample.ordinal);
			if (layout != layouts.end()) {
				std::vector<UINT> counts(sample.count);
				const auto &builds = layout->second;
				for (UINT i = 0; i < sample.count; ++i) {
					const auto address = rows[i].AccelerationStructure;
					auto build = std::ranges::lower_bound(builds, address, {}, [](auto &entry) { return entry.bottom.address; });
					if (build != builds.end() && build->bottom.address == address)
						counts[i] = build->count;
				}
				event["geometry_counts"] = counts;
			}
			auto scene = std::ranges::find(samples.scenes, sample.ordinal, &Dx12Ray::Scene::ordinal);
			std::map<UINT64, UINT> active;
			if (scene != samples.scenes.end())
				for (auto &candidate : scene->candidates)
					active.emplace(candidate.bottom.address, UINT_MAX);
			for (UINT i = 0; i < sample.count; ++i) {
				const auto &row = rows[i];
				auto found = active.find(row.AccelerationStructure);
				if (row.InstanceMask && found != active.end())
					found->second = found->second == UINT_MAX ? i : sample.count;
				event["rows"].push_back({row.AccelerationStructure, UINT(row.InstanceID), UINT(row.InstanceMask),
					UINT(row.InstanceContributionToHitGroupIndex), UINT(row.Flags), row.Transform});
			}
			if (scene != samples.scenes.end()) {
				for (auto &candidate : scene->candidates) {
					auto &mesh = *candidate.match;
					UINT row = active.at(candidate.bottom.address);
					json match = {{"geometry", candidate.slot}, {"blas", candidate.bottom.address},
						{"build", {candidate.build.order, candidate.build.index, candidate.build.ordinal}},
						{"writer", {mesh.writer.order, mesh.writer.index, mesh.writer.ordinal}},
						{"output", mesh.pose.output}, {"passes", mesh.passes}};
					if (row >= sample.count)
						match["reason"] = row == UINT_MAX ? "missing_row" : "shared_blas";
					else if (!mesh.selected)
						match["reason"] = mesh.conflict ? "unsupported_selection" : "missing_draw";
					else if (mesh.selected->runs.empty())
						match["reason"] = "skipped_draw";
					else {
						match["row"] = row;
						match["indices"] = mesh.selected->indices;
						match["skin_write"] = mesh.pose.skin;
						match["packed"] = std::ranges::all_of(mesh.selected->runs, [](auto &run) { return !!run.packed; });
						for (auto &run : mesh.selected->runs)
							match["runs"].push_back({run.address, run.width, run.count, run.first_primitive, run.base});
					}
					event["mesh_candidates"].push_back(std::move(match));
				}
			}
		} else if (sample.kind == Dx12RaySamples::Kind::RasterDecision) {
			event["raster_selection"] = *reinterpret_cast<const UINT64*>(data) ? "native" : "private";
		} else if (sample.kind == Dx12RaySamples::Kind::DispatchDecision) {
			const auto *counts = reinterpret_cast<const UINT*>(data);
			event["dispatch_selection"] = counts[0] == 1 && !counts[1] ? "native" :
				!counts[0] && counts[1] == 1 ? "private" : "unknown";
		} else if (sample.kind == Dx12RaySamples::Kind::Mesh) {
			event["mesh_bytes"] = *reinterpret_cast<const UINT64*>(data);
		} else if (sample.kind == Dx12RaySamples::Kind::Indices) {
			event["bounds"] = samples.Bounds(sample);
		} else if (sample.kind == Dx12RaySamples::Kind::Constants) {
			event["cb_words"] = std::span(reinterpret_cast<const UINT*>(data), sample.count);
		} else if (sample.kind == Dx12RaySamples::Kind::Groups) {
			D3D12_DISPATCH_ARGUMENTS groups;
			memcpy(&groups, data, sizeof(groups));
			event["groups"] = {groups.ThreadGroupCountX, groups.ThreadGroupCountY, groups.ThreadGroupCountZ};
		} else if (sample.kind == Dx12RaySamples::Kind::Arguments) {
			D3D12_DISPATCH_RAYS_DESC desc;
			memcpy(&desc, data, sizeof(desc));
			event["size"] = {desc.Width, desc.Height, desc.Depth};
			event["raygen"] = desc.RayGenerationShaderRecord.StartAddress;
			event["miss"] = desc.MissShaderTable.StartAddress;
			event["hit"] = desc.HitGroupTable.StartAddress;
			event["hit_stride"] = desc.HitGroupTable.StrideInBytes;
			event["hit_bytes"] = desc.HitGroupTable.SizeInBytes;
			auto &rg = desc.RayGenerationShaderRecord;
			auto &hit = desc.HitGroupTable;
			auto locate = [&](UINT64 address, UINT64 bytes, UINT offset) -> const BYTE * {
				if (sample.tables) {
					if (!desc.Width || !desc.Height || !desc.Depth || bytes > table_capacity - offset)
						return nullptr;
					return sample.tables + offset;
				}
				for (auto &table : samples.reads) {
					if (table.kind != Dx12RaySamples::Kind::Table || table.ordinal != sample.ordinal)
						continue;
					UINT64 delta = address - table.address;
					if (delta < table.stride && bytes <= table.stride - delta)
						return samples.ring.data + table.offset + delta;
				}
				return nullptr;
			};
			const auto limit = D3D12_RAYTRACING_MAX_SHADER_RECORD_STRIDE;
			const auto *raygen = locate(rg.StartAddress, rg.SizeInBytes, 0);
			if (raygen && rg.StartAddress && rg.SizeInBytes >= D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES && rg.SizeInBytes <= limit)
				raygen_record(event, samples, sample.ordinal, raygen, UINT(rg.SizeInBytes));
			auto local = samples.local_heaps.find(sample.ordinal);
			if (local != samples.local_heaps.end() && local->second.submitted) {
				const auto &upload = *local->second.submitted;
				event["ray_upload_match"] = raygen && rg.SizeInBytes >= upload.prefix.size() &&
					!memcmp(&desc, &upload.desc, offsetof(D3D12_DISPATCH_RAYS_DESC, Width)) &&
					!memcmp(raygen, upload.prefix.data(), upload.prefix.size());
			}
			const auto *records = locate(hit.StartAddress, hit.SizeInBytes, limit);
			if (records && hit.StartAddress && hit.SizeInBytes && hit.StrideInBytes >= D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES &&
					hit.StrideInBytes <= limit && !(hit.SizeInBytes % hit.StrideInBytes)) {
				hit_records(event, samples, sample.ordinal, records, UINT(hit.SizeInBytes / hit.StrideInBytes),
					UINT(hit.StrideInBytes));
			}
		} else if (sample.kind == Dx12RaySamples::Kind::Hits) {
			hit_records(event, samples, sample.ordinal, data, sample.count, sample.stride);
		} else {
			raygen_record(event, samples, sample.ordinal, data, sample.stride);
		}
		if (sample.kind == Dx12RaySamples::Kind::Hits || sample.kind == Dx12RaySamples::Kind::Arguments) {
			for (const auto &word : samples.reads)
				if (word.kind == Dx12RaySamples::Kind::Selector && word.ordinal == sample.ordinal)
					event["selector_words"].push_back({word.resource, word.address,
						*reinterpret_cast<const UINT*>(samples.ring.data + word.offset)});
		}
		publish_event(event);
	}
	return true;
}

static constexpr UINT64 submission_limit = 32ull << 20;
static constexpr UINT64 hit_scene_limit = 2 * submission_limit;
static constexpr UINT64 submission_capacity = in_flight_scenes * submission_limit;
static std::atomic<UINT64> submission_budget{submission_capacity};
static std::atomic<UINT64> hit_scene_budget{in_flight_scenes * hit_scene_limit};
static constexpr UINT64 pose_limit = 32ull << 20;
static constexpr UINT64 pose_capacity = in_flight_scenes * pose_limit;
static std::atomic<UINT64> pose_budget{pose_capacity};

struct Dx12SkinBatch::Palette {
	std::shared_ptr<ID3D12Resource> upload;
	std::vector<Dx12Ray::PaletteWindow> windows;
	UINT64 bytes;
	~Palette()
	{
		upload.reset();
		pose_budget += bytes;
	}
};

struct Dx12Ray::RasterPose {
	std::shared_ptr<const Dx12ProjectedSkin> source;
	std::unique_ptr<SkinnedMesh> mesh;
	std::vector<Dx12SkinBatch::Section> sections;
	std::shared_ptr<const Dx12SkinBatch::Palette> palette;
	bool has_deltas;
	bool BaseSkin(UINT section) const { return !has_deltas && sections[section].requires_deltas; }
	UINT64 bytes = 0;
	~RasterPose()
	{
		mesh.reset();
		pose_budget += bytes;
	}
};

static std::map<Dx12Device*, Dx12Ray::RasterHistory> raster_history;

void Dx12RayRecording::SelectSkins(Dx12Device *device, std::span<Dx12RayRecording*> records)
{
	ShimGuard guard;
	std::unordered_map<const TextureOverride*, std::shared_ptr<const ProjectedDraws>> selected;
	{
		CriticalSectionGuard(&G->mCriticalSection);
		const auto enabled = command_list_globals.find(L"$\\wwmiv1\\enable_mods");
		const bool allow_raster = ray_raster && G->fix_enabled && !dx12_mods_disabled && dx12_shim && dx12_shim->device == device->mOrig &&
			G->gConfigInitialized && enabled != command_list_globals.end() && enabled->second.fval;
		auto resolve = [&](Projection &projection) {
			auto [slot, first] = selected.try_emplace(projection.source);
			if (first) {
				auto it = G->dx12_palette_ranges.find(projection.source);
				if (it != G->dx12_palette_ranges.end())
					if (auto value = it->second.Project())
						slot->second = std::make_shared<ProjectedDraws>(std::move(*value));
			}
			projection.selection = slot->second;
		};
		for (auto *record : records) {
			// A configuration reload invalidates the override keys of closed lists.
			if (!record->Complete() || record->meshes.generation != config_generation || !dx12_track_ray_meshes)
				continue;
			for (auto &build : record->cache_builds)
				for (auto &[slot, projection] : build.projections)
					resolve(projection);
			for (auto &fetch : record->vertex_fetches) {
				if (fetch.raster)
					fetch.raster->enabled = allow_raster && std::ranges::all_of(fetch.raster->selections,
						[&](const auto &selection) { return selection.rule->Resolve(selection.run, fetch.raster->filters) == selection.binding; });
				if (fetch.diagnostic && fetch.raster && !fetch.raster->enabled)
					fetch.diagnostic->binding.reason = allow_raster ? "texture_selection" : "raster_disabled";
				for (auto &request : fetch.requests)
					resolve(request.projection);
			}
		}
	}
	for (auto *record : records) {
		if (!record->Complete() || record->meshes.generation != config_generation || !dx12_track_ray_meshes)
			continue;
		for (auto &dispatch : record->cache_dispatches)
			if (auto &input = dispatch.deformation; input && input->stream &&
					(!dx12_shim || dx12_shim->device != device->mOrig || dx12_mods_disabled ||
					input->fence >= Dx12ShimPendingFence() || Dx12ShimSubmissionDiscarded(input->fence)))
				input->stream = nullptr;
		for (auto &build : record->cache_builds)
			build.skin = project_skin(device, build);
	}
}

// Replays write the same readback ranges. Exclude the CPU reader before
// handing a replay to the driver, even when tracing has since been disabled.
void Dx12RayRecording::PrepareReplay()
{
	// A volatile table can redirect even an unrelated dispatch to a cached position buffer after Close.
	writes_changed = std::ranges::any_of(volatile_uavs, [](const VolatileUav &target) {
		auto *heap = static_cast<Dx12DescriptorHeap*>(target.heap.Get());
		if (heap->mRayVersions[target.slot - heap->mSlots].load(std::memory_order_acquire) == target.version)
			return false;
		const auto slot = heap->ReadSlot(target.slot);
		Dx12ResourceInfo info;
		const bool buffer = slot.kind == DX12_VIEW_UAV && slot.resource &&
			(!slot.dimension || slot.dimension == D3D12_UAV_DIMENSION_BUFFER) && Dx12GetResourceInfo(slot.resource, &info) && info.va;
		return target.resource != (buffer ? info.serial : 0);
	});
	if (ray_call)
		ray_call->dispatch->Reset();
	position_writes.clear();
	if (submissions) {
		for (auto &fetch : vertex_fetches) {
			if (fetch.diagnostic)
				fetch.diagnostic->binding = {};
			auto *pin = fetch.raster;
			if (!pin)
				continue;
			fetch.indices_readable = true;
			pin->enabled = false;
			pin->raster->BindPose(pin->source->device->mOrig, nullptr, nullptr);
			pin->full_attributes.reset();
		}
	}
	{
		DescriptorSnapshotBatch batch;
		for (auto &fetch : vertex_fetches)
			if (fetch.raster)
				fetch.raster->CopyDescriptors(static_cast<Dx12DescriptorHeap*>(fetch.heap.Get()), batch);
	}
	for (auto &build : cache_builds) {
		build.windows.clear();
		build.pose.reset();
		build.failure = nullptr;
		build.pose_budget = 0;
	}
	if (!texture_copies.empty()) {
		ShimGuard guard;
		// The shim write does not replay with the game's closed list.
		for (auto &[id, copy] : texture_copies)
			if (copy && (submissions || !dx12_shim || dx12_mods_disabled || first_frame != dx12_frame ||
					copy->fence >= Dx12ShimPendingFence() || Dx12ShimSubmissionDiscarded(copy->fence)))
				copy.reset();
	}
	if (submissions) {
		for (auto &dispatch : cache_dispatches)
			if (dispatch.deformation)
				dispatch.deformation->stream = nullptr;
	}
	++submissions;
	// Repeated submissions can exhaust the private pool between presents.
	// Reclaim completed work before taking either the sample or queue lock.
	if (!cache_builds.empty() || ((late_visibility || ray_call || (samples && samples->material_offset)) && submission_budget.load() < submission_capacity)) {
		ShimGuard guard;
		Dx12ShimReclaimRetired();
	}
	if (samples) {
		std::lock_guard lock(pending_lock);
		samples->deferred_checks.clear();
		if (samples->pending) {
			if (collect(*samples))
				std::erase(pending, samples);
			else
				// Overlapping replays can signal out of order on different queues.
				samples->owner.reset();
		}
		finish_diagnostics(*samples, false);
		samples->raster_rejection = nullptr;
		samples->hit_objects = samples->hit_draws = samples->paired_streams = 0;
		samples->poses.clear();
		samples->material_batches.clear();
		if (samples->generation != UINT64_MAX)
			++samples->generation;
	}
}

class SubmittedCommands : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
	std::weak_ptr<Dx12Ray::ScenePool> owner;
public:
	Dx12Ray::ScenePool::Commands recording;
	UINT64 bytes = 0;
	bool Begin(const Dx12Ray::SceneDevice &context, D3D12_COMMAND_LIST_TYPE type)
	{
		{
			std::lock_guard guard(context.pool->lock);
			auto &cache = type == D3D12_COMMAND_LIST_TYPE_DIRECT ? context.pool->direct : context.pool->compute;
			if (cache.available)
				recording = std::move(cache.entries[--cache.available]);
		}
		if (recording.list)
			return SUCCEEDED(recording.allocator->Reset()) && SUCCEEDED(recording.list->Reset(recording.allocator.Get(), nullptr));
		return SUCCEEDED(context.device->CreateCommandAllocator(type, IID_PPV_ARGS(&recording.allocator))) &&
			SUCCEEDED(context.device->CreateCommandList(0, type, recording.allocator.Get(), nullptr, IID_PPV_ARGS(&recording.list)));
	}
	bool Close(const Dx12Ray::SceneDevice &context)
	{
		if (FAILED(recording.list->Close()))
			return false;
		owner = context.pool;
		return true;
	}
	bool Reserve(UINT64 required)
	{
		if (!reserve_bytes(submission_budget, required))
			return false;
		bytes += required;
		return true;
	}
	virtual ~SubmittedCommands()
	{
		if (auto pool = owner.lock()) {
			auto &cache = recording.list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT ? pool->direct : pool->compute;
			std::lock_guard guard(pool->lock);
			if (cache.available < cache.entries.size())
				cache.entries[cache.available++] = std::move(recording);
		}
		if (bytes)
			submission_budget += bytes;
	}
};

class SubmittedSkinPin final : public SubmittedCommands {
public:
	std::vector<std::shared_ptr<const Dx12Ray::RasterPose>> poses;
	std::vector<std::unique_ptr<Dx12Ray::BottomLevel>> measurements;
};

class SubmittedScenePin final : public SubmittedCommands {
public:
	Dx12Ray::SubmittedScene inputs;
	std::vector<std::unique_ptr<Dx12Ray::BottomLevel>> visibility_levels, draw_levels;
	std::unique_ptr<Dx12Ray::PrivateScene> scene, hit_scene, material_scene, draw_scene;
	Dx12Ray::InstanceInput Instances() const
	{
		return {inputs.snapshot->instances.get(), 0, inputs.top.count, inputs.snapshot->instances, inputs.hidden_bottoms};
	}
	const Dx12Ray::PrivateScene &Visibility() const
	{
		return scene ? *scene : *draw_scene;
	}
	bool MasksComplete() const
	{
		for (auto *target : {scene.get(), hit_scene.get(), material_scene.get(), draw_scene.get()})
			if (target && target->HiddenCount() != inputs.hidden_bottoms.size())
				return false;
		return true;
	}
	ComPtr<ID3D12GraphicsCommandList4> draw_commands, mask_commands;
	std::multimap<UINT64, std::pair<UINT, const Dx12Ray::MaterialTexture*>> textures;
	std::unique_ptr<Dx12Ray::MaterialProbe> probe;
	UINT64 hit_bytes = 0;
	UINT64 HitSpace() const
	{
		return (std::min)(hit_scene_budget.load(), hit_scene_limit - hit_bytes);
	}
	const Dx12Ray::PrivateScene *PrepareMasks(const Dx12Ray::SceneDevice &context, ID3D12CommandList *&commands)
	{
		std::lock_guard lock(pending_lock);
		const UINT64 capacity = HitSpace();
		UINT64 space = capacity;
		auto masks = Dx12Ray::PrivateScene::Prepare(context, Instances(), {}, space);
		if (!masks)
			return nullptr;
		ComPtr<ID3D12GraphicsCommandList4> list;
		if (FAILED(context.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, recording.allocator.Get(),
				nullptr, IID_PPV_ARGS(&list))))
			return nullptr;
		masks->Record(list.Get());
		if (FAILED(list->Close()) || !reserve_bytes(hit_scene_budget, capacity - space))
			return nullptr;
		hit_bytes += capacity - space;
		hit_scene = std::move(masks);
		mask_commands = std::move(list);
		commands = mask_commands.Get();
		return hit_scene.get();
	}
	~SubmittedScenePin()
	{
		draw_scene.reset();
		material_scene.reset();
		hit_scene.reset();
		scene.reset();
		if (hit_bytes)
			hit_scene_budget += hit_bytes;
	}
};

static std::unique_ptr<Dx12Ray::BottomLevel> combine_parts(const Dx12Ray::SceneDevice &device, const Dx12Ray::SubmittedBottom &inputs,
		UINT64 &budget, const Dx12Ray::PrivateScene *predecessor,
		Dx12Ray::CapturedMesh::Layout layout = Dx12Ray::CapturedMesh::Layout::Packed,
		const Dx12Ray::BottomUpdate *previous = nullptr)
{
	const bool per_draw = layout != Dx12Ray::CapturedMesh::Layout::Packed;
	if (!inputs.native || (!per_draw && inputs.native->part_count < 2))
		return {};
	// Resolve omits explicitly hidden slots. Native slots can be reused only
	// from the exact build's saved geometry, never from live scratch addresses.
	std::vector<Dx12Ray::Replacement> slots;
	slots.reserve(inputs.native->part_count);
	auto part = inputs.parts.begin();
	std::span<const D3D12_RAYTRACING_GEOMETRY_DESC> original;
	for (UINT slot = 0; slot < inputs.native->part_count; ++slot) {
		const auto flags = inputs.native->original ? inputs.native->original->Geometry()[slot].Flags :
			slot ? inputs.native->native[slot]->Flags(0) : inputs.native->first_flags;
		if (part == inputs.parts.end() || part->slot != slot) {
			slots.push_back({slot, Dx12Ray::Hidden{}, flags});
			continue;
		}
		const auto &visible = *part++;
		const auto &replacement = visible.replacement;
		if (!replacement || (predecessor && (!per_draw || slot))) {
			if (!inputs.native->original)
				return {};
			original = inputs.native->original->Geometry();
		} else if (replacement->pose) {
			slots.push_back({slot, Dx12Ray::CapturedMesh{*replacement->bottom, replacement->pose->positions, layout}, flags, visible.materials});
		} else {
			return {};
		}
	}
	return Dx12Ray::BottomLevel::Prepare(device, original, slots, budget, predecessor, previous);
}

// Retain one submitted batch, without its tables, poses or predecessor
// chain. The queue lock and the build UAV barrier order subsequent reads.
static struct {
	ComPtr<ID3D12CommandQueue> queue;
	UINT frame, generation;
	std::map<Dx12Ray::Range, std::shared_ptr<const Dx12Ray::BottomUpdate>> levels;
} draw_history;

static void prepare_hit_geometry(const Dx12Ray::SceneDevice &context, SubmittedScenePin &pin, bool cached,
		ID3D12CommandQueue *queue)
{
	using namespace Dx12Ray;
	const auto &inputs = pin.inputs;
	const auto capacity = pin.HitSpace();
	UINT64 space = capacity;
	std::vector<std::unique_ptr<BottomLevel>> levels;
	std::vector<InstancePatch> patches;
	UINT contribution = private_contribution;
	for (const auto &object : inputs.objects) {
		if (!object.native || object.parts.empty())
			return;
		const auto &part = object.parts.front();
		if (part.slot || !part.replacement || !part.materials || part.materials->coordinates.Channels().empty())
			return;
		const auto &original = object.native->first_geometry;
		if (!part.replacement->pose || part.replacement->pose->positions.view.StrideInBytes != original.stride)
			return;
		const auto &channel = part.materials->coordinates.Channels().begin()->second;
		for (const auto &[index, uv] : part.materials->coordinates.Channels())
			if (uv.resource != channel.resource || uv.address != channel.address || uv.stride != channel.stride)
				return;
		const auto layout = original.width == 2 ?
			CapturedMesh::Layout::PerDraw16 : CapturedMesh::Layout::PerDraw32;
		const BottomUpdate *previous = nullptr;
		if (draw_history.queue.Get() == queue && draw_history.generation == config_generation &&
				UINT(dx12_frame) - draw_history.frame <= 1) {
			auto found = draw_history.levels.find(object.bottom);
			if (found != draw_history.levels.end())
				previous = found->second.get();
		}
		auto combined = combine_parts(context, object, space, pin.scene.get(), layout, previous);
		if (!combined || combined->GeometryCount() > private_contribution + 64 - contribution)
			return;
		D3D12_RAYTRACING_INSTANCE_DESC expected = {};
		expected.AccelerationStructure = object.bottom.address;
		patches.push_back({0, expected, *combined, InstancePatch::Match::LiveContribution, contribution});
		contribution += combined->GeometryCount();
		levels.push_back(std::move(combined));
	}
	auto draw = PrivateScene::Prepare(context, pin.Instances(), patches, space);
	if (!draw)
		return;
	// A prior inline query may already have submitted the cached scene.
	// Record the extra build separately without resetting the shared allocator.
	ComPtr<ID3D12GraphicsCommandList4> commands = pin.recording.list;
	if (cached && FAILED(context.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, pin.recording.allocator.Get(), nullptr,
			IID_PPV_ARGS(&commands))))
		return;
	if (!cached && !reserve_bytes(hit_scene_budget, capacity - space))
		return;
	for (const auto &level : levels)
		level->Record(commands.Get());
	draw->Record(commands.Get());
	if (cached) {
		if (FAILED(commands->Close()) || !reserve_bytes(hit_scene_budget, capacity - space))
			return;
		pin.draw_commands = std::move(commands);
	}
	pin.draw_levels = std::move(levels);
	pin.hit_bytes += capacity - space;
	pin.draw_scene = std::move(draw);
}

// The queue lock orders the first build before later users. Pin the
// visibility and native-hit layouts together for each use.
static struct {
	ComPtr<ID3D12CommandQueue> queue;
	ComPtr<SubmittedScenePin> pin;
} visibility_cache;

static ComPtr<SubmittedScenePin> prepare_submission(Dx12Device *device, UINT64 address,
		Dx12Ray::Location consumer, const Dx12Ray::Recording &record, Dx12RaySamples *samples, ID3D12CommandList *&commands, bool draw_tables)
{
	if (consumer.queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
			Dx12ShimQueueUnordered(consumer.queue) || record.generation != config_generation)
		return {};
	std::lock_guard lock(pending_lock);
	auto valid = [&](Dx12Ray::Range range) {
		ID3D12Resource *resource;
		Dx12ResourceInfo info;
		UINT64 offset;
		if (!Dx12FindBuffer(range.address, &resource, &offset) || !Dx12GetResourceInfo(resource, &info) ||
				info.device != device || info.serial != range.resource ||
				(info.placed && !Dx12UniquePlacement(info, info.va, info.desc.Width)))
			return false;
		return true;
	};
	auto inputs = device->mRayHistory.Resolve(consumer, address, dx12_frame, record, valid);
	if (!inputs || !valid(inputs->top.result) || !std::ranges::all_of(inputs->objects, [&](const auto &object) { return valid(object.bottom); }))
		return {};
	if (visibility_cache.pin) {
		const auto &cached = visibility_cache.pin->inputs;
		if (visibility_cache.queue.Get() == consumer.queue && cached.build == inputs->build &&
				cached.objects == inputs->objects && cached.hidden_bottoms == inputs->hidden_bottoms) {
			auto &pin = *visibility_cache.pin.Get();
			if (draw_tables && !cached.objects.empty() && !pin.draw_scene) {
				prepare_hit_geometry(device->RayScene(), pin, true, consumer.queue);
				commands = pin.draw_commands.Get();
			}
			return visibility_cache.pin;
		}
		visibility_cache = {};
	}
	auto pin = Microsoft::WRL::Make<SubmittedScenePin>();
	if (!pin)
		return {};
	pin->inputs = std::move(*inputs);
	D3D12_RAYTRACING_INSTANCE_DESC expected = {};
	const auto &objects = pin->inputs.objects;
	const UINT64 remaining = (std::min)(submission_limit, submission_budget.load());
	UINT64 budget = remaining;
	auto *orig = device->mOrig;
	const auto context = device->RayScene();
	if (!pin->Begin(context, D3D12_COMMAND_LIST_TYPE_DIRECT))
		return {};
	const auto instances = pin->Instances();
	if (objects.empty()) {
		pin->scene = Dx12Ray::PrivateScene::Prepare(context, instances, {}, budget);
		if (!pin->scene)
			return {};
		pin->scene->Record(pin->recording.list.Get());
		if (!pin->Close(context) || !pin->Reserve(remaining - budget))
			return {};
		commands = pin->recording.list.Get();
		return pin;
	}
	const auto &first = objects.front();
	expected.AccelerationStructure = first.bottom.address;
	// Status-only opaque queries ignore hit table contributions. A lone
	// multi-geometry object also needs its native-layout material fallback.
	const bool recent_draw = draw_history.queue.Get() == consumer.queue && draw_history.generation == record.generation &&
		UINT(dx12_frame) - draw_history.frame <= 1 && draw_history.levels.contains(first.bottom);
	const bool share = (draw_tables || recent_draw) &&
		(objects.size() == 1 ? first.native && first.native->part_count == 1 :
			std::ranges::all_of(objects, [](const auto &object) {
				return std::ranges::none_of(object.parts, [](const auto &part) { return part.slot && part.replacement; });
			}));
	if (share) {
		prepare_hit_geometry(context, *pin.Get(), false, consumer.queue);
		if (pin->draw_scene) {
			if (!pin->Close(context))
				return {};
			commands = pin->recording.list.Get();
			return pin;
		}
	}
	constexpr auto search = Dx12Ray::InstancePatch::Match::UniqueActiveAddress;
	auto visibility_level = [&](const Dx12Ray::SceneStorage &storage) {
		std::unique_ptr<Dx12Ray::BottomLevel> build;
		auto *level = storage.VisibilityLevel(context, budget, build);
		if (build)
			pin->visibility_levels.push_back(std::move(build));
		return level;
	};
	if (objects.size() > 1) {
		std::vector<Dx12Ray::InstancePatch> changes;
		for (const auto &object : objects) {
			const Dx12Ray::BottomLevel *level;
			if (object.native && object.native->part_count > 1) {
				auto combined = combine_parts(context, object, budget, nullptr);
				if (!combined)
					return {};
				level = combined.get();
				pin->visibility_levels.push_back(std::move(combined));
			} else {
				level = visibility_level(*object.parts.front().replacement);
				if (!level)
					return {};
			}
			expected.AccelerationStructure = object.bottom.address;
			changes.push_back({0, expected, *level, Dx12Ray::InstancePatch::Match::DistinctAddresses});
		}
		pin->scene = Dx12Ray::PrivateScene::Prepare(context, instances, changes, budget);
	} else if (auto combined = combine_parts(context, first, budget, nullptr)) {
		Dx12Ray::InstancePatch change{0, expected, *combined, search};
		pin->scene = Dx12Ray::PrivateScene::Prepare(context, instances, {&change, 1}, budget, nullptr, std::move(combined));
	}
	if (!pin->scene && objects.size() == 1) {
		budget = remaining;
		std::vector<Dx12Ray::InstancePatch> changes;
		for (const auto &part : first.parts) {
			const Dx12Ray::BottomLevel *level;
			if (part.replacement) {
				level = visibility_level(*part.replacement);
			} else if (first.native->original) {
				auto geometry = first.native->original->Geometry().subspan(part.slot, 1);
				auto build = Dx12Ray::BottomLevel::Prepare(context, geometry, {}, budget);
				level = build.get();
				pin->visibility_levels.push_back(std::move(build));
			} else {
				level = first.native->native.at(part.slot).get();
			}
			if (!level)
				return {};
			changes.push_back({0, expected, *level, search});
		}
		pin->scene = Dx12Ray::PrivateScene::Prepare(context, instances, changes, budget);
	}
	if (!pin->scene)
		return {};
	for (const auto &level : pin->visibility_levels)
		level->Record(pin->recording.list.Get());
	pin->scene->Record(pin->recording.list.Get());
	// Pipelines that read native primitive IDs need the original visible slots.
	if (ray_materials && objects.size() == 1 && first.native && first.native->part_count > 1) {
		for (const auto &part : first.parts) {
			if (!part.materials)
				continue;
			for (const auto &[source, runs] : part.materials->Columns())
				if (std::ranges::all_of(runs, [&](const auto &run) { return run == runs.front(); }))
					pin->textures.emplace(source, std::pair{part.slot, &runs.front()});
		}
		const bool hidden = first.parts.size() < first.native->part_count;
		auto record_hit = [&](bool remap) {
			const UINT64 capacity = pin->HitSpace();
			UINT64 space = capacity;
			std::unique_ptr<Dx12Ray::BottomLevel> combined;
			if (!pin->hit_scene)
				combined = combine_parts(context, first, space, pin->scene.get());
			const auto *level = combined ? combined.get() : pin->hit_scene ? pin->hit_scene->Combined() : nullptr;
			if (!level)
				return;
			Dx12Ray::InstancePatch change{0, expected, *level, search};
			if (remap) {
				change.match = Dx12Ray::InstancePatch::Match::LiveContribution;
				change.private_contribution = private_contribution;
			}
			auto hit = Dx12Ray::PrivateScene::Prepare(context, instances, {&change, 1}, space, nullptr, std::move(combined));
			if (hit && reserve_bytes(hit_scene_budget, capacity - space)) {
				pin->hit_bytes += capacity - space;
				hit->Record(pin->recording.list.Get());
				(remap ? pin->material_scene : pin->hit_scene) = std::move(hit);
			}
		};
		if (hidden)
			record_hit(false);
		if (!pin->textures.empty() && (!hidden || pin->hit_scene))
			record_hit(true);
	}
	if (draw_tables)
		prepare_hit_geometry(context, *pin.Get(), false, consumer.queue);
	if (samples && samples->material_offset && samples->FirstSubmission() && ray_materials)
		pin->probe = Dx12Ray::MaterialProbe::Record(orig, pin->recording.list.Get(), *pin->scene,
			samples->ring.resource, *samples->material_offset, budget);
	if (!pin->Close(context) || !pin->Reserve(remaining - budget))
		return {};
	commands = pin->recording.list.Get();
	return pin;
}

static bool read_mapped(ID3D12Resource *buffer, UINT64 offset, void *output, size_t bytes)
{
	D3D12_RANGE range = {SIZE_T(offset), SIZE_T(offset + bytes)}, no_write = {};
	void *mapped = nullptr;
	if (FAILED(buffer->Map(0, &range, &mapped)))
		return false;
	if (mapped)
		memcpy(output, static_cast<BYTE*>(mapped) + offset, bytes);
	buffer->Unmap(0, &no_write);
	return mapped != nullptr;
}

static bool read_upload(UINT64 address, UINT64 serial, UINT64 expected_offset, std::span<UINT> words)
{
	ID3D12Resource *buffer;
	UINT64 offset;
	Dx12ResourceInfo info;
	const size_t bytes = words.size_bytes();
	if (!Dx12FindBuffer(address, &buffer, &offset) || !Dx12GetResourceInfo(buffer, &info) ||
			info.serial != serial || offset != expected_offset || info.placed ||
			info.heap_type != D3D12_HEAP_TYPE_UPLOAD || !info.cpu_accessible ||
			offset > info.desc.Width || bytes > info.desc.Width - offset || offset > SIZE_MAX - bytes)
		return false;
	return read_mapped(buffer, offset, words.data(), bytes);
}

static void moved_selectors(json &sample, Dx12DescriptorHeap *heap, std::span<const Dx12RaySamples::UploadSelector> fields)
{
	// A volatile view can move after Close. Only revisit fields of the
	// original live upload, whose contents cannot be written by a GPU job.
	for (const auto &field : fields) {
		UINT64 start, size;
		{
			UINT16 buffer_stride = 0;
			const auto slot = heap->ReadSlot(heap->mSlots + field.slot, &buffer_stride);
			if (field.cbv) {
				if (slot.kind != DX12_VIEW_CBV || slot.offset < field.base)
					continue;
				start = slot.offset - field.base;
				size = slot.size;
			} else {
				if (slot.kind != DX12_VIEW_SRV || slot.dimension != D3D12_SRV_DIMENSION_BUFFER || slot.format ||
						buffer_stride != field.stride || slot.offset >= field.width / field.stride ||
						Dx12ResourceSerial(slot.resource) != field.resource)
					continue;
				start = slot.offset * field.stride;
				size = UINT64(slot.size) * field.stride;
			}
		}
		if (start == field.start || start >= field.width || size > field.width - start || field.offset + sizeof(UINT) > size)
			continue;
		const UINT64 offset = start + field.offset;
		UINT value;
		if (read_upload(field.base + offset, field.resource, offset, {&value, 1}))
			sample["submitted_selector_words"].push_back({field.resource, field.base + offset, value});
	}
}

bool Dx12RayRecording::CacheDispatch::ViewsUnchanged() const
{
	auto *descriptors = static_cast<Dx12DescriptorHeap*>(heap.Get());
	return std::ranges::all_of(views, [descriptors](const View &view) {
		if (!view.slot)
			return true;
		const auto slot = descriptors->ReadSlot(view.slot);
		return slot.kind == view.kind && slot.dimension == D3D12_SRV_DIMENSION_BUFFER &&
			slot.format == view.format && slot.size == view.elements && slot.offset == view.first &&
			Dx12ResourceSerial(slot.resource) == view.resource;
	});
}

std::optional<Dx12RayRecording::CacheDispatch::Window> Dx12RayRecording::CacheDispatch::Resolve() const
{
	std::array<UINT, 64> words;
	const auto &s = *layout;
	const UINT last = (std::max)({s.input_first, s.output_first, s.count, s.blend_first,
		s.blend_stride, s.extra ? s.extra->first : 0u});
	if (constants.words > words.size() || last >= constants.words ||
			!read_upload(constants.address, constants.resource, constants.offset, std::span(words).first(constants.words)))
		return {};
	const UINT64 src = words[s.input_first], dst = words[s.output_first], count = words[s.count];
	const UINT64 blend = words[s.blend_first], stride = words[s.blend_stride];
	if (!count || !s.threads || (count + s.threads - 1) / s.threads != groups || !stride || stride % 4)
		return {};

	Window window{};
	auto bind = [&](Role role, UINT width, UINT64 first, UINT64 elements) {
		const auto &view = views[role];
		if (first > view.elements || elements > view.elements - first)
			return false;
		window[role] = {(view.first + first) * width, elements * width};
		return true;
	};
	if (!bind(Positions, 4, src * 3, count * 3) || !bind(Output, 4, dst * 3, count * 3) ||
			!bind(Blends, 4, blend, count * (stride / 4)) ||
			(s.extra && !bind(Extra, 4, UINT64(words[s.extra->first]) * 6, count * 6)) ||
			(s.vectors && (!bind(VectorInput, 4, src * 2, count * 2) || !bind(VectorOutput, 8, dst * 2, count * 2))))
		return {};
	window[Palette] = {views[Palette].first * 16, UINT64(views[Palette].elements) * 16};
	return window;
}

struct SubmittedSkin {
	UINT first, count, groups;
	std::vector<UINT> palette;
	bool aligned_deltas;
};

struct SkinSamples {
	UINT palette_budget = 256 << 10;
	UINT deformation_budget = 1 << 20;
	std::vector<UINT> deltas;

	json Deformation(const Dx12RayRecording::CacheDispatch &dispatch, Dx12RayRecording::CacheDispatch::Slice slice)
	{
		if (slice.bytes > deformation_budget)
			return "budget";
		deformation_budget -= UINT(slice.bytes);
		deltas.resize(size_t(slice.bytes / sizeof(UINT)));
		const auto &view = dispatch.views[Dx12RayRecording::CacheDispatch::Extra];
		if (!read_upload(dispatch.extra_base + slice.offset, view.resource, slice.offset, deltas))
			return "unreadable";
		UINT active = 0, positions = 0, normals = 0;
		for (size_t i = 0; i < deltas.size(); i += 6) {
			UINT xyz = 0, normal = 0;
			for (size_t j = 0; j < 6; ++j) {
				const UINT magnitude = deltas[i + j] & 0x7fffffff;
				if (magnitude >= 0x7f800000)
					return "nonfinite";
				(j < 3 ? xyz : normal) |= magnitude;
			}
			positions += xyz != 0;
			normals += normal != 0;
			active += (xyz | normal) != 0;
		}
		return {{"active", active}, {"position", positions}, {"normal", normals}};
	}
};

static SubmittedSkin sample_skin(const Dx12RayRecording::CacheDispatch &dispatch, json *sample, SkinSamples &samples, bool need_palette)
{
	using Cache = Dx12RayRecording::CacheDispatch;
	SubmittedSkin skin{};
	if (dispatch.constants.words) {
		auto window = dispatch.Resolve();
		if (!window)
			return {};
		constexpr std::array names{"output", "palette", "blends", "positions", "extra", "vector_input", "vector_output"};
		static_assert(names.size() == Cache::ViewCount);
		if (sample) {
			auto &resolved = (*sample)["submitted_window"];
			for (UINT i = 0; i < Cache::ViewCount; ++i) {
				const auto &slice = (*window)[i];
				if (slice.bytes)
					resolved[names[i]] = {slice.offset, slice.bytes};
			}
			if (dispatch.layout->extra)
				(*sample)["deformation"] = samples.Deformation(dispatch, (*window)[Cache::Extra]);
		}
		const auto src = (*window)[Cache::Positions].offset - dispatch.views[Cache::Positions].first * 4;
		const auto dst = (*window)[Cache::Output].offset - dispatch.views[Cache::Output].first * 4;
		if (src == dst) {
			skin.first = UINT(src / 12);
			skin.count = UINT((*window)[Cache::Output].bytes / 12);
			skin.aligned_deltas = dispatch.layout->extra &&
				(*window)[Cache::Extra].offset == dispatch.views[Cache::Extra].first * 4 + src * 2;
		}
	}
	if (!sample && !need_palette)
		return skin;
	const auto &palette = dispatch.views[Cache::Palette];
	if (palette.elements > 3 * 256 || palette.elements > samples.palette_budget / 16)
		return {};
	std::vector<UINT> words(palette.elements * 4);
	if (read_upload(dispatch.palette_address, palette.resource, palette.first * 16, words)) {
		samples.palette_budget -= palette.elements * 16;
		if (sample)
			(*sample)["palette_words"] = words;
		auto invalid = std::ranges::find_if(words, [](UINT x) { return (x & 0x7f800000) == 0x7f800000; });
		skin.groups = UINT(invalid - words.begin()) / 12;
		skin.palette = std::move(words);
	}
	return skin;
}

ID3D12CommandList *Dx12SkinBatch::Prepare(Dx12Device *device, ID3D12CommandQueue *queue)
{
	using namespace Dx12Ray;
	const auto type = queue->GetDesc().Type;
	if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE)
		return nullptr;
	const auto context = device->RayScene();
	auto pin = Microsoft::WRL::Make<SubmittedSkinPin>();
	if (!pin || !pin->Begin(context, type))
		return nullptr;
	auto *list = pin->recording.list.Get();
	pin->poses.reserve(jobs.size());
	UINT64 budget = submission_limit;
	for (auto &job : jobs) {
		auto &skin = *job.skin;
		const UINT64 capacity = (std::min)(pose_limit, pose_budget.load());
		UINT64 space = capacity;
		auto failure = [&](const char *reason) {
			for (auto *build : job.builds) {
				build->failure = reason;
				build->pose_budget = capacity;
			}
		};
		std::shared_ptr<ID3D12Resource> upload;
		if (!job.retained) {
			upload = SkinnedMesh::UploadPalette(context, std::as_bytes(std::span(job.palette)), space);
			if (!upload) {
				failure("palette_upload");
				continue;
			}
			for (auto &window : job.windows)
				window.buffer = upload.get();
		}
		const UINT64 upload_bytes = capacity - space;
		const auto &windows = job.retained ? job.retained->windows : job.windows;
		auto streams = skin.source->streams;
		if (job.deltas)
			streams.deltas = *job.deltas;
		auto pose = SkinnedMesh::Prepare(context, skin.source->program, skin.weights, streams, windows, 1.0f, space);
		if (!pose || !reserve_bytes(pose_budget, capacity - space)) {
			const UINT64 output = UINT64(skin.weights->OutputCount()) * (streams.vectors ? 28 : 12);
			failure(!pose && output > space ? "pose_output_budget" : !pose ? "pose_prepare" : "pose_pool");
			continue;
		}
		auto result = std::make_shared<RasterPose>();
		result->bytes = capacity - space;
		result->source = job.skin;
		result->has_deltas = job.deltas != nullptr;
		result->sections = std::move(job.sections);
		if (job.retained) {
			result->palette = job.retained;
		} else {
			// Refreshes share this immutable upload. Charge it until the last pose retires.
			auto palette = std::make_shared<Palette>();
			palette->upload = std::move(upload);
			palette->windows = std::move(job.windows);
			palette->bytes = upload_bytes;
			result->bytes -= upload_bytes;
			result->palette = std::move(palette);
		}
		pose->Record(list);
		result->mesh = std::move(pose);
		for (auto *build : job.builds)
			build->pose = result;
		pin->poses.push_back(result);
		if (!job.samples)
			continue;
		const auto &mesh = *result->mesh;
		const UINT64 read_offset = *job.builds.front()->readback;
		std::vector<Replacement> parts;
		parts.reserve(skin.parts.size());
		auto indices = skin.weights->CompactIndices();
		const UINT vertex = indices.empty() ? skin.vertex : 0;
		for (UINT i = 0; i < skin.parts.size(); ++i) {
			const auto &part = skin.parts[i];
			if (part.indices) {
				const auto remapped = indices.empty() ? indices : indices.first(part.indices);
				parts.push_back({i, TriangleMesh{mesh.Resource(), mesh.Positions(), part, true, remapped}});
				indices = indices.subspan(remapped.size());
			} else
				parts.push_back({i, Hidden{}});
		}
		// A competing submission can claim the remaining memory during preparation.
		// Reserve the measurement before recording it so the pose can still execute.
		const UINT64 capacity_left = (std::min)(budget, submission_budget.load());
		UINT64 available = capacity_left;
		const auto *previous = pin->measurements.empty() ? nullptr : pin->measurements.back().get();
		auto bottom = BottomLevel::Prepare(context, {}, parts, available, previous);
		if (!bottom || !bottom->EnableSizeQuery(context.device, available) || !pin->Reserve(capacity_left - available))
			continue;
		auto *readback = job.samples->ring.resource;
		bottom->Record(list, readback, read_offset);
		list->CopyBufferRegion(readback, read_offset + sizeof(UINT64), mesh.Resource(), UINT64(vertex) * 12, 12);
		const auto vectors = mesh.Vectors();
		if (vectors.BufferLocation) {
			const auto offset = vectors.BufferLocation - mesh.Positions().BufferLocation;
			list->CopyBufferRegion(readback, read_offset + sizeof(UINT64) + 12, mesh.Resource(),
				offset + UINT64(vertex) * vectors.StrideInBytes, vectors.StrideInBytes);
		}
		pin->measurements.push_back(std::move(bottom));
		auto &read = job.samples->poses.emplace_back();
		read.vertex = skin.vertex;
		read.offset = read_offset;
		read.vectors = vectors.BufferLocation != 0;
		for (auto *build : job.builds)
			read.builds.push_back(build->ordinal);
		budget = available;
	}
	if (!pin->Close(context)) {
		for (auto &job : jobs)
			if (job.samples)
				job.samples->poses.clear();
		return nullptr;
	}
	if (pin->poses.empty())
		return nullptr;
	pins.push_back(pin.Detach());
	return list;
}

// A mod can advance its animation without another native skin dispatch.
// Rebuild only the changed section, using the same validated inputs. Missing
// groups are rejected by SkinnedMesh::Prepare before any draw can use them.
std::shared_ptr<const Dx12Ray::RasterPose> Dx12SkinBatch::Refresh(ID3D12CommandQueue *queue,
		const Dx12Ray::RasterHistory::Part &entry, const Dx12RayRecording::Projection &projection)
{
	const auto &pose = *entry.pose;
	const auto &skin = *pose.source;
	if (!pose.palette || !has_skin_draws(projection.selection))
		return {};
	Dx12RayRecording::CacheBuild build{};
	build.hash = skin.hash;
	build.owner = skin.owner;
	build.sections = skin.sections;
	for (const auto &part : build.sections)
		build.projections.try_emplace(part.slot);
	build.projections.at(skin.sections[entry.section].slot) = projection;
	auto *device = skin.source->device;
	build.skin = project_skin(device, build, pose.source);
	if (!build.skin)
		return {};
	Dx12SkinBatch refresh{pins};
	auto &job = refresh.jobs.emplace_back();
	job.skin = build.skin;
	job.sections = pose.sections;
	job.sections[entry.section].hidden = false;
	if (!build.skin->shape_sections.empty())
		job.sections[entry.section].requires_deltas = build.skin->shape_sections[entry.section];
	job.retained = pose.palette;
	if (const auto &deltas = pose.mesh->Deltas())
		job.deltas = &*deltas;
	job.builds.push_back(&build);
	auto *commands = refresh.Prepare(device, queue);
	if (!commands)
		return {};
	updates.push_back(commands);
	return build.pose.lock();
}

static json submitted_skin(const Dx12RayRecording &record, Dx12RayRecording::CacheBuild &build,
		std::span<const SubmittedSkin> submitted, Dx12SkinBatch &skins, bool capture)
{
	using Cache = Dx12RayRecording::CacheDispatch;
	std::vector<Dx12Ray::SkinPlan::Writer> writers;
	writers.reserve(build.writers.size());
	for (UINT i : build.writers) {
		const auto &dispatch = record.cache_dispatches[i];
		const auto &skin = submitted[i];
		writers.push_back({i, dispatch.output, skin.first, skin.count, skin.groups});
	}
	const auto &first = record.cache_dispatches[build.writers.front()];
	const auto &positions = first.views[Cache::Positions];
	auto plan = Dx12Ray::SkinPlan::Resolve(build.sections, writers, positions.elements / 3);
	if (!plan) {
		build.failure = "skin_partition";
		return nullptr;
	}
	json sections = capture ? json::array() : json();
	for (size_t i = 0; capture && i < plan->windows.size(); ++i) {
		const auto &window = plan->windows[i];
		const auto &part = build.sections[i];
		sections.push_back({{"slot", part.slot}, {"writer", record.cache_dispatches[plan->writers[i]].ordinal}, {"first_index", window.first_index},
			{"indices", window.index_count}, {"first_vertex", window.first_vertex}, {"vertices", window.vertex_count},
			{"first_group", part.first_group}, {"groups", part.groups}});
		if (const auto &selected = build.projections.at(part.slot).selection)
			projected_draws(sections.back(), *selected);
	}
	// Registration can precede the first enabled mod draw. The native
	// partition belongs to the submitted build even without a mod pose.
	build.windows = std::move(plan->windows);
	json result;
	if (capture)
		result = {{"hash", build.hash}, {"owner", build.owner}, {"source", first.source.resource},
			{"offset", positions.first * 4}, {"ib", build.indices.BufferLocation}, {"sections", std::move(sections)}};
	ProjectedDraws::Groups groups;
	UINT source = 0;
	Dx12SkinBatch::Job job;
	job.sections.reserve(build.sections.size());
	for (size_t i = 0; i < build.sections.size(); ++i) {
		const auto &part = build.sections[i];
		const auto &selected = build.projections.at(part.slot).selection;
		if (!selected) {
			job.sections.push_back({std::nullopt, false, false});
			continue;
		}
		const auto &projection = *selected;
		bool requires_deltas;
		if (build.skin && !build.skin->shape_sections.empty()) {
			requires_deltas = build.skin->shape_sections[i];
			if (capture)
				result["sections"][i]["shape_keys"] = requires_deltas;
		} else {
			requires_deltas = bool(record.cache_dispatches[plan->writers[i]].layout->extra);
		}
		job.sections.push_back({projection.mesh_scale, requires_deltas, projection.hidden});
		if (projection.draws.empty() || (build.skin && !has_skin_draws(selected)))
			continue;
		if (!projection.blend_groups || (source && source != projection.mesh->blend_source)) {
			build.failure = "blend_groups";
			return result;
		}
		source = projection.mesh->blend_source;
		groups |= *projection.blend_groups;
	}
	if (!source) {
		build.failure = "no_visible_runs";
		return result;
	}
	// Consecutive BLAS builds can consume one skin dispatch even when
	// neither build requests a diagnostic readback.
	const auto *prior = &build == record.cache_builds.data() ? nullptr : &build - 1;
	const bool reuse = prior && build.skin && !skins.jobs.empty() && skins.jobs.back().builds.back() == prior &&
		prior->skin == build.skin && prior->readback == build.readback && prior->writers == build.writers &&
		prior->sections == build.sections;
	json slices = capture ? json::array() : json();
	bool valid = true;
	auto append = [&](size_t index, UINT offset, UINT count) {
		const auto first = build.sections[index].first_group + offset;
		const auto &words = submitted[plan->writers[index]].palette;
		job.windows.push_back({nullptr, job.palette.size() * sizeof(UINT), first, count});
		// A vertex can reference groups supplied by several sections. The
		// merger scales all three float4 rows, including the translation.
		auto rows = std::span(words).subspan(offset * 12, count * 12);
		const float scale = *job.sections[index].scale;
		if (scale == 1.0f) {
			job.palette.insert(job.palette.end(), rows.begin(), rows.end());
			return;
		}
		for (UINT word : rows) {
			const UINT scaled = std::bit_cast<UINT>(std::bit_cast<float>(word) * scale);
			if ((scaled & 0x7f800000) == 0x7f800000) {
				valid = false;
				return;
			}
			job.palette.push_back(scaled);
		}
	};
	// A held pose can gain runs that address different bones. Retain the verified
	// writer prefixes, including providers with no active draw of their own.
	bool retain = ray_raster && build.skin && !reuse;
	if (retain) {
		job.windows.reserve(build.sections.size());
		const auto &last = build.sections.back();
		job.palette.reserve((std::min)(UINT64(last.first_group) + last.groups, UINT64(groups.size())) * 12);
		for (size_t i = 0; i < build.sections.size(); ++i) {
			const auto &part = build.sections[i];
			if (!job.sections[i].scale || part.first_group >= groups.size())
				continue;
			append(i, 0, (std::min)(part.groups, UINT(groups.size()) - part.first_group));
			if (!valid) {
				// An unused matrix that overflows when scaled must not reject the current selection.
				job.windows.clear();
				job.palette.clear();
				retain = false;
				valid = true;
				break;
			}
		}
	}
	auto emit = [&](size_t index, UINT offset, UINT count) {
		if (!valid || !job.sections[index].scale) {
			valid = false;
			return;
		}
		if (capture)
			slices.push_back({{"writer", record.cache_dispatches[plan->writers[index]].ordinal},
				{"first", build.sections[index].first_group + offset}, {"count", count}, {"offset", offset * Dx12Ray::matrix_bytes}});
		if (build.skin && !reuse && !retain)
			append(index, offset, count);
	};
	if (!Dx12Ray::ForEachPaletteSlice(group_numbers(groups), std::span(std::as_const(build.sections)), emit) || !valid) {
		build.failure = "palette_slice";
		if (capture)
			result["projected_palette"] = nullptr;
		return result;
	}
	if (capture)
		result["projected_palette"] = {{"source", source}, {"slices", std::move(slices)}};
	if (build.skin && std::ranges::any_of(plan->writers, [&](UINT i) { return record.cache_dispatches[i].deformation.has_value(); })) {
		const bool stale = (record.samples && !record.samples->FirstSubmission()) || record.first_frame != dx12_frame;
		for (UINT i : plan->writers) {
			const auto &dispatch = record.cache_dispatches[i];
			if (!dispatch.layout->extra)
				continue;
			const auto &input = dispatch.deformation;
			if (stale || !input || !input->stream || !submitted[i].aligned_deltas ||
					input->stream->view.SizeInBytes != UINT64(build.skin->source->streams.positions.view.SizeInBytes) * 2 ||
					(job.deltas && job.deltas != input->stream)) {
				job.deltas = nullptr;
				break;
			}
			job.deltas = input->stream;
		}
		if (capture)
			result["projected_deformation"] = job.deltas ? "captured" : stale ? "stale" : "incompatible";
		if (!ray_raster && !job.deltas && std::ranges::all_of(job.sections, &Dx12SkinBatch::Section::requires_deltas))
			return result;
	}
	if (reuse)
		skins.jobs.back().builds.push_back(&build);
	else if (build.skin) {
		job.skin = build.skin;
		if (build.readback)
			job.samples = record.samples;
		job.builds.push_back(&build);
		skins.jobs.push_back(std::move(job));
	}
	return result;
}

void Dx12RayRecording::ResolveSkinCache(Dx12Ray::Location submission, Dx12SkinBatch &skins)
{
	if (!Complete() || !dx12_track_rays || (cache_dispatches.empty() && vertex_fetches.empty()))
		return;
	const bool capture = trace_enabled && Captured() && trace_bytes < trace_limit;
	const auto order = submission.order;
	const auto index = submission.index;
	if (!written_deltas.empty() && Dx12ShimQueueUnordered(submission.queue))
		for (auto &dispatch : cache_dispatches)
			if (dispatch.deformation)
				dispatch.deformation->stream = nullptr;
	for (auto &fetch : vertex_fetches) {
		if (!capture && !fetch.raster && !(ray_registration && fetch.native_geometry && !fetch.requests.empty()))
			continue;
		fetch.previous = {};
		fetch.constants.clear();
		json views;
		{
			auto *heap = static_cast<Dx12DescriptorHeap*>(fetch.heap.Get());
			auto resolve = [&](const char *name, const Dx12DescriptorSlot *source) {
				const auto slot = heap->ReadSlot(source);
				Dx12ResourceInfo info;
				if (slot.kind == DX12_VIEW_SRV && slot.dimension == D3D12_SRV_DIMENSION_BUFFER &&
						slot.resource && Dx12GetResourceInfo(slot.resource, &info)) {
					if (source == fetch.xyz && slot.format == DXGI_FORMAT_R32_FLOAT && slot.size % 3 == 0 &&
							slot.offset <= info.desc.Width / 4 && slot.size <= info.desc.Width / 4 - slot.offset) {
						fetch.previous = {info.serial, info.va + slot.offset * 4};
						fetch.vertices = UINT(slot.size / 3);
					}
					if (capture)
						views[name] = {{"resource", info.serial}, {"va", info.va}, {"bytes", info.desc.Width},
							{"first", slot.offset}, {"elements", slot.size}, {"format", slot.format}};
				}
			};
			resolve("xyz", fetch.xyz);
			if (capture) {
				resolve("pair", fetch.pair);
				resolve("channels", fetch.channels);
				resolve("masked", fetch.masked);
			}
		}
		const auto &layout = *fetch.layout;
		if (fetch.resource && layout.pair) {
			std::array<UINT, 64> words;
			const UINT last = (std::max)({layout.pair->word, layout.channels ? layout.channels->width_word : 0u,
				layout.masked ? layout.masked->mask_word : 0u});
			const bool full = !fetch.requests.empty() && fetch.cb_bytes <= sizeof(words) &&
				fetch.cb_bytes % sizeof(UINT) == 0 && fetch.cb_bytes / sizeof(UINT) > last;
			if ((capture || full) && last < words.size()) {
				auto data = std::span(words).first(full ? fetch.cb_bytes / sizeof(UINT) : last + 1);
				if (read_upload(fetch.address, fetch.resource, fetch.offset, data)) {
					if (capture) {
						views["first"] = words[layout.pair->word];
						if (fetch.channels)
							views["width"] = words[layout.channels->width_word];
						if (fetch.masked)
							views["index_mask"] = words[layout.masked->mask_word];
					}
					if (full)
						fetch.constants.assign(data.begin(), data.end());
				}
			}
		}
		if (capture)
			publish_event({{"type", "sample"}, {"record", id}, {"ordinal", fetch.ordinal}, {"order", order},
				{"index", index}, {"vertex_views", std::move(views)}});
	}
	if (cache_dispatches.empty())
		return;
	SkinSamples skin_samples;
	std::vector<SubmittedSkin> submitted;
	if (!cache_builds.empty() && dx12_track_ray_meshes && meshes.generation == config_generation)
		submitted.resize(cache_dispatches.size());
	UINT writer = 0;
	for (const auto &dispatch : cache_dispatches) {
		const bool unchanged = dispatch.ViewsUnchanged();
		json sample;
		if (capture)
			sample = {{"type", "sample"}, {"record", id}, {"ordinal", dispatch.ordinal}, {"order", order},
				{"index", index}, {"cache_views_unchanged", unchanged}};
		if (unchanged && dx12_track_ray_meshes) {
			auto skin = sample_skin(dispatch, capture ? &sample : nullptr, skin_samples, !submitted.empty());
			if (skin.count && dispatch.unique_output)
				position_writes.push_back({writer, dispatch.output, skin.first, skin.count, skin.groups});
			if (!submitted.empty())
				submitted[writer] = std::move(skin);
		}
		++writer;
		if (capture)
			publish_event(sample);
	}
	if (submitted.empty())
		return;
	for (auto &build : cache_builds) {
		auto plan = submitted_skin(*this, build, submitted, skins, capture);
		if (capture)
			publish_event({{"type", "sample"}, {"record", id}, {"ordinal", build.ordinal}, {"order", order},
				{"index", index}, {"skin_plan", std::move(plan)}});
	}
}

static bool read_table_upload(const Dx12RayRecording &record, Dx12Device *device, UINT call,
		UINT64 address, UINT64 serial, void *data, size_t bytes)
{
	ID3D12Resource *dst;
	Dx12ResourceInfo info;
	UINT64 offset;
	if (!Dx12FindBuffer(address, &dst, &offset) || !Dx12GetResourceInfo(dst, &info) || info.device != device ||
			(serial && info.serial != serial) || offset > info.desc.Width || bytes > info.desc.Width - offset ||
			(info.placed && !Dx12UniquePlacement(info, address, bytes)))
		return false;

	// The dimensions may be GPU-generated in a disjoint copy. Require one
	// complete upload for the prefix, with no intervening overlapping write.
	for (const auto &[ordinal, command] : std::views::reverse(record.meshes.commands)) {
		if (ordinal >= call)
			continue;
		if (std::holds_alternative<Dx12Ray::Invalidate>(command))
			return false;
		const auto *write = std::get_if<Dx12Ray::Write>(&command);
		if (!write || write->resource != info.serial)
			continue;
		if (!write->copy)
			return false;
		const auto &[src, from, to, length] = *write->copy;
		if (to >= offset + bytes || (offset >= to && offset - to >= length))
			continue;
		if (offset < to || bytes > length - (offset - to))
			return false;
		Dx12ResourceInfo upload;
		if (!Dx12GetResourceInfo(src, &upload) || upload.device != device || !upload.cpu_accessible ||
				upload.heap_type != D3D12_HEAP_TYPE_UPLOAD || from > upload.desc.Width || length > upload.desc.Width - from)
			return false;
		const UINT64 start = from + (offset - to);
		if (start > SIZE_MAX - bytes || (upload.placed && !Dx12UniquePlacement(upload, upload.va + start, bytes)))
			return false;
		return read_mapped(src, start, data, bytes);
	}
	return false;
}

static bool read_ray_upload(const Dx12RayRecording &record, Dx12Device *device, UINT call,
		UINT64 address, UINT64 serial, Dx12RaySamples::RayUpload &upload)
{
	const auto &rg = upload.desc.RayGenerationShaderRecord;
	return read_table_upload(record, device, call, address, serial, &upload.desc, offsetof(D3D12_DISPATCH_RAYS_DESC, Width)) &&
		rg.SizeInBytes >= upload.prefix.size() && rg.SizeInBytes <= D3D12_RAYTRACING_MAX_SHADER_RECORD_STRIDE &&
		read_table_upload(record, device, call, rg.StartAddress, 0, upload.prefix.data(), upload.prefix.size());
}

std::optional<Dx12RayRecording::VisibilityTable> Dx12RayCall::Resolve(const Dx12RayRecording &record,
		Dx12RaySamples::RayUpload &upload) const
{
	auto *views = static_cast<Dx12DescriptorHeap*>(heap.Get());
	if (!read_ray_upload(record, views->mDevice, ordinal, address, serial, upload) ||
			upload.desc.RayGenerationShaderRecord.SizeInBytes != D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT)
		return {};
	auto scene = scenes->find(identifier(upload.prefix.data()));
	if (scene == scenes->end())
		return {};
	const auto &binding = scene->second;
	UINT64 source;
	memcpy(&source, upload.prefix.data() + D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, sizeof(source));
	if (source < views->mGpuStart || (source - views->mGpuStart) % views->mIncrement ||
			!Dx12SlotFromGpuHandle(views, source, binding.count - 1))
		return {};
	const auto slot = views->ReadSlot(Dx12SlotFromGpuHandle(views, source, binding.offset));
	if (slot.kind != DX12_VIEW_SRV || slot.dimension != D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE || !slot.offset)
		return {};
	upload.address = slot.offset;
	return Dx12RayRecording::VisibilityTable{heap, source, upload.address, 0, destination, ordinal, binding.count, binding.offset};
}

bool Dx12RayCall::BindMaterials(const Dx12RaySamples::RayUpload &upload, const SubmittedScenePin &scene) const
{
	using namespace Dx12Ray;
	const auto &hits = upload.desc.HitGroupTable;
	if (!layouts || !scene.material_scene || hits.StrideInBytes != hit_stride || hits.SizeInBytes > hit_table_limit)
		return false;

	auto *views = static_cast<Dx12DescriptorHeap*>(heap.Get());
	auto *device = views->mDevice->mOrig;
	std::map<UINT, std::map<UINT, const MaterialTexture*>> matches;
	for (UINT i = 0; i < views->mCount; ++i) {
		if (std::atomic_ref(views->mSlots[i].dimension).load(std::memory_order_relaxed) != D3D12_SRV_DIMENSION_TEXTURE2D)
			continue;
		const auto slot = views->ReadSlot(views->mSlots + i);
		const auto source = texture_id(slot);
		if (!source)
			continue;
		auto range = scene.textures.equal_range(source);
		for (auto it = range.first; it != range.second; ++it) {
			const auto &[part, texture] = it->second;
			if (texture_view(slot) == texture->source)
				matches[part].emplace(i, texture);
		}
	}
	if (matches.empty())
		return false;

	Edits edits(scene.inputs.objects.front().native->part_count);
	const UINT width = std::ranges::max_element(*layouts, {}, [](const auto &entry) { return entry.second.count; })->second.count;
	UINT used = 0;
	for (const auto &[part, textures] : matches) {
		// Assign each possible table to its first matching SRV. All overlapping
		// starts in that window can use the same private copy.
		UINT next = 0;
		DescriptorSnapshotBatch batch;
		for (auto it = textures.begin(); it != textures.end(); ++it) {
			batch.Next(views->mDevice);
			const UINT index = it->first;
			UINT first = index, end = index + 1;
			while (first > next && index - first + 1 < width && views->ReadSlot(views->mSlots + first - 1).kind == DX12_VIEW_SRV)
				--first;
			while (end < views->mCount && end - index < width && views->ReadSlot(views->mSlots + end).kind == DX12_VIEW_SRV)
				++end;
			next = index + 1;
			if (end - first > descriptor_limit - used)
				return false;
			const UINT64 source = views->mGpuStart + UINT64(first) * views->mIncrement;
			auto destination = hit_destination;
			destination.ptr += SIZE_T(used) * views->mIncrement;
			device->CopyDescriptorsSimple(end - first, destination, views->MirrorCpuHandle(source), views->mType);
			for (auto match = it; match != textures.end() && match->first < end; ++match) {
				auto dst = destination;
				dst.ptr += SIZE_T(match->first - first) * views->mIncrement;
				auto *view = match->second;
				const auto slot = views->ReadSlot(views->mSlots + match->first);
				if (texture_id(slot) != view->original || texture_view(slot) != view->source)
					return false;
				device->CreateShaderResourceView(view->resource.Get(), &view->view, dst);
			}
			for (const auto &[id, layout] : *layouts) {
				const UINT count = layout.count;
				if (!count || count > end - first)
					continue;
				const UINT start = next - (std::min)(next - first, count);
				for (UINT i = start; i <= index && i <= end - count; ++i) {
					if (edits[part].size() == HitRecord::max_variants)
						return false;
					const UINT64 handle = views->mGpuStart + UINT64(i) * views->mIncrement;
					edits[part].emplace_back(id, handle, hit_table.ptr + UINT64(used + i - first) * views->mIncrement);
				}
			}
			used += end - first;
		}
	}

	if (std::ranges::all_of(edits, [](const auto &slot) { return slot.empty(); }))
		return false;
	return BindEdits(upload, *scene.material_scene, edits);
}

bool Dx12RayCall::BindGeometry(const Dx12RaySamples::RayUpload &upload, const SubmittedScenePin &scene, UINT &paired) const
{
	using namespace Dx12Ray;
	const auto &hits = upload.desc.HitGroupTable;
	if (!draw_tables || !scene.draw_scene || hits.StrideInBytes != hit_stride || hits.SizeInBytes > hit_table_limit)
		return false;

	auto *views = static_cast<Dx12DescriptorHeap*>(heap.Get());
	auto *device = views->mDevice->mOrig;
	const UINT base = UINT((hit_table.ptr - views->mGpuStart) / views->mIncrement);
	UINT used = 0;
	Edits all;
	std::vector<UINT> counts;
	std::map<UINT64, std::vector<UINT>> indices;
	std::unordered_set<ID3D12Resource*> candidates;
	for (const auto &object : scene.inputs.objects) {
		const auto &input = object.native->first_geometry.indices;
		if (!indices.try_emplace(input.resource).second)
			continue;
		ID3D12Resource *resource;
		UINT64 offset;
		Dx12ResourceInfo info;
		if (Dx12FindBuffer(input.address, &resource, &offset) && !offset &&
				Dx12GetResourceInfo(resource, &info) && info.serial == input.resource)
			candidates.insert(resource);
	}
	// Aliasing can hide a resource in the VA index. Only filter the heap
	// by pointer when every requested serial has a confirmed address.
	const bool complete = candidates.size() == indices.size();
	auto *single = complete && candidates.size() == 1 ? *candidates.begin() : nullptr;
	UINT64 mask = 0;
	if (complete)
		for (auto *resource : candidates)
			mask |= Dx12DescriptorHeap::RawResourceBit(resource);
	constexpr UINT block = Dx12DescriptorHeap::raw_block_size;
	for (UINT start = 0; start < views->mCount; start += block) {
		if (mask && !(views->mRawBuffers[start / block].load(std::memory_order_acquire) & mask))
			continue;
		const UINT end = (std::min)(start + block, views->mCount);
		for (UINT i = start; i < end; ++i) {
			auto &slot = views->mSlots[i];
			if (single ? std::atomic_ref(slot.resource).load(std::memory_order_relaxed) != single :
					std::atomic_ref(slot.format).load(std::memory_order_relaxed) != DXGI_FORMAT_R32_TYPELESS)
				continue;
			const auto ib = views->ReadSlot(&slot);
			if (!ib.IsRawBuffer() || (complete && !candidates.contains(ib.resource)))
				continue;
			if (auto found = indices.find(Dx12ResourceSerial(ib.resource)); found != indices.end())
				found->second.push_back(i);
		}
	}
	for (size_t n = 0; n < scene.draw_levels.size(); ++n) {
		const auto &object = scene.inputs.objects[n];
		const auto &native = *object.native;
		const auto &input = native.first_geometry;
		const auto &materials = *object.parts.front().materials;
		const auto &[channel, uv] = *materials.coordinates.Channels().begin();
		const auto &level = *scene.draw_levels[n];
		const UINT slots = level.GeometryCount();
		const UINT draws = slots - native.part_count + 1;
		counts.push_back(slots);
		all.resize(all.size() + slots);
		auto edits = std::span(all).last(slots);
		DescriptorSnapshotBatch batch;
		for (UINT index : indices.at(input.indices.resource)) {
			batch.Next(views->mDevice);
			const auto ib = views->ReadSlot(views->mSlots + index);
			Dx12ResourceInfo info;
			if (!ib.IsRawBuffer() || UINT64(ib.size) * 4 < input.IndexBytes() || !Dx12GetResourceInfo(ib.resource, &info) ||
					info.serial != input.indices.resource || info.va != input.indices.address)
				continue;
			struct Window {
				UINT begin = UINT_MAX, end = 0;
				std::vector<const HitLayouts::value_type*> shaders;
			};
			std::map<std::tuple<UINT, UINT, UINT>, Window> windows;
			for (const auto &shader : *layouts) {
				const auto &layout = shader.second;
				if (!layout.attributes || index < layout.indices)
					continue;
				const UINT start = index - layout.indices;
				if (layout.count > views->mCount - start)
					continue;
				const auto records = std::views::iota(0u, layout.count) | std::views::transform([&](UINT i) {
					return views->ReadSlot(views->mSlots + start + i);
				});
				if (!std::ranges::all_of(records, [](const auto &view) { return view.kind == DX12_VIEW_SRV; }))
					continue;
				UINT positions = UINT_MAX, coordinates = UINT_MAX, alternate = UINT_MAX;
				bool ambiguous = false;
				for (UINT mask = layout.attributes; mask; mask &= mask - 1) {
					const UINT slot = std::countr_zero(mask);
					const auto &view = records[slot];
					if (!view.IsRawBuffer())
						continue;
					const UINT64 bytes = UINT64(view.size) * 4;
					if (bytes == UINT64(native.first_vertices) * input.stride && Dx12GetResourceInfo(view.resource, &info)) {
						const Range source{info.serial, info.va};
						if (source == input.vertices) {
							ambiguous |= positions != UINT_MAX;
							positions = slot;
						} else if (source == object.alternate_positions && (layout.streams & (1u << slot))) {
							ambiguous |= alternate != UINT_MAX;
							alternate = slot;
						}
					} else if (bytes == UINT64(native.first_vertices) * uv.stride && uv.stride != input.stride) {
						ambiguous |= coordinates != UINT_MAX;
						coordinates = slot;
					}
				}
				if (ambiguous || positions == UINT_MAX || coordinates == UINT_MAX)
					continue;
				// A selector can address either rotating stream. Both must use the
				// same vertex window as the private indices in this hit record.
				const UINT other = alternate != UINT_MAX && (layout.streams & (1u << positions)) ? start + alternate : UINT_MAX;
				auto &window = windows[{start + positions, start + coordinates, other}];
				window.begin = (std::min)(start, window.begin);
				window.end = (std::max)(start + layout.count, window.end);
				window.shaders.push_back(&shader);
			}
			// Tables with the same index and vertex descriptors can overlap.
			// Copy their union once per draw, retaining each shader's original start.
			for (const auto &[streams, window] : windows) {
				const auto [positions, coordinates, alternate] = streams;
				paired += alternate != UINT_MAX;
				const UINT count = window.end - window.begin;
				if (draws * count > draw_limit - used || edits.front().size() + window.shaders.size() > HitRecord::max_variants)
					return false;
				std::vector<HitTextureRange> textures;
				for (UINT i = window.begin; i < window.end; ++i) {
					const auto record = views->ReadSlot(views->mSlots + i);
					auto source = texture_id(record);
					auto column = materials.Columns().find(source);
					if (column != materials.Columns().end() && column->second.front().source == texture_view(record))
						textures.push_back({source, base + used + (i - window.begin), texture_view(record)});
				}
				const UINT64 source = views->mGpuStart + UINT64(window.begin) * views->mIncrement;
				for (UINT i = 0; i < draws; ++i) {
					const UINT slot = i ? slots - draws + i : 0;
					auto destination = hit_destination;
					destination.ptr += SIZE_T(used) * views->mIncrement;
					device->CopyDescriptorsSimple(count, destination, views->MirrorCpuHandle(source), views->mType);
					const UINT offset = base + used - window.begin;
					if (!level.WriteHitSurface(device, slot, channel, {views->mOrig, textures, 1,
							offset + coordinates, offset + positions, offset + index,
							alternate == UINT_MAX ? std::nullopt : std::optional(offset + alternate)}))
						return false;
					for (auto *shader : window.shaders) {
						const UINT64 shift = UINT64(index - shader->second.indices - window.begin) * views->mIncrement;
						edits[slot].emplace_back(shader->first, source + shift, hit_table.ptr + UINT64(used) * views->mIncrement + shift);
					}
					for (auto &texture : textures)
						texture.start += count;
					used += count;
				}
			}
		}
		if (edits.front().empty())
			return false;
	}
	return BindEdits(upload, *scene.draw_scene, all, counts);
}

bool Dx12RayCall::BindEdits(const Dx12RaySamples::RayUpload &upload, const Dx12Ray::PrivateScene &scene, const Edits &edits,
		std::span<const UINT> counts) const
{
	using namespace Dx12Ray;
	const auto slots = edits.size();
	std::vector<ShaderRecord> unchanged;
	for (const auto &[id, layout] : *layouts)
		unchanged.push_back({id, {}});
	std::vector<std::vector<ShaderRecord>> variants(slots);
	std::vector<HitRecord> geometry(slots, HitRecord{unchanged});
	for (size_t i = 0; i < slots; ++i) {
		if (edits[i].empty())
			continue;
		for (const auto &edit : edits[i])
			variants[i].push_back({edit.prefix, {&edit.binding, 1}});
		geometry[i].variants = variants[i];
	}
	std::vector<HitInstance> instances;
	if (counts.empty())
		instances.push_back({255, 0, geometry});
	else {
		auto remaining = std::span(geometry);
		for (UINT count : counts) {
			instances.push_back({255, 0, remaining.first(count)});
			remaining = remaining.subspan(count);
		}
	}
	HitTrace trace{255, 0, 1, instances};
	LocalBinding redirect{D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, table.ptr};
	return dispatch->BindHits(upload.desc, scene, {upload.prefix, {&redirect, 1}}, {&trace, 1});
}

static void sample_uploaded_fields(json &sample, const std::set<std::pair<UINT, UINT>> &fields,
		std::unordered_set<UINT64> &sampled, const Dx12DescriptorSlot &slot, UINT stride, const Dx12ResourceInfo &info,
		ID3D12CommandQueue *queue, UINT64 order)
{
	if (!info.va || info.placed || slot.offset >= info.desc.Width / stride || slot.size > info.desc.Width / stride - slot.offset)
		return;
	for (const auto &[element, field] : fields) {
		if (element >= slot.size || sampled.size() >= 2048)
			break;
		if (UINT64(field) + sizeof(UINT) > stride)
			continue;
		const UINT64 offset = (slot.offset + element) * stride + field;
		UINT value;
		if (!sampled.contains(info.va + offset) && Dx12UploadedWord(slot.resource, offset, queue, order, &value)) {
			sampled.insert(info.va + offset);
			sample["uploaded_selector_words"].push_back({info.serial, info.va + offset, value});
		}
	}
}

static void sample_local_heaps(Dx12RayRecording &record, ID3D12CommandQueue *queue, UINT64 order, UINT index)
{
	auto &samples = *record.samples;
	const auto id = record.id;
	std::map<ID3D12DescriptorHeap*, UINT> captured;
	std::map<ID3D12DescriptorHeap*, std::set<std::pair<UINT, UINT>>> structured;
	for (const auto &[call, owner] : samples.local_heaps)
		structured[owner.heap.Get()].insert_range(owner.structured_fields);
	constexpr UINT buffer_limit = 32768, texture_limit = 16384, cbv_limit = 16384, uav_limit = 8192;
	UINT buffers = 0, textures = 0, constants = 0;
	const bool meshes_enabled = dx12_track_ray_meshes;
	for (auto &[call, owner] : samples.local_heaps) {
		auto *heap = static_cast<Dx12DescriptorHeap*>(owner.heap.Get());
		auto [entry, first] = captured.emplace(heap, call);
		owner.owner = entry->second;
		owner.scenes.clear();
		json sample = {{"type", "sample"}, {"record", id}, {"ordinal", call}, {"order", order}, {"index", index},
			{"local_heap", entry->second}};
		if (first) {
			sample["hit_increment"] = heap->mIncrement;
			if (meshes_enabled) {
				sample["hit_start"] = heap->mGpuStart;
				sample["hit_count"] = heap->mCount;
				sample["hit_textures"] = json::array();
				sample["hit_cbvs"] = json::array();
			}
			UINT next = 0, budget = 512, uavs = 0;
			const auto &fields = structured.at(heap);
			std::unordered_set<UINT64> sampled;
			for (UINT i = 0; i < heap->mCount; ++i) {
				UINT16 buffer_stride = 0;
				const auto slot = heap->ReadSlot(heap->mSlots + i, &buffer_stride);
				if (slot.kind == DX12_VIEW_UAV) {
					if (slot.resource && ++uavs <= uav_limit)
						sample["uav_slots"].push_back({heap->mGpuStart + UINT64(i) * heap->mIncrement, Dx12ResourceSerial(slot.resource)});
					continue;
				}
				if (slot.kind == DX12_VIEW_SRV && slot.dimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE) {
					if (meshes_enabled && slot.offset && owner.scenes.size() < 512)
						owner.scenes.emplace(heap->mGpuStart + UINT64(i) * heap->mIncrement, slot.offset);
					next = (std::max)(next, i > 8 ? i - 8 : 0);
					for (; budget && next < heap->mCount && next < i + 32; ++next) {
						const auto nearby = heap->ReadSlot(heap->mSlots + next);
						if (nearby.kind != DX12_VIEW_SRV || (!nearby.resource &&
								nearby.dimension != D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE))
							continue;
						--budget;
						json view = {{"handle", heap->mGpuStart + UINT64(next) * heap->mIncrement}, {"kind", nearby.kind}};
						if (nearby.dimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE)
							view["address"] = nearby.offset;
						else
							view["resource"] = Dx12ResourceSerial(nearby.resource);
						sample["local_views"].push_back(std::move(view));
					}
					if (!budget)
						sample["partial_local_views"] = true;
					continue;
				}
				if (!meshes_enabled)
					continue;
				if (slot.kind == DX12_VIEW_CBV && slot.offset && slot.size) {
					if (constants++ < cbv_limit)
						sample["hit_cbvs"].push_back({i, slot.offset, slot.size});
					continue;
				}
				if (slot.kind != DX12_VIEW_SRV || !slot.resource)
					continue;
				if (slot.dimension == D3D12_SRV_DIMENSION_BUFFER) {
					if (buffers++ < buffer_limit) {
						Dx12ResourceInfo info;
						if (slot.format || !heap->mBufferStrides || !buffer_stride || !Dx12GetResourceInfo(slot.resource, &info)) {
							sample["hit_buffers"].push_back({i, Dx12ResourceSerial(slot.resource), slot.offset, slot.size, slot.format});
							continue;
						}
						const UINT stride = buffer_stride;
						sample["hit_buffers"].push_back({i, info.serial, slot.offset, slot.size, slot.format, stride, info.va});
						sample_uploaded_fields(sample, fields, sampled, slot, stride, info, queue, order);
					}
				} else {
					if (textures > texture_limit)
						continue;
					Dx12ResourceInfo info;
					if (Dx12GetResourceInfo(slot.resource, &info) && info.desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER &&
							textures++ < texture_limit) {
						if (slot.dimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
							auto view = texture_view(slot);
							sample["hit_textures"].push_back({i, info.serial, slot.dimension, view.format,
								view.mip, view.mips, view.clamp, view.mapping});
						} else {
							sample["hit_textures"].push_back({i, info.serial, slot.dimension, slot.format});
						}
					}
				}
			}
			if (uavs > uav_limit)
				sample["partial_uavs"] = true;
			if (buffers > buffer_limit)
				sample["partial_hit_buffers"] = true;
			if (textures > texture_limit)
				sample["partial_hit_textures"] = true;
			if (constants > cbv_limit)
				sample["partial_hit_cbvs"] = true;
		}
		owner.submitted.reset();
		if (owner.raygens && !owner.raygens->empty()) {
			auto args = std::ranges::find_if(samples.reads, [call](const auto &read) {
				return read.ordinal == call && read.kind == Dx12RaySamples::Kind::Arguments;
			});
			Dx12RaySamples::RayUpload upload{};
			const auto &rg = upload.desc.RayGenerationShaderRecord;
			if (args != samples.reads.end() && read_ray_upload(record, heap->mDevice, call, args->address, args->resource, upload)) {
				if (auto binding = raygen_binding(samples, call, identifier(upload.prefix.data()), upload.prefix.data(), UINT(upload.prefix.size()))) {
					upload.address = binding->address;
					owner.submitted = upload;
					sample["submitted_raygen"] = {{"address", upload.address}, {"table", binding->table}, {"record", rg.StartAddress}};
				}
			}
		}
		moved_selectors(sample, heap, owner.uploads);
		publish_event(sample);
	}
}

Dx12RayRecording::SceneCommands Dx12RayRecording::ResolveTables(ID3D12CommandQueue *queue, UINT64 order, UINT index, bool prefix,
		std::vector<IUnknown*> &pins)
{
	const bool capture = trace_enabled && Captured() && trace_bytes < trace_limit;
	// A recorded volatile table still needs its private descriptor on replay
	// after tracing is disabled or the diagnostic byte budget is exhausted.
	SceneCommands lists;
	auto &commands = lists.scene;
	UINT64 address = 0;
	UINT64 visibility_bytes = 0;
	json parts, layout;
	auto retain_scene = [&](const ComPtr<SubmittedScenePin> &prepared, UINT call) {
		if (capture) {
			const auto &objects = prepared->inputs.objects;
			for (const auto &object : objects) {
				auto *combined = prepared->Visibility().Combined();
				if (combined)
					layout.push_back(combined->GeometryCount());
				else if (objects.size() > 1)
					layout.push_back(object.native ? object.native->part_count : 1);
				else
					for (const auto &part : object.parts)
						layout.push_back(part.replacement ? part.replacement->bottom->GeometryCount() :
							1u);
				for (const auto &part : object.parts) {
					json item = {{"slot", part.slot}, {"mod", bool(part.replacement)}};
					if (objects.size() > 1)
						item["blas"] = object.bottom.address;
					if (const auto *bindings = combined ? combined->Materials(part.slot) : objects.size() > 1 ? part.materials.get() : nullptr) {
						for (const auto &[source, runs] : bindings->Columns()) {
							auto &column = item["materials"][std::to_string(source)];
							for (const auto &run : runs)
								column.push_back(run.replacement);
						}
					}
					parts.push_back(std::move(item));
				}
			}
		}
		if (!commands)
			return;
		visibility_bytes = prepared->bytes + prepared->hit_bytes;
		std::lock_guard lock(pending_lock);
		if (commands == prepared->recording.list.Get() && prepared->probe) {
			samples->material_ordinal = call;
			auto batches = prepared->probe->Batches();
			samples->material_batches.assign(batches.begin(), batches.end());
		}
		if (!prepared->draw_levels.empty()) {
			draw_history = {queue, UINT(dx12_frame), meshes.generation};
			for (size_t i = 0; i < prepared->draw_levels.size(); ++i)
				if (auto source = prepared->draw_levels[i]->UpdateSource())
					draw_history.levels.emplace(prepared->inputs.objects[i].bottom, std::move(source));
		}
		if (prepared->MasksComplete())
			visibility_cache = {queue, prepared};
		else
			visibility_cache = {};
	};
	const bool draw_tables = ray_call && ray_call->layouts && ray_call->draw_tables;
	const bool mods_enabled = G->fix_enabled && !dx12_mods_disabled;
	SubmittedScenePin *inline_scene = nullptr;
	if (late_visibility) {
		address = mods_enabled && !writes_changed ? late_visibility->replacement : 0;
		ComPtr<SubmittedScenePin> prepared;
		if (mods_enabled && !address && prefix && Complete() && first_frame == dx12_frame && ray_visibility) {
			auto *views = static_cast<Dx12DescriptorHeap*>(late_visibility->heap.Get());
			if (late_visibility->Matches())
				prepared = prepare_submission(views->mDevice, late_visibility->expected,
					{queue, order, index, late_visibility->ordinal}, meshes, samples.get(), commands, draw_tables);
			if (prepared)
				address = prepared->Visibility().Address();
		}
		if (!late_visibility->Resolve(address)) {
			if (prepared && commands && commands == prepared->draw_commands.Get()) {
				// The extension was recorded on a cached scene but will not be submitted.
				std::lock_guard lock(pending_lock);
				if (visibility_cache.pin == prepared)
					visibility_cache = {};
			}
			address = 0;
			commands = nullptr;
		} else if (prepared) {
			retain_scene(prepared, late_visibility->ordinal);
			inline_scene = prepared.Detach();
			pins.push_back(inline_scene);
		}
	}
	if (!Complete() || !dx12_track_rays || (!ray_raster && !ray_materials && trace_bytes >= trace_limit))
		return lists;
	if (!texture_copies.empty() && Dx12ShimQueueUnordered(queue))
		for (auto &[id, copy] : texture_copies)
			copy.reset();
	for (const auto &pass : raster_passes) {
		if (!capture && !pass.materials)
			continue;
		json sample;
		if (capture)
			sample = {{"type", "sample"}, {"record", id}, {"ordinal", pass.ordinal}, {"order", order}, {"index", index}};
		std::shared_ptr<Dx12Ray::HitMaterials> filtered;
		if (pass.heap) {
			if (capture)
				sample["native_textures"] = json::array();
			auto *heap = static_cast<Dx12DescriptorHeap*>(pass.heap.Get());
			auto exclude = [&](UINT64 resource) {
				if (resource && pass.materials) {
					if (!filtered)
						filtered = std::make_shared<Dx12Ray::HitMaterials>(*pass.materials);
					filtered->Exclude(resource);
				}
			};
			if (pass.materials && !texture_copies.empty())
				for (const auto &[source, runs] : pass.materials->Columns())
					for (const auto &run : runs)
						if (auto it = texture_copies.find(run.replacement); it != texture_copies.end() && !it->second) {
							exclude(source);
							break;
						}
			for (const auto &source : pass.sources) {
				const auto snapshot = heap->ReadSlot(source.descriptor);
				const auto submitted = texture_id(snapshot);
				if (!source.resource && !submitted)
					continue;
				const bool unchanged = submitted == source.resource && texture_view(snapshot) == source.view;
				if (!unchanged)
					exclude(source.resource);
				if (submitted != source.resource)
					exclude(submitted);
				if (!capture)
					continue;
				auto &sources = sample["native_textures"];
				sources.push_back({{"slot", source.slot}, {"resource", source.resource}, {"format", source.view.format},
					{"mip", source.view.mip}, {"mips", source.view.mips}, {"clamp", source.view.clamp},
					{"mapping", source.view.mapping}, {"unchanged", unchanged}});
				if (submitted != source.resource)
					sources.back()["submitted_resource"] = submitted;
			}
		}
		if (pass.materials) {
			auto &surface = std::get<Dx12Ray::Surface>(meshes.commands[pass.surface].command);
			surface.materials = filtered ? std::move(filtered) : pass.materials;
			if (!capture)
				continue;
			auto &sources = sample["material_sources"] = json::array();
			for (const auto &[source, runs] : surface.materials->Columns())
				sources.push_back(source);
			for (const auto &[channel, uv] : surface.materials->coordinates.Channels()) {
				const auto view = uv.BufferView();
				sample["hit_coordinates"].push_back({{"index", channel}, {"format", uv.format},
					{"stride", uv.stride}, {"offset", uv.offset}, {"address", uv.address},
					{"first_dword", view.FirstElement}, {"dwords", view.NumElements}});
			}
		}
		if (capture && (pass.materials || pass.heap))
			publish_event(sample);
	}
	if (capture && samples && !samples->local_heaps.empty())
		sample_local_heaps(*this, queue, order, index);
	if (mods_enabled && prefix && ray_materials && first_frame == dx12_frame) {
		auto submit = [&](Dx12DescriptorHeap *heap, UINT call, const Dx12RaySamples::RayUpload &upload,
				const VisibilityTable *table) {
			// A later inline query has already validated all writes up to its
			// ordinal. Reuse that build only for the same submitted TLAS.
			ComPtr<SubmittedScenePin> prepared;
			if (address) {
				if (!inline_scene || call >= late_visibility->ordinal || upload.address != inline_scene->inputs.top.result.address)
					return false;
			} else {
				prepared = prepare_submission(heap->mDevice, upload.address, {queue, order, index, call},
					meshes, samples.get(), commands, draw_tables);
				if (!prepared)
					return false;
				retain_scene(prepared, call);
			}
			auto *scene = prepared ? prepared.Get() : inline_scene;
			UINT64 hit_scene = 0;
			// Masking leaves every visible primitive and hit record unchanged.
			const bool masks_only = scene->inputs.objects.empty();
			const auto *target = scene->hit_scene.get();
			if (table && scene->scene && (masks_only ||
					(ray_call->independent_of_primitive_index && scene->scene->Combined())))
				target = scene->scene.get();
			UINT paired = 0;
			const bool geometry = table && ray_call->BindGeometry(upload, *scene, paired);
			const bool materials = table && !geometry && ray_call->BindMaterials(upload, *scene);
			if (geometry)
				target = scene->draw_scene.get();
			else if (materials)
				target = scene->material_scene.get();
			else if (table && !target && !scene->inputs.hidden_bottoms.empty()) {
				// Keep native hit records when an unrelated replacement cannot bind.
				target = scene->PrepareMasks(heap->mDevice->RayScene(), lists.masks);
				if (target)
					visibility_bytes = scene->bytes + scene->hit_bytes;
			}
			if (table && target && table->Resolve(target->Address())) {
				hit_scene = target->Address();
				if (geometry && samples) {
					samples->paired_streams += paired;
					samples->hit_objects += UINT(scene->inputs.objects.size());
					for (size_t i = 0; i < scene->draw_levels.size(); ++i)
						samples->hit_draws += scene->draw_levels[i]->GeometryCount() - scene->inputs.objects[i].native->part_count + 1;
				}
				if (!geometry && !materials)
					ray_call->dispatch->BindRaygen(upload.desc, upload.prefix, ray_call->table.ptr);
			} else if (geometry || materials) {
				ray_call->dispatch->Reset();
			}
			if (capture)
				publish_event({{"type", "sample"}, {"record", id}, {"ordinal", call}, {"order", order}, {"index", index},
					{"ray_scene_candidate", {{"build", {scene->inputs.build.order, scene->inputs.build.index,
						scene->inputs.build.ordinal}}, {"blas", masks_only ? scene->inputs.hidden_bottoms.front().address : scene->inputs.objects.front().bottom.address},
						{"tlas", scene->inputs.top.result.address}, {"private", scene->Visibility().Address()},
						{"hit_scene", hit_scene}, {"hit_materials", materials && hit_scene},
						{"hit_geometry", geometry && hit_scene},
						{"draw_updates", std::ranges::count_if(scene->draw_levels, [](const auto &level) { return level->IsUpdate(); })},
						{"bytes", visibility_bytes}, {"layout", layout}, {"parts", parts}}}});
			if (prepared)
				pins.push_back(prepared.Detach());
			return true;
		};
		bool resolved = false;
		if (ray_call) {
			Dx12RaySamples::RayUpload upload{};
			if (auto table = ray_call->Resolve(*this, upload))
				resolved = submit(static_cast<Dx12DescriptorHeap*>(table->heap.Get()), table->ordinal, upload, &*table);
		}
		if (!resolved && !address && capture && samples)
			for (const auto &[call, local] : samples->local_heaps)
				if (local.submitted && submit(static_cast<Dx12DescriptorHeap*>(local.heap.Get()), call, *local.submitted, nullptr))
					break;
	}
	if (!capture)
		return lists;
	for (auto it = volatile_srvs.begin(); it != volatile_srvs.end();) {
		const UINT call = it->ordinal;
		auto *heap = static_cast<Dx12DescriptorHeap*>(it->heap.Get());
		json slots = json::array();
		{
			do {
				const auto &range = *it++;
				for (UINT i = 0; i < range.slots.size(); ++i) {
					const auto slot = heap->ReadSlot(&range.slots[i]);
					if (slot.kind == DX12_VIEW_SRV && slot.dimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE)
						slots.push_back({{"param", range.param}, {"space", range.space}, {"reg", range.base + i},
							{"table", range.table}, {"index", range.offset + i}, {"address", slot.offset}});
				}
			} while (it != volatile_srvs.end() && it->ordinal == call);
		}
		json sample = {{"type", "sample"}, {"record", id}, {"ordinal", call}, {"order", order}, {"index", index},
			{"submitted_as", std::move(slots)}};
		if (address && call == late_visibility->ordinal) {
			sample["private_visibility_tlas"] = address;
			if (!parts.empty()) {
				sample["visibility_parts"] = std::move(parts);
				sample["visibility_layout"] = std::move(layout);
				sample["visibility_bytes"] = visibility_bytes;
			}
		}
		publish_event(sample);
	}
	return lists;
}

static Dx12Ray::SkinIndexCheck::Status check_indices(const std::shared_ptr<const Dx12Ray::SkinIndexCheck> &check, bool defer)
{
	using Status = Dx12Ray::SkinIndexCheck::Status;
	std::lock_guard lock(pending_lock);
	auto data = check->samples.lock();
	if (data && data->generation != check->generation)
		return Status::Replayed;
	if (check->status != Status::Pending)
		return check->status;
	if (!data || !data->pending)
		return Status::Replayed;
	const auto completed = data->readback->fence->GetCompletedValue();
	if (completed >= check->generation || check->generation == UINT64_MAX)
		check->Complete(*data, completed);
	else if (defer)
		data->deferred_checks.push_back(check);
	return check->status;
}

static void detect_skin(const Dx12RayRecording &record, const Dx12RayRecording::VertexFetch &fetch,
		Dx12Ray::Location draw, const Dx12Ray::RasterHistory::Part &entry, Dx12SkinDetections &detections)
{
	const auto &build = entry.indices->sections[entry.section].projection;
	if (!build.selection || build.selection->mod_enabled != false)
		return;
	auto matches = [&](const auto &request) { return request.projection.source == build.source; };
	const auto request = std::ranges::find_if(fetch.requests, matches);
	if (request == fetch.requests.end() || std::find_if(request + 1, fetch.requests.end(), matches) != fetch.requests.end() ||
			detections.owners.contains(request->owner))
		return;
	const auto &selected = request->projection.selection;
	if (!selected || selected->mod_enabled != false || selected->mesh != build.selection->mesh ||
			selected->draws != build.selection->draws || selected->mesh_scale != build.selection->mesh_scale)
		return;
	ID3D12Resource *resource;
	Dx12ResourceInfo info;
	UINT64 offset;
	Dx12BufferHash hash;
	const auto source = entry.source.start;
	if (Dx12FindBuffer(source.address, &resource, &offset) && Dx12GetResourceInfo(resource, &info) &&
			info.serial == source.resource && (!info.placed || Dx12UniquePlacement(info, source.address, entry.source.bytes)) &&
			Dx12FindBufferHash(resource, offset, &hash, draw.queue) && hash.bytes == entry.source.bytes &&
			(Dx12BufferDescHash(&hash, D3D11_BIND_VERTEX_BUFFER) == request->hash ||
			Dx12BufferDescHash(&hash, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE) == request->hash))
		detections.owners.emplace(request->owner, Dx12SkinDetections::Match{
			record.meshes.generation, fetch.recorded_present, record.id, draw, entry.indices, nullptr});
}

static void raster_binding(const Dx12RayRecording &record, const Dx12RayRecording::VertexFetch &fetch,
		Dx12Ray::Location draw, Dx12Ray::RasterHistory::Pair pair, bool can_bind, UINT frame, Dx12SkinDetections &detections, Dx12SkinBatch &skins)
{
	auto *diagnostic = fetch.diagnostic ? &fetch.diagnostic->binding : nullptr;
	auto reject = [&](const char *reason) {
		if (diagnostic && !diagnostic->reason)
			diagnostic->reason = reason;
		if (fetch.raster && record.samples && !record.samples->raster_rejection)
			record.samples->raster_rejection = reason;
		if (fetch.raster && record.Captured() && dx12_sample_rays)
			publish_event({{"type", "sample"}, {"record", record.id}, {"ordinal", draw.ordinal}, {"order", draw.order},
				{"index", draw.index}, {"raster_rejection", reason}});
	};
	if (!pair.current)
		return reject(pair.rejection ? pair.rejection : "history");
	const auto &entry = *pair.current;
	if (diagnostic) {
		diagnostic->build_order = entry.build.order;
		diagnostic->pose_frame = entry.recorded_frame;
		if (!can_bind)
			diagnostic->reason = "draw_frame";
	}
	if (fetch.native_vertices * 12 != entry.source.bytes)
		return reject("vertex_count");
	if (ray_registration && entry.indices && fetch.native_geometry && fetch.recorded_present == dx12_frame)
		detect_skin(record, fetch, draw, entry, detections);
	if (!fetch.indices_readable)
		return reject("index_state");
	const Dx12Ray::SkinRaster::SubmittedSection section{entry.section, entry.first, entry.vertices};
	auto bound_section = [&](UINT owner) {
		if (diagnostic) {
			diagnostic->bound = true;
			diagnostic->hidden = true;
			diagnostic->reason = nullptr;
		}
		pair.current->last_bound = frame;
		if (fetch.raster->detection_offset && record.samples && record.submissions == 1 && !detections.owners.contains(owner)) {
			auto check = std::make_shared<Dx12Ray::SkinIndexCheck>();
			check->samples = record.samples;
			check->generation = record.samples->generation;
			check->raster_decision = fetch.raster->detection_offset;
			detections.owners.emplace(owner, Dx12SkinDetections::Match{
				record.meshes.generation, UINT(dx12_frame), record.id, draw, std::move(check), nullptr});
		}
	};
	if (!entry.pose) {
		// An entirely skipped mesh has no vertices to skin. The native guard
		// still checks the submitted index range before suppressing its draw.
		if (can_bind && entry.hidden_override && fetch.raster && fetch.raster->enabled &&
				fetch.raster->override_source == entry.hidden_override) {
			for (const auto &request : fetch.requests) {
				if (request.projection.source == entry.hidden_override && request.projection.selection &&
						request.projection.selection->hidden && fetch.raster->raster->BindHidden(section))
					return bound_section(request.owner);
			}
		}
		return reject("pose");
	}
	auto matches = [&](const auto &request) {
		const auto &skin = *entry.pose->source;
		const auto &part = skin.sections[entry.section];
		const auto &selection = request.projection.selection;
		return request.hash == skin.hash && request.owner == skin.owner && request.first == part.first_group &&
			request.groups == part.groups && selection && selection->mesh &&
			selection->mesh_scale == entry.pose->sections[entry.section].scale && selection->mesh->files == skin.files;
	};
	const auto request = std::ranges::find_if(fetch.requests, matches);
	if (request == fetch.requests.end())
		return reject("selection");
	if (std::find_if(request + 1, fetch.requests.end(), matches) != fetch.requests.end())
		return reject("ambiguous_selection");
	const auto &selected = *request->projection.selection;
	const bool valid_view = !fetch.layout->xyz || (fetch.previous.resource && fetch.vertices == fetch.native_vertices);
	const bool eligible = can_bind && valid_view && fetch.raster && fetch.raster->enabled &&
		fetch.raster->override_source == request->projection.source && selected.mod_enabled == true && !fetch.constants.empty() &&
		fetch.raster->source == entry.pose->source->source && (!fetch.raster->pixel_count ||
		fetch.raster->materials == selected.materials);
	if (diagnostic && !eligible && !diagnostic->reason && fetch.raster) {
		if (!valid_view)
			diagnostic->reason = "previous_view";
		else if (fetch.raster->override_source != request->projection.source)
			diagnostic->reason = "override_changed";
		else if (selected.mod_enabled != true)
			diagnostic->reason = "mod_inactive";
		else if (fetch.constants.empty())
			diagnostic->reason = "missing_constants";
		else if (fetch.raster->source != entry.pose->source->source)
			diagnostic->reason = "source_changed";
		else
			diagnostic->reason = "material_selection";
	}
	if (selected.hidden != entry.pose->sections[entry.section].hidden ||
			!matches_draws(selected, entry.pose->source->parts[entry.section])) {
		if (!eligible)
			return reject("selection");
		if (selected.hidden && fetch.raster->raster->BindHidden(section))
			return bound_section(request->owner);
		auto updated = skins.Refresh(draw.queue, entry, request->projection);
		if (!updated) {
			if (diagnostic)
				diagnostic->reason = "refresh_failed";
			return reject("selection");
		}
		if (diagnostic)
			diagnostic->refreshed = true;
		pair.current->pose = std::move(updated);
		pair.current->build = draw;
	}
	const auto &pose = *entry.pose;
	const auto &skin = *pose.source;
	const auto &part = skin.sections[entry.section];
	const bool hidden = pose.sections[entry.section].hidden;
	if (!skin.parts[entry.section].indices && !hidden)
		return reject("indices");
	const auto *prior = pair.previous ? pair.previous->pose.get() : nullptr;
	const bool compatible = valid_view && prior && prior->source->source == skin.source &&
		prior->BaseSkin(pair.previous->section) == pose.BaseSkin(entry.section) &&
		prior->source->weights->Covers(*skin.weights, entry.section);
	std::optional<bool> bound;
	if (eligible) {
		bound = fetch.raster->raster->BindPose(skin.source->device->mOrig, pose.mesh.get(),
			compatible ? prior->mesh.get() : nullptr, skin.Attributes(), section);
		fetch.raster->full_attributes = skin.full_attributes;
		if (*bound)
			bound_section(skin.owner);
		if (diagnostic) {
			diagnostic->hidden = hidden;
			diagnostic->history = compatible;
			diagnostic->output_vertices = skin.weights->OutputCount();
			if (!*bound)
				diagnostic->reason = "pose_binding";
		}
	}
	if (!record.Captured() || !dx12_sample_rays)
		return;
	auto location = [](Dx12Ray::Location l) { return std::array{l.order, UINT64(l.index), UINT64(l.ordinal)}; };
	const auto indices = skin.weights->Indices();
	json bindings = {{"build", location(entry.build)}, {"slot", part.slot}, {"vb", pose.mesh->Positions().BufferLocation},
		{"ib", indices.BufferLocation}, {"ib_bytes", indices.SizeInBytes}};
	if (entry.recorded_frame != fetch.recorded_frame) {
		bindings["pose_frame"] = entry.recorded_frame;
		bindings["draw_frame"] = fetch.recorded_frame;
	}
	if (hidden)
		bindings["hidden"] = true;
	for (const auto &run : skin.weights->Runs(entry.section))
		bindings["runs"].push_back({run.first, run.count});
	if (auto vectors = pose.mesh->Vectors(); vectors.BufferLocation && fetch.pair)
		bindings["vectors"] = vectors.BufferLocation;
	const auto &attributes = skin.Attributes();
	if (const auto &channels = attributes.channels; channels && fetch.channels)
		bindings["channels"] = {channels->stream.view.BufferLocation, channels->stream.view.StrideInBytes, channels->format};
	if (const auto &colors = attributes.rgba8; colors && fetch.masked)
		bindings["colors"] = colors->view.BufferLocation;
	if (!fetch.constants.empty() && pose.mesh->Vectors().BufferLocation) {
		const UINT vertices = pose.mesh->Positions().SizeInBytes / 12;
		const auto format = Dx12Ray::RasterFormat::From(attributes, vertices);
		if (auto layout = Dx12Ray::RasterLayout::Resolve(*fetch.layout, format, vertices, fetch.cb_bytes)) {
			auto words = fetch.constants;
			for (auto [word, value] : std::span(layout->fields, layout->count))
				words[word] = value;
			bindings["constants"] = std::move(words);
		}
	}
	if (compatible) {
		bindings["previous"] = location(pair.previous->build);
		bindings["previous_vb"] = prior->mesh->Positions().BufferLocation;
	}
	if (bound) {
		bindings["raster_bound"] = *bound;
		if (*bound && !hidden) {
			bindings["base_skin"] = pose.BaseSkin(entry.section);
			if (fetch.layout->xyz)
				bindings["current_as_previous"] = !compatible;
		}
	}
	publish_event({{"type", "sample"}, {"record", record.id}, {"ordinal", draw.ordinal}, {"order", draw.order},
		{"index", draw.index}, {"projected_raster", std::move(bindings)}});
}

static std::array<Dx12SkinDetections, in_flight_scenes> pending_detections;

static bool registration_enabled(Dx12Device *device)
{
	if (!dx12_ray_session || !ray_registration || !G->fix_enabled || !dx12_shim ||
			dx12_shim->device != device->mOrig || dx12_mods_disabled || !G->gConfigInitialized)
		return false;
	const auto enabled = command_list_globals.find(L"$\\wwmiv1\\enable_mods");
	return enabled != command_list_globals.end() && enabled->second.fval;
}

void Dx12SkinDetections::Submit(Dx12Device *device)
{
	ShimGuard guard;
	if (!registration_enabled(device))
		return;
	for (auto &[owner, match] : owners)
		if (match.generation == config_generation && match.frame == dx12_frame) {
			match.device = device;
			pending_detections.front().owners.insert_or_assign(owner, std::move(match));
		}
}

static void apply_detections(Dx12Device *device, UINT age)
{
	using Status = Dx12Ray::SkinIndexCheck::Status;
	for (auto &[owner, match] : pending_detections[age].owners) {
		if (match.device != device || match.generation != config_generation || match.frame + age != dx12_frame)
			continue;
		auto it = G->dx12_skin_registrations.find(owner);
		if (it == G->dx12_skin_registrations.end())
			continue;
		auto *marker = it->second.detected;
		const bool active = match.indices->raster_decision.has_value();
		if (bool(it->second.enabled->fval) == active && !marker->fval) {
			json event;
			const bool report = !active && trace_enabled && trace_bytes < trace_limit;
			if (report) {
				event = {{"type", "skin_detection"}, {"owner", owner}, {"frame", match.frame}, {"record", match.record},
					{"order", match.draw.order}, {"index", match.draw.index}, {"ordinal", match.draw.ordinal}};
				if (age)
					event["present_frame"] = UINT(dx12_frame);
			}
			switch (check_indices(match.indices, !age)) {
			case Status::Pending:
				if (age + 1 < pending_detections.size()) {
					pending_detections[age + 1].owners.emplace(owner, std::move(match));
					continue;
				}
				event["rejected"] = "indices_pending";
				break;
			case Status::Replayed:
				event["rejected"] = "indices_replayed";
				break;
			case Status::Unavailable:
				event["rejected"] = "indices_unavailable";
				break;
			case Status::OutsideWindow:
				event["rejected"] = "indices_outside_window";
				break;
			case Status::Verified:
				LogVariableWrite(&marker->fval);
				marker->fval = 1;
				break;
			}
			if (report)
				publish_event(event);
		}
	}
}

void Dx12ApplySkinDetections(Dx12Device *device)
{
	if (std::ranges::all_of(pending_detections, [](const auto &batch) { return batch.owners.empty(); }))
		return;
	const bool enabled = registration_enabled(device);
	// Drain older checks before moving a pending owner into the next age bucket.
	for (UINT age = UINT(pending_detections.size()); age-- > 0;) {
		if (enabled)
			apply_detections(device, age);
		pending_detections[age].owners.clear();
	}
}

void Dx12RayRecording::ResolveRaster(Dx12Device *device, Dx12Ray::Location location, Dx12SkinDetections &detections, Dx12SkinBatch &skins) const
{
	using namespace Dx12Ray;
	if (!id || (meshes.commands.empty() && !writes_changed) || (!track_skin_cache() && !dx12_sample_rays && vertex_fetches.empty()))
		return;
	Profiling::Spike::Scope spike(Profiling::Spike::DX12_RASTER_RESOLVE);
	std::lock_guard lock(pending_lock);
	if (cache_builds.empty() && !raster_history.contains(device) &&
			std::ranges::none_of(vertex_fetches, &VertexFetch::raster))
		return;
	auto &history = raster_history[device];
	const UINT config = Complete() && dx12_track_ray_commands && dx12_track_ray_meshes && meshes.generation == config_generation ?
		meshes.generation : 0;
	const UINT frame = G->frame_no;
	if (!history.Begin(frame, config, location.order))
		return;
	auto build = cache_builds.begin();
	auto fetch = vertex_fetches.begin();
	auto positions = position_writes.begin();
	for (const auto &[ordinal, command] : meshes.commands) {
		location.ordinal = ordinal;
		if (std::holds_alternative<Invalidate>(command)) {
			history.Advance(frame, 0);
			history.Begin(frame, config, location.order);
			continue;
		}
		if (const auto *write = std::get_if<Write>(&command)) {
			while (positions != position_writes.end() && cache_dispatches[positions->dispatch].ordinal < ordinal)
				++positions;
			if (positions != position_writes.end() && cache_dispatches[positions->dispatch].ordinal == ordinal &&
					positions->output.resource == write->resource)
				history.Apply({write->resource, write->dispatch, positions->output.address + UINT64(positions->first) * 12,
					UINT64(positions->count) * 12});
			else
				history.Apply(*write);
		} else if (build != cache_builds.end() && build->ordinal == ordinal && std::holds_alternative<Bottom>(command)) {
			const auto &candidate = *build++;
			if (candidate.windows.empty())
				continue;
			auto pose = candidate.pose.lock();
			const bool detect = ray_registration && samples;
			if (!pose && !detect && !ray_raster)
				continue;
			const auto source = cache_dispatches[candidate.writers.front()].source;
			const UINT width = Dx12IndexWidth(candidate.indices.Format);
			const BufferSpan indices{{candidate.index_resource, candidate.indices.BufferLocation}, candidate.indices.SizeInBytes};
			std::shared_ptr<SkinIndexCheck> check;
			if (detect) {
				check = std::make_shared<SkinIndexCheck>();
				check->samples = samples;
				check->generation = samples->generation;
				check->sections.reserve(candidate.sections.size());
			}
			for (UINT i = 0; i < candidate.sections.size(); ++i) {
				const auto &section = candidate.sections[i];
				const auto &window = candidate.windows[i];
				if (check)
					check->sections.push_back({candidate.index_reads[i], window.first_vertex, window.vertex_count,
						candidate.projections.at(section.slot)});
				const auto address = candidate.indices.BufferLocation + UINT64(section.first_index) * width;
				Geometry key{section.output, {candidate.index_resource, address}, 12, width, section.indices};
				const auto &projection = candidate.projections.at(section.slot);
				const auto *hidden = !pose && projection.selection && projection.selection->hidden ? projection.source : nullptr;
				history.Insert({key, {source, window.positions.SizeInBytes}, indices,
					window.first_vertex, window.vertex_count, i, location, pose, check, candidate.recorded_frame, submissions != 1, {}, hidden});
			}
		} else if (const auto *surface = std::get_if<Surface>(&command)) {
			while (fetch != vertex_fetches.end() && fetch->ordinal < ordinal)
				++fetch;
			if (fetch != vertex_fetches.end() && fetch->ordinal == ordinal && !fetch->requests.empty()) {
				const bool delayed = submissions == 1 && frame - fetch->recorded_frame == 1;
				const bool can_bind = fetch->recorded_frame == frame || delayed;
				auto pair = history.Resolve(location, surface->original, fetch->previous,
					delayed ? std::optional(fetch->recorded_frame) : std::nullopt);
				if (!pair.current && fetch->raster && samples && !samples->raster_rejection && trace_enabled && trace_bytes < trace_limit) {
					const auto &key = surface->original;
					publish_event({{"type", "raster_miss"}, {"frame", frame}, {"order", location.order}, {"index", location.index},
						{"ordinal", ordinal}, {"record", id}, {"recorded_frame", fetch->recorded_frame}, {"submissions", submissions},
						{"vb_id", key.vertices.resource}, {"vb", key.vertices.address}, {"vertices", fetch->native_vertices},
						{"ib_id", key.indices.resource}, {"ib", key.indices.address}, {"count", key.count},
						{"previous_id", fetch->previous.resource}, {"previous", fetch->previous.address}});
				}
				raster_binding(*this, *fetch, location, pair, can_bind, frame, detections, skins);
			}
		}
	}
}

static void record_diagnostics(const Dx12RayRecording &record, UINT64 order, UINT index)
{
	Dx12RasterLog::Batch batch{record.meshes.generation, UINT(dx12_frame), index, order, record.id,
		mesh_bytes.load(), pose_budget.load()};
	for (const auto &build : record.cache_builds) {
		const auto *failure = build.failure;
		if (!failure && build.pose.expired())
			failure = !build.skin ? "projection_unavailable" : "pose_unavailable";
		batch.builds.push_back({build.ordinal, build.owner, build.hash, UINT(build.writers.size()),
			UINT(build.sections.size()), UINT(build.windows.size()), build.skin ? build.skin->weights->OutputCount() : 0,
			build.pose_budget, failure});
	}
	batch.draws = record.native_unmatched;
	bool readback = false;
	for (const auto &fetch : record.vertex_fetches) {
		if (!fetch.diagnostic)
			continue;
		auto &draw = batch.draws.emplace_back(*fetch.diagnostic);
		draw.previous = fetch.previous.resource;
		draw.prepared = fetch.raster != nullptr;
		if (!draw.fallback)
			draw.fallback = fetch.raster_fallback;
		readback |= draw.prepared && draw.decision.has_value();
		if (fetch.raster) {
			const auto &pin = *fetch.raster;
			for (const auto &group : pin.groups)
				for (const auto &texture : group.textures)
					if (texture.diagnostic_index != UINT_MAX)
						draw.textures[texture.diagnostic_index].status = !texture.applied ? "stale_view" :
							texture.replacement ? "applied" : "cleared";
		}
		for (const auto &request : fetch.requests) {
			const auto &selection = request.projection.selection;
			draw.candidates.push_back({uintptr_t(request.projection.source), request.owner, request.hash,
				request.first, request.groups, selection ? selection->mod_enabled : std::nullopt});
			if (!selection || draw.source != uintptr_t(request.projection.source))
				continue;
			draw.run_count = UINT(selection->draws.size());
			for (const auto &run : std::span(selection->draws).first((std::min)(draw.run_count, 64u)))
				draw.runs.push_back({run.count, run.start, run.base_vertex});
			draw.material_count = UINT(selection->materials.size());
			const auto materials = std::span(selection->materials).first((std::min)(draw.material_count, 64u));
			draw.materials.assign(materials.begin(), materials.end());
		}
	}
	if (batch.draws.empty() && batch.builds.empty())
		return;
	Dx12RasterLog::Capture::Submitted(batch);
	if (readback && record.samples && record.samples->generation != UINT64_MAX)
		record.samples->diagnostics = std::move(batch);
	else
		Dx12RasterLog::Write(std::move(batch));
}

void Dx12RayRecording::Submit(Dx12GraphicsCommandList *list, ID3D12CommandQueue *queue, UINT64 order, UINT index, INT64 submitted)
{
	if (samples || writes_changed || !meshes.commands.empty() || !geometry_changes.empty() || !native_unmatched.empty()) {
		std::lock_guard lock(pending_lock);
		if (!geometry_changes.empty()) {
			auto layouts = list->mDevice->mRayGeometry.Submit(geometry_changes, {queue, order, index, 0},
				geometry_generation == config_generation && dx12_track_rays ? geometry_generation : 0);
			if (samples) {
				// The resources may retire before the deferred readback is collected.
				for (auto &[ordinal, builds] : layouts)
					std::erase_if(builds, [](auto &build) { return Dx12BufferSerial(build.bottom.address) != build.bottom.resource; });
				samples->layouts = std::move(layouts);
			}
		}
		if (!id)
			return;
		if (Dx12RasterLog::enabled && (!vertex_fetches.empty() || !cache_builds.empty() || !native_unmatched.empty()))
			record_diagnostics(*this, order, index);
		auto scenes = list->mDevice->mRayHistory.Submit(meshes, {queue, order, index, 0}, dx12_frame,
			!Complete() || !dx12_track_scene ? 0 : UINT(config_generation));
		if (samples) {
			samples->scenes = std::move(scenes);
			samples->record = Captured() ? id : 0;
			samples->submitted_frame = dx12_frame;
			samples->order = order;
			samples->index = index;
			if (samples->generation != UINT64_MAX && FAILED(queue->Signal(samples->readback->fence.Get(), samples->generation))) {
				samples->generation = UINT64_MAX;
				finish_diagnostics(*samples, false);
			}
			if (!samples->pending) {
				pending.push_back(samples);
				samples->pending = true;
			}
		}
	}
	if (!trace_enabled || trace_bytes >= trace_limit)
		return;
	if (!Captured()) {
		for (const auto &build : cache_builds)
			if (build.writers.size() != build.sections.size() || build.windows.empty() || build.pose.expired())
				publish_event({{"type", "skin_build"}, {"frame", UINT(dx12_frame)}, {"order", order}, {"index", index},
					{"owner", build.owner}, {"writers", build.writers.size()}, {"sections", build.sections.size()},
					{"windows", build.windows.size()}, {"pose", !build.pose.expired()}});
		std::map<std::string, UINT> reasons;
		json examples;
		for (const auto &fetch : vertex_fetches) {
			if (fetch.raster || fetch.requests.empty())
				continue;
			if (++reasons[fetch.raster_fallback] != 1)
				continue;
			auto &example = examples[fetch.raster_fallback];
			example["ordinal"] = fetch.ordinal;
			for (const auto &request : fetch.requests)
				example["candidates"].push_back({{"owner", request.owner}, {"hash", request.hash},
					{"first", request.first}, {"count", request.groups}});
		}
		if (!reasons.empty())
			publish_event({{"type", "raster_fallback"}, {"frame", UINT(dx12_frame)}, {"order", order},
				{"index", index}, {"reasons", reasons}, {"examples", std::move(examples)}});
		return;
	}
	if (!published) {
		publish(events);
		published = true;
		std::string().swap(events);
	}
	const UINT generation = config_generation;
	LARGE_INTEGER frequency;
	QueryPerformanceFrequency(&frequency);
	publish_event({{"type", "submit"}, {"record", id}, {"queue", uintptr_t(queue)}, {"order", order},
		{"close_qpc", closed.QuadPart}, {"execute_qpc", submitted}, {"qpc_frequency", frequency.QuadPart},
		{"index", index}, {"list", uintptr_t(list)}, {"reset", list->mResets}, {"device", uintptr_t(list->mDevice)},
		{"frame", UINT(dx12_frame)}, {"generation", meshes.generation == generation ? generation : 0}, {"dropped", dropped}});
}

void Dx12RayFramePresented(Dx12Device *device)
{
	const bool submitted = dxr_submitted.exchange(false, std::memory_order_relaxed);
	bool deactivate = false;
	if (submitted || dx12_ray_session) {
		std::lock_guard lock(index_lock);
		const bool activate = automatic && submitted && !dx12_ray_session && dx12_track_rays;
		if (submitted)
			last_ray_frame = dx12_frame - 1;
		if (automatic && dx12_track_rays) {
			if (submitted)
				idle_frames = 0;
			else if (idle_frames < idle_limit)
				deactivate = ++idle_frames == idle_limit;
		}
		if (deactivate) {
			// Invalidate recorded matches without releasing the pins of outstanding submissions.
			dx12_ray_session = 0;
			++config_generation;
		}
		if (deactivate || (ray_visibility && dx12_frame - last_ray_frame.load(std::memory_order_relaxed) == 3))
			packed_draws.clear();
		if (deactivate || (trace_enabled && dx12_frame % 300 == 2))
			pending_indices.clear();
		if (activate || deactivate || (trace_enabled && dx12_ray_session))
			sampling(trace_enabled && dx12_frame % 300 < 2, activate || dx12_ray_session != 0);
		if (capture_frames && (activate || deactivate))
			Dx12RasterLog::Capture::SetSession(activate ? config_generation.load() : 0);
		if (activate)
			dx12_ray_session = config_generation.load();
	}

	std::lock_guard lock(pending_lock);
	if (deactivate) {
		device->mRayHistory = {};
		device->mRayGeometry = {};
		device->mRayPool.store({});
	}
	if (draw_history.queue && (UINT(dx12_frame) - draw_history.frame > 1 || draw_history.generation != config_generation))
		draw_history = {};
	visibility_cache = {};
	for (auto &[owner, history] : raster_history)
		history.Advance(G->frame_no, dx12_track_ray_commands && dx12_track_ray_meshes ? UINT(config_generation) : 0);
	std::erase_if(raster_history, [](const auto &entry) { return entry.second.Empty(); });
	std::erase_if(pending, [](auto &samples) { return collect(*samples); });
}
