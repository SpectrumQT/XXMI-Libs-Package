#include "RayScene.h"
#include "IndexBuffer.h"
#include "PipelineRegistry.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <set>
#include "RayInstanceShader.h"
#include "RayGeometryCopyShader.h"
#include "RayIndexBoundsShader.h"
#include "RayDispatchShader.h"
#include "RaySkinShader.h"
#include "RayTablesShader.h"
#include "RayMaterialShader.h"
#include "RayMaterialUintShader.h"

namespace Dx12Ray {

static bool allocate(ID3D12Device5 *device, UINT64 &budget, Microsoft::WRL::ComPtr<ID3D12Resource> &resource,
		UINT64 bytes, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
{
	if (!bytes || bytes > budget)
		return false;
	const bool upload = state == D3D12_RESOURCE_STATE_GENERIC_READ;
	D3D12_HEAP_PROPERTIES heap = {};
	heap.Type = upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_DEFAULT;
	D3D12_RESOURCE_DESC buffer = {};
	buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	buffer.Width = bytes;
	buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
	buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	buffer.Flags = upload ? D3D12_RESOURCE_FLAG_NONE : flags;
	auto size = device->GetResourceAllocationInfo(0, 1, &buffer).SizeInBytes;
	if (size == UINT64_MAX || size > budget)
		return false;
	if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, state,
			nullptr, IID_PPV_ARGS(&resource))))
		return false;
	budget -= size;
	return true;
}

void ScenePool::Recycle(Buffer buffer)
{
	constexpr UINT64 limit = 64ull << 20;
	if (buffer.charge > limit)
		return;
	// Release driver objects outside the pool lock. Equal keys keep insertion
	// order, so the oldest entry for a key is also its first map entry.
	std::list<Buffer> evicted;
	std::lock_guard guard(lock);
	while (bytes > limit - buffer.charge) {
		auto first = idle.begin();
		bytes -= first->charge;
		free.erase(free.lower_bound(first->key));
		evicted.splice(evicted.end(), idle, first);
	}
	bytes += buffer.charge;
	auto last = idle.insert(idle.end(), std::move(buffer));
	free.emplace(last->key, last);
}

static bool acquire(const SceneDevice &context, UINT64 &budget, std::shared_ptr<ID3D12Resource> &resource,
		UINT64 bytes, D3D12_RESOURCE_STATES state, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
{
	// Varying instance counts can change several buffer lengths on each build.
	// Use the full allocation granule, keeping copy lengths and views logical.
	constexpr UINT64 mask = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1;
	if (!bytes || bytes > budget || bytes > UINT64_MAX - mask)
		return false;
	const UINT64 capacity = context.pool ? (bytes + mask) & ~mask : bytes;
	const ScenePool::Key key{state, flags, capacity};
	ScenePool::Buffer buffer{key};
	if (context.pool) {
		std::lock_guard guard(context.pool->lock);
		auto &free = context.pool->free;
		auto it = free.lower_bound(key);
		if (it != free.end() && it->first == key) {
			if (it->second->charge > budget)
				return false;
			buffer = std::move(*it->second);
			context.pool->idle.erase(it->second);
			free.erase(it);
			context.pool->bytes -= buffer.charge;
			budget -= buffer.charge;
		}
	}
	if (!buffer.resource) {
		const UINT64 before = budget;
		if (!allocate(context.device, budget, buffer.resource, capacity, state, flags))
			return false;
		buffer.charge = before - budget;
	}
	// All recorded lists, submitted work and dependent scenes share the lease.
	// Recycle only after the last pin retires, never based on frame age.
	resource.reset(buffer.resource.Detach(), [owner = std::weak_ptr(context.pool), key = buffer.key, charge = buffer.charge](ID3D12Resource *ptr) {
		Microsoft::WRL::ComPtr<ID3D12Resource> retired;
		retired.Attach(ptr);
		if (auto pool = owner.lock())
			pool->Recycle({key, std::move(retired), charge});
	});
	return true;
}

// Exclude the ABI padding after Depth and append a fixed compute dispatch.
static constexpr UINT dispatch_offset = offsetof(D3D12_DISPATCH_RAYS_DESC, Depth) + sizeof(UINT);
static_assert(offsetof(D3D12_DISPATCH_RAYS_DESC, HitGroupTable) == 40 && dispatch_offset == 100);

static constexpr UINT table_command_size = dispatch_offset + sizeof(D3D12_DISPATCH_ARGUMENTS);

static constexpr UINT layout_words = 15;
static constexpr UINT submission_bytes = layout_words * sizeof(UINT) + sizeof(UINT64) + sizeof(D3D12_DISPATCH_ARGUMENTS);

static bool create_table_signature(ID3D12Device5 *device, ID3D12RootSignature *root,
		Microsoft::WRL::ComPtr<ID3D12CommandSignature> &signature, bool bind_scene = false)
{
	D3D12_INDIRECT_ARGUMENT_DESC actions[7] = {};
	actions[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
	actions[0].ShaderResourceView.RootParameterIndex = 0;
	actions[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
	actions[1].Constant = {1, 0, 8};
	actions[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
	actions[2].ShaderResourceView.RootParameterIndex = 2;
	actions[3].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
	actions[3].Constant = {3, 0, 13};
	UINT count = 4;
	if (bind_scene) {
		actions[count].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
		actions[count++].Constant = {4, 0, layout_words};
		actions[count].Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
		actions[count++].ShaderResourceView.RootParameterIndex = 7;
	}
	actions[count++].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
	D3D12_COMMAND_SIGNATURE_DESC sig = {bind_scene ? dispatch_offset + submission_bytes : table_command_size, count, actions};
	return SUCCEEDED(device->CreateCommandSignature(&sig, root, IID_PPV_ARGS(&signature)));
}

std::unique_ptr<IndirectTables> IndirectTables::Create(ID3D12Device5 *device, UINT bytes, UINT64 &budget)
{
	std::unique_ptr<IndirectTables> tables(new IndirectTables(bytes));
	if (FAILED(device->CreateRootSignature(0, ray_tables_shader, sizeof(ray_tables_shader),
			IID_PPV_ARGS(&tables->root))))
		return {};
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
	desc.pRootSignature = tables->root.Get();
	desc.CS = {ray_tables_shader, sizeof(ray_tables_shader)};
	if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&tables->pipeline))) ||
			!create_table_signature(device, tables->root.Get(), tables->signature) ||
			!allocate(device, budget, tables->commands, table_command_size, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE) ||
			!allocate(device, budget, tables->grid, sizeof(D3D12_DISPATCH_ARGUMENTS), D3D12_RESOURCE_STATE_GENERIC_READ) ||
			!allocate(device, budget, tables->output, bytes, D3D12_RESOURCE_STATE_COMMON))
		return {};
	D3D12_DISPATCH_ARGUMENTS groups = {(bytes + 511) / 512, 1, 1};
	D3D12_RANGE empty = {};
	void *data;
	if (FAILED(tables->grid->Map(0, &empty, &data)))
		return {};
	memcpy(data, &groups, sizeof(groups));
	tables->grid->Unmap(0, nullptr);
	return tables;
}

void IndirectTables::Record(ID3D12GraphicsCommandList *list, ID3D12Resource *arguments, UINT64 offset,
		ID3D12Resource *readback, UINT64 destination) const
{
	D3D12_RESOURCE_BARRIER barriers[2] = {};
	auto transition = [&](D3D12_RESOURCE_STATES command_state, D3D12_RESOURCE_STATES output_state) {
		barriers[0].Transition = {commands.Get(), 0, barriers[0].Transition.StateAfter, command_state};
		barriers[1].Transition = {output.Get(), 0, barriers[1].Transition.StateAfter, output_state};
		list->ResourceBarrier(2, barriers);
	};
	transition(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	list->CopyBufferRegion(commands.Get(), 0, arguments, offset, dispatch_offset);
	list->CopyBufferRegion(commands.Get(), dispatch_offset, grid.Get(), 0, sizeof(D3D12_DISPATCH_ARGUMENTS));
	barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
	barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
	list->ResourceBarrier(1, barriers);
	list->SetComputeRootSignature(root.Get());
	list->SetPipelineState(pipeline.Get());
	list->SetComputeRootUnorderedAccessView(4, output->GetGPUVirtualAddress());
	list->SetComputeRoot32BitConstant(5, bytes - D3D12_RAYTRACING_MAX_SHADER_RECORD_STRIDE, 0);
	list->ExecuteIndirect(signature.Get(), 1, commands.Get(), 0, nullptr, 0);
	transition(D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
	list->CopyBufferRegion(readback, destination, output.Get(), 0, bytes);
	barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
	barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
	list->ResourceBarrier(1, barriers + 1);
}

struct GeometryCopyProgram {
	Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
	Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline;
};

std::unique_ptr<GeometrySnapshot> GeometrySnapshot::Capture(const SceneDevice &context, ID3D12GraphicsCommandList *list,
		std::span<const D3D12_RAYTRACING_GEOMETRY_DESC> original,
		std::span<const Triangle> triangles, UINT64 &budget)
{
	if (original.empty() || original.size() != triangles.size())
		return {};
	auto result = std::unique_ptr<GeometrySnapshot>(new GeometrySnapshot);
	result->geometry.assign(original.begin(), original.end());
	struct Input {
		Range source;
		UINT64 bytes;
		UINT64 *address;
	};
	std::vector<Input> inputs;
	inputs.reserve(2 * triangles.size());
	for (const auto &[part, slot] : triangles) {
		auto &tri = result->geometry.at(slot).Triangles;
		inputs.push_back({part.vertices, part.PositionBytes(tri.VertexCount), &tri.VertexBuffer.StartAddress});
		inputs.push_back({part.indices, part.IndexBytes(), &tri.IndexBuffer});
	}
	std::ranges::sort(inputs, {}, &Input::source);
	struct Copy {
		UINT64 source, end, offset;
	};
	std::vector<Copy> copies;
	UINT64 bytes = 0, resource = 0;
	for (const auto &input : inputs) {
		const auto [serial, address] = input.source;
		const UINT64 first = address & ~3ull, end = (address + input.bytes + 3) & ~3ull;
		if (copies.empty() || serial != resource || first > copies.back().end) {
			resource = serial;
			copies.push_back({first, end, (bytes + 15) & ~15ull});
		}
		auto &copy = copies.back();
		copy.end = (std::max)(copy.end, end);
		*input.address = copy.offset + (address - copy.source);
		bytes = copy.offset + (copy.end - copy.source);
		if (bytes > budget || bytes > UINT_MAX)
			return {};
	}
	auto &program = result->program;
	if (context.pool) {
		std::lock_guard guard(context.pool->lock);
		program = context.pool->geometry_copy;
	}
	if (!program) {
		auto *device = context.device;
		auto copy = std::make_shared<GeometryCopyProgram>();
		if (FAILED(device->CreateRootSignature(0, ray_geometry_copy_shader, sizeof(ray_geometry_copy_shader),
				IID_PPV_ARGS(&copy->root))))
			return {};
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
		desc.pRootSignature = copy->root.Get();
		desc.CS = {ray_geometry_copy_shader, sizeof(ray_geometry_copy_shader)};
		if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&copy->pipeline))))
			return {};
		program = std::move(copy);
		if (context.pool) {
			std::lock_guard guard(context.pool->lock);
			if (!context.pool->geometry_copy)
				context.pool->geometry_copy = program;
		}
	}
	if (!acquire(context, budget, result->storage, bytes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
		return {};
	const auto base = result->storage->GetGPUVirtualAddress();
	for (auto &input : inputs)
		*input.address += base;
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Transition = {result->storage.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
	list->ResourceBarrier(1, &barrier);
	list->SetComputeRootSignature(program->root.Get());
	list->SetPipelineState(program->pipeline.Get());
	constexpr UINT group_bytes = 128 * sizeof(UINT);
	constexpr UINT limit = group_bytes * D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;
	for (const auto &copy : copies) {
		for (UINT64 offset = 0; offset < copy.end - copy.source; offset += limit) {
			const UINT chunk = (std::min)(UINT(copy.end - copy.source - offset), limit);
			const UINT constants[] = {UINT(copy.source & 15), chunk};
			list->SetComputeRoot32BitConstants(0, ARRAYSIZE(constants), constants, 0);
			list->SetComputeRootShaderResourceView(1, (copy.source & ~15ull) + offset);
			list->SetComputeRootUnorderedAccessView(2, base + copy.offset + offset);
			list->Dispatch((chunk + group_bytes - 1) / group_bytes, 1, 1);
		}
	}
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	list->ResourceBarrier(1, &barrier);
	return result;
}

struct IndexDispatch {
	UINT64 address;
	D3D12_DISPATCH_ARGUMENTS groups;
};

std::unique_ptr<IndexBounds> IndexBounds::Create(ID3D12Device5 *device)
{
	std::unique_ptr<IndexBounds> bounds(new IndexBounds);
	if (FAILED(device->CreateRootSignature(0, ray_index_bounds_shader, sizeof(ray_index_bounds_shader),
			IID_PPV_ARGS(&bounds->root))))
		return {};
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
	D3D12_INDIRECT_ARGUMENT_DESC actions[2] = {};
	actions[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW;
	actions[0].ShaderResourceView.RootParameterIndex = 1;
	actions[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
	D3D12_COMMAND_SIGNATURE_DESC signature = {sizeof(IndexDispatch), ARRAYSIZE(actions), actions};
	if (FAILED(device->CreateCommandSignature(&signature, bounds->root.Get(), IID_PPV_ARGS(&bounds->guard_signature))))
		return {};
	desc.pRootSignature = bounds->root.Get();
	desc.CS = {ray_index_bounds_shader, sizeof(ray_index_bounds_shader)};
	UINT64 budget = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&bounds->pipeline))) ||
			!allocate(device, budget, bounds->result, 2 * sizeof(UINT), D3D12_RESOURCE_STATE_COMMON))
		return {};
	return bounds;
}

void IndexBounds::Record(ID3D12GraphicsCommandList *list, UINT64 address, UINT count, UINT width,
		ID3D12Resource *readback, UINT64 offset) const
{
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Transition.pResource = result.Get();
	auto transition = [&](D3D12_RESOURCE_STATES after) {
		barrier.Transition.StateBefore = barrier.Transition.StateAfter;
		barrier.Transition.StateAfter = after;
		list->ResourceBarrier(1, &barrier);
	};
	transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	const UINT constants[] = {UINT(address & 15), count, width, 0, 0, 0};
	list->SetComputeRootSignature(root.Get());
	list->SetPipelineState(pipeline.Get());
	list->SetComputeRoot32BitConstants(0, ARRAYSIZE(constants), constants, 0);
	list->SetComputeRootShaderResourceView(1, address & ~15ull);
	list->SetComputeRootUnorderedAccessView(2, result->GetGPUVirtualAddress());
	list->Dispatch(1, 1, 1);
	transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
	list->CopyBufferRegion(readback, offset, result.Get(), 0, 2 * sizeof(UINT));
	transition(D3D12_RESOURCE_STATE_COMMON);
}

std::optional<SkinPlan> SkinPlan::Resolve(std::span<const Section> sections, std::span<Writer> submitted, UINT vertices)
{
	if (sections.empty() || sections.size() > submitted.size() || vertices > UINT_MAX / 12)
		return {};
	std::ranges::sort(submitted, {}, [](const Writer &writer) { return std::pair{writer.first, writer.output}; });
	SkinPlan plan;
	plan.windows.reserve(sections.size());
	plan.writers.reserve(sections.size());
	UINT end = 0;
	for (const auto &part : sections) {
		if (submitted.empty() || submitted.front().first != end)
			return {};
		const UINT count = submitted.front().count;
		if (!count || count > vertices - end)
			return {};
		// A section can be skinned into both rotating buffers. Only its BLAS
		// input identifies which dispatch supplies the current palette.
		const Writer *selected = nullptr;
		size_t n = 0;
		while (n < submitted.size() && submitted[n].first == end) {
			const auto &writer = submitted[n];
			if (writer.count != count || (n && writer.output == submitted[n - 1].output))
				return {};
			if (writer.output == part.output)
				selected = &writer;
			++n;
		}
		if (!selected || selected->groups < part.groups)
			return {};
		plan.windows.push_back({part.first_index, part.indices, 0, end, count,
			{part.output.address, vertices * 12, 12}});
		plan.writers.push_back(selected->dispatch);
		end += count;
		submitted = submitted.subspan(n);
	}
	if (end != vertices || !submitted.empty())
		return {};
	return plan;
}

static const auto predicate_reads = D3D12_RESOURCE_STATE_PREDICATION | D3D12_RESOURCE_STATE_COPY_SOURCE |
	D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
static constexpr UINT64 constants_offset = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;

struct RasterUpload {
	UINT64 disabled;
	UINT low, high;
	UINT fields[3];
	UINT enabled;
	IndexDispatch check;
};

static UINT index_groups(UINT count)
{
	return (std::min)((count + 127) / 128, UINT(D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION));
}

std::unique_ptr<SkinGuard> SkinGuard::Prepare(const SceneDevice &context, ID3D12Resource *indices,
		const D3D12_INDEX_BUFFER_VIEW &view, std::span<const SkinWindow> windows, const SkinRaster &raster, UINT64 &budget)
{
	const UINT width = Dx12IndexWidth(view.Format);
	if (!context.device || !indices || windows.empty() || !width || view.BufferLocation % width)
		return {};
	const auto desc = indices->GetDesc();
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
		return {};
	const UINT64 start = indices->GetGPUVirtualAddress();
	if (!start || (view.BufferLocation & ~15ull) < start || view.SizeInBytes > desc.Width ||
			view.BufferLocation - start > desc.Width - view.SizeInBytes)
		return {};
	UINT end = 0;
	for (const auto &[first, count, base, vertex, vertices, positions] : windows) {
		const UINT capacity = positions.SizeInBytes / 12;
		if (!positions.BufferLocation || positions.StrideInBytes != 12 ||
				!count || count % 3 || first < end || first > view.SizeInBytes / width ||
				count > view.SizeInBytes / width - first || !vertices || vertex > capacity ||
				vertices > capacity - vertex || INT64(vertex) + vertices <= base ||
				INT64(vertex) - base > (width == 2 ? UINT16_MAX : UINT_MAX))
			return {};
		end = first + count;
		// A raw load of the last R16 index also reads its enclosing DWORD.
		const UINT64 offset = UINT64(first) * width;
		if (view.BufferLocation - start + UINT64(end) * width > (desc.Width & ~3ull) ||
				((view.BufferLocation + offset) & 15) + UINT64(count) * width > UINT_MAX)
			return {};
	}
	std::unique_ptr<SkinGuard> guard(new SkinGuard(raster));
	UINT64 remaining = budget;
	// The predicate and patched constants share the copy and read phases.
	static_assert(offsetof(RasterUpload, fields) <= constants_offset);
	const UINT64 bytes = constants_offset + raster.constant_bytes;
	if (!acquire(context, remaining, guard->predicate, bytes, predicate_reads))
		return {};
	guard->indices = indices;
	guard->view = view;
	guard->windows.assign(windows.begin(), windows.end());
	if (windows.size() == 1) {
		const auto &window = windows.front();
		const UINT64 address = view.BufferLocation + UINT64(window.first_index) * width;
		reinterpret_cast<RasterUpload*>(raster.mapped)->check = {address & ~15ull, {index_groups(window.index_count), 1, 1}};
	}
	budget = remaining;
	return guard;
}

void SkinGuard::Record(ID3D12GraphicsCommandList *list, const IndexBounds &program, bool submitted_range,
		DecisionReadback decision) const
{
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Transition = {predicate.get(), 0, predicate_reads, D3D12_RESOURCE_STATE_COPY_DEST};
	list->ResourceBarrier(1, &barrier);
	const auto &arguments = raster.arguments;
	list->CopyBufferRegion(predicate.get(), 0, arguments.get(), 0, submitted_range ? offsetof(RasterUpload, fields) : sizeof(UINT64));
	// Unpatched words may change after Close and between submissions.
	const auto fields = std::span(raster.layout.fields, raster.layout.count);
	UINT cursor = 0;
	for (UINT i = 0; i < fields.size();) {
		const UINT first = fields[i].word;
		if (first > cursor)
			list->CopyBufferRegion(predicate.get(), constants_offset + cursor * 4, raster.source.Get(),
				raster.source_offset + cursor * 4, (first - cursor) * 4);
		const UINT start_field = i++;
		while (i < fields.size() && fields[i].word == fields[i - 1].word + 1)
			++i;
		list->CopyBufferRegion(predicate.get(), constants_offset + first * 4, arguments.get(),
			offsetof(RasterUpload, fields) + start_field * 4, (i - start_field) * 4);
		cursor = fields[i - 1].word + 1;
	}
	if (cursor * 4 < raster.constant_bytes)
		list->CopyBufferRegion(predicate.get(), constants_offset + cursor * 4, raster.source.Get(),
			raster.source_offset + cursor * 4, raster.constant_bytes - cursor * 4);
	barrier.Transition = {predicate.get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
	list->ResourceBarrier(1, &barrier);
	list->SetComputeRootSignature(program.root.Get());
	list->SetPipelineState(program.pipeline.Get());
	list->SetComputeRootUnorderedAccessView(2, predicate->GetGPUVirtualAddress());
	const UINT width = Dx12IndexWidth(view.Format);
	for (const auto &[first, count, base, vertex, vertices, positions] : windows) {
		const UINT64 address = view.BufferLocation + UINT64(first) * width;
		const UINT groups = index_groups(count);
		const UINT constants[] = {UINT(address & 15), count, width, groups * 128,
			submitted_range ? 1u : UINT((std::max)(INT64(0), INT64(vertex) - base)),
			submitted_range ? 0u : UINT(INT64(vertex) + vertices - 1 - base)};
		list->SetComputeRoot32BitConstants(0, ARRAYSIZE(constants), constants, 0);
		if (submitted_range && windows.size() == 1) {
			// A preceding list in this submission can leave the IB unreadable
			// as an SRV. In that case neither bind it nor dispatch the check.
			list->ExecuteIndirect(program.guard_signature.Get(), 1, arguments.get(), offsetof(RasterUpload, check),
				arguments.get(), offsetof(RasterUpload, enabled));
		} else {
			list->SetComputeRootShaderResourceView(1, address & ~15ull);
			list->Dispatch(groups, 1, 1);
		}
	}
	barrier.Transition = {predicate.get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, predicate_reads};
	list->ResourceBarrier(1, &barrier);
	if (decision.buffer)
		list->CopyBufferRegion(decision.buffer, decision.offset, predicate.get(), 0, sizeof(UINT64));
}

struct SkinVertex {
	UINT index;
	UINT16 groups[8];
	BYTE weights[8];
	bool operator==(const SkinVertex &) const = default;

	template<size_t N, class T>
	bool Resolve(const SkinSection &section, const PackedBlend<N, T> &blend)
	{
		UINT sum = 0;
		for (UINT i = 0; i < N; ++i) {
			if (!blend.weights[i])
				continue;
			UINT16 group = blend.groups[i];
			if (!section.full_groups.empty()) {
				group = section.full_groups[index * N + i];
				if (group >= section.reverse.size())
					return false;
				UINT16 local = section.reverse[group];
				if (local > UINT8_MAX || local >= section.forward.size() || section.forward[local] != group)
					return false;
			} else if (!section.forward.empty()) {
				if (group >= section.forward.size())
					return false;
				group = section.forward[group];
			}
			groups[i] = group;
			constexpr UINT step = (std::numeric_limits<T>::max)() / UINT8_MAX;
			if (blend.weights[i] % step)
				return false;
			weights[i] = BYTE(blend.weights[i] / step);
			sum += weights[i];
		}
		return sum == 255 || sum == 0;
	}
};
static_assert(sizeof(SkinVertex) == 28);

std::shared_ptr<const SkinWeights> SkinWeights::Create(ID3D12Device5 *device,
		std::span<const SkinSlot> sections, UINT64 &budget, const SkinFiles *files)
{
	auto first = std::ranges::find_if(sections, [](const auto &slot) { return std::holds_alternative<SkinSection>(slot); });
	if (!device || first == sections.end())
		return {};
	const auto count = std::visit([](auto blends) { return blends.size(); }, std::get<SkinSection>(*first).blends);
	if (!count || count > UINT_MAX / 12)
		return {};
	std::vector<UINT> offsets(count, UINT_MAX);
	std::vector<SkinVertex> vertices;
	std::vector<UINT16> slots(UINT16_MAX + 1);
	UINT indices = 0;
	for (const auto &slot : sections) {
		if (std::holds_alternative<Hidden>(slot))
			continue;
		const auto &section = std::get<SkinSection>(slot);
		if (section.selection.indices > UINT_MAX / sizeof(UINT) - indices ||
				!section.selection.HasPackedIndices(UINT(count)) || section.reverse.empty() != section.full_groups.empty() ||
				(!section.reverse.empty() && section.forward.empty()))
			return {};
		indices += section.selection.indices;
		const auto start = vertices.size();
		bool valid = std::visit([&]<size_t N, class T>(std::span<const PackedBlend<N, T>> blends) {
			if (blends.size() != count || (!section.full_groups.empty() && section.full_groups.size() != count * N))
				return false;
			for (const auto &run : section.selection.runs) {
				for (UINT index : run.packed->Values()) {
					auto &offset = offsets[index];
					if (offset != UINT_MAX && offset >= start)
						continue;
					SkinVertex vertex{index};
					if (!vertex.Resolve(section, blends[index]))
						return false;
					if (offset != UINT_MAX) {
						if (vertices[offset] != vertex)
							return false;
						continue;
					}
					if (vertices.size() >= 64 * D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
							vertices.size() >= budget / sizeof(SkinVertex))
						return false;
					for (UINT i = 0; i < N; ++i)
						if (vertex.weights[i])
							slots[vertex.groups[i]] = 1;
					offset = UINT(vertices.size());
					vertices.push_back(vertex);
				}
			}
			return true;
		}, section.blends);
		if (!valid)
			return {};
	}
	std::shared_ptr<SkinWeights> weights(new SkinWeights);
	weights->count = UINT(count);
	weights->selected = UINT(vertices.size());
	for (UINT group = 0; group < slots.size(); ++group) {
		if (slots[group]) {
			slots[group] = UINT16(weights->groups.size());
			weights->groups.push_back(UINT16(group));
		}
	}
	if (weights->groups.empty())
		return {};
	UINT64 remaining = budget;
	const UINT64 vertex_bytes = vertices.size() * sizeof(SkinVertex);
	const UINT index_bytes = indices * sizeof(UINT);
	UINT64 bytes = vertex_bytes + index_bytes;
	UINT64 channels_offset = 0, colors_offset = 0;
	// File indices can span every animation frame. Keep original input
	// addresses for deformation, but pack the selected outputs together.
	if (files && count >= 65536 && vertices.size() <= count / 2) {
		auto append = [&](const std::optional<SkinFiles::Attribute> &attribute, UINT64 &offset) {
			if (!attribute)
				return true;
			if (!attribute->stride || attribute->data.size() != count * attribute->stride)
				return false;
			bytes = (bytes + 15) & ~15ull;
			offset = bytes;
			bytes += vertices.size() * attribute->stride;
			return true;
		};
		if (!append(files->channels, channels_offset) || !append(files->colors, colors_offset))
			return {};
		// Dense output is optional. Preserve the original draw if compact
		// attributes would consume the remaining mesh budget.
		if (bytes <= remaining && bytes - vertex_bytes - index_bytes < (count - vertices.size()) * (12 + 16))
			weights->compact_indices.resize(indices);
		else {
			channels_offset = colors_offset = 0;
			bytes = vertex_bytes + index_bytes;
		}
	}
	if (!allocate(device, remaining, weights->vertices, bytes, D3D12_RESOURCE_STATE_GENERIC_READ))
		return {};
	D3D12_RANGE no_read = {};
	SkinVertex *mapped;
	if (FAILED(weights->vertices->Map(0, &no_read, reinterpret_cast<void**>(&mapped))))
		return {};
	auto *base = reinterpret_cast<BYTE*>(mapped);
	const auto address = weights->vertices->GetGPUVirtualAddress();
	auto attribute_stream = [&](UINT64 offset, UINT stride) {
		return VertexStream{weights->vertices, {address + offset, weights->selected * stride, stride}};
	};
	if (channels_offset)
		weights->compact_attributes.channels = ChannelStream{attribute_stream(channels_offset, files->channels->stride), files->channels->format};
	if (colors_offset)
		weights->compact_attributes.rgba8 = attribute_stream(colors_offset, files->colors->stride);
	for (auto &vertex : vertices) {
		auto gather = [&](const SkinFiles::Attribute &attribute, UINT64 &offset) {
			memcpy(base + offset, attribute.data.data() + size_t(vertex.index) * attribute.stride, attribute.stride);
			offset += attribute.stride;
		};
		if (channels_offset)
			gather(*files->channels, channels_offset);
		if (colors_offset)
			gather(*files->colors, colors_offset);
		for (auto &group : vertex.groups)
			group = slots[group];
		*mapped++ = vertex;
	}
	auto *packed = reinterpret_cast<UINT*>(mapped);
	UINT written = 0;
	for (const auto &slot : sections) {
		if (auto *section = std::get_if<SkinSection>(&slot)) {
			for (const auto &run : section->selection.runs) {
				auto indices = run.packed->Values();
				if (!weights->compact_indices.empty()) {
					auto output = std::span(weights->compact_indices).subspan(written, run.count);
					std::ranges::transform(indices, output.begin(), [&](UINT vertex) { return offsets[vertex]; });
					indices = output;
				}
				memcpy(packed + written, indices.data(), run.count * sizeof(UINT));
				weights->runs.push_back({written, run.count, run.packed});
				written += run.count;
			}
		}
		weights->section_ends.push_back(UINT(weights->runs.size()));
	}
	weights->vertices->Unmap(0, nullptr);
	weights->indices = {address + vertex_bytes, index_bytes, DXGI_FORMAT_R32_UINT};
	budget = remaining;
	return weights;
}

std::span<const SkinWeights::Run> SkinWeights::Runs(UINT section) const
{
	const UINT first = section ? section_ends[section - 1] : 0;
	return std::span(runs).subspan(first, section_ends[section] - first);
}

bool SkinWeights::Covers(const SkinWeights &selection, std::optional<UINT> section) const
{
	if (section_ends.size() != selection.section_ends.size() ||
			(section ? *section >= section_ends.size() : selected < selection.selected))
		return false;
	if (this == &selection)
		return true;
	if (!compact_indices.empty() || !selection.compact_indices.empty())
		return false;
	// A toggle may remove runs and shift every subsequent packed offset.
	// Only the retained immutable blocks prove which vertices were written.
	const size_t end = section ? size_t(*section) + 1 : section_ends.size();
	for (UINT i = section.value_or(0); i < end; ++i) {
		const auto previous = Runs(i);
		auto it = previous.begin();
		for (const auto &run : selection.Runs(i)) {
			it = std::ranges::find(it, previous.end(), run.block, &Run::block);
			if (it == previous.end())
				return false;
			++it;
		}
	}
	return true;
}

std::shared_ptr<SkinProgram> SkinProgram::Create(ID3D12Device5 *device)
{
	std::shared_ptr<SkinProgram> program(new SkinProgram);
	if (!device || FAILED(device->CreateRootSignature(0, ray_skin_shader, sizeof(ray_skin_shader), IID_PPV_ARGS(&program->root))))
		return {};
	D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
	desc.pRootSignature = program->root.Get();
	desc.CS = {ray_skin_shader, sizeof(ray_skin_shader)};
	if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&program->pipeline))))
		return {};
	return program;
}

static const auto mesh_reads = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
	D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_COPY_SOURCE;

static bool write_upload(ID3D12Resource *buffer, std::span<const std::byte> bytes)
{
	D3D12_RANGE no_read = {};
	void *mapped;
	if (FAILED(buffer->Map(0, &no_read, &mapped)))
		return false;
	memcpy(mapped, bytes.data(), bytes.size());
	const D3D12_RANGE written = {0, bytes.size()};
	buffer->Unmap(0, &written);
	return true;
}

std::shared_ptr<ID3D12Resource> SkinnedMesh::UploadPalette(const SceneDevice &context,
		std::span<const std::byte> bytes, UINT64 &budget)
{
	std::shared_ptr<ID3D12Resource> buffer;
	UINT64 remaining = budget;
	if (bytes.size() > UINT_MAX || bytes.size() % matrix_bytes ||
			!acquire(context, remaining, buffer, bytes.size(), D3D12_RESOURCE_STATE_GENERIC_READ) ||
			!write_upload(buffer.get(), bytes))
		return {};
	budget = remaining;
	return buffer;
}

std::optional<VertexStream> VertexStream::Upload(ID3D12Device5 *device, std::span<const std::byte> bytes,
		UINT stride, UINT64 &budget)
{
	if (!stride || bytes.size() > UINT_MAX || bytes.size() % stride)
		return {};
	Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
	UINT64 remaining = budget;
	if (!allocate(device, remaining, buffer, bytes.size(), D3D12_RESOURCE_STATE_GENERIC_READ) ||
			!write_upload(buffer.Get(), bytes))
		return {};
	budget = remaining;
	return VertexStream{buffer, {buffer->GetGPUVirtualAddress(), UINT(bytes.size()), stride}};
}

static bool valid_stream(const VertexStream &stream, UINT count, UINT min_stride)
{
	const auto &view = stream.view;
	if (!stream.buffer || view.StrideInBytes < min_stride || view.StrideInBytes % 4 || view.BufferLocation % 4 ||
			UINT64(count) * view.StrideInBytes != view.SizeInBytes)
		return false;
	const auto desc = stream.buffer->GetDesc();
	UINT64 start = stream.buffer->GetGPUVirtualAddress();
	return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
		start && view.BufferLocation >= start && view.SizeInBytes <= desc.Width &&
		view.BufferLocation - start <= desc.Width - view.SizeInBytes;
}

std::unique_ptr<SkinnedMesh> SkinnedMesh::Prepare(const SceneDevice &context, std::shared_ptr<SkinProgram> program,
		std::shared_ptr<const SkinWeights> weights, const SkinStreams &streams,
		std::span<const PaletteWindow> windows, float scale, UINT64 &budget)
{
	const auto &[source, deltas, vectors] = streams;
	if (!context.device || !program || !weights || !std::isfinite(scale) || windows.empty() ||
			!valid_stream(source, weights->count, 12) || (deltas && !valid_stream(*deltas, weights->count, vectors ? 24 : 12)) ||
			(vectors && (vectors->view.StrideInBytes != 8 || !valid_stream(*vectors, weights->count, 8))))
		return {};
	const UINT64 xyz_bytes = UINT64(weights->OutputCount()) * 12;
	const UINT64 vector_offset = vectors ? (xyz_bytes + 15) & ~15ull : 0;
	const UINT64 bytes = vectors ? vector_offset + UINT64(weights->OutputCount()) * 16 : xyz_bytes;
	if (bytes > UINT_MAX)
		return {};
	UINT64 end = 0;
	for (const auto &window : windows) {
		if (!window.buffer || !window.groups || window.first_group < end || window.offset % 16)
			return {};
		const auto buffer = window.buffer->GetDesc();
		if (buffer.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || window.offset > buffer.Width ||
				window.groups > (buffer.Width - window.offset) / matrix_bytes)
			return {};
		end = UINT64(window.first_group) + window.groups;
	}
	std::unique_ptr<SkinnedMesh> pose(new SkinnedMesh);
	UINT destination = 0;
	auto copy = [&](size_t index, UINT first, UINT count) {
		const auto &window = windows[index];
		const UINT64 offset = window.offset + UINT64(first) * matrix_bytes;
		const UINT length = count * matrix_bytes;
		if (!pose->copies.empty()) {
			auto &last = pose->copies.back();
			if (last.source.Get() == window.buffer && last.offset + last.bytes == offset) {
				last.bytes += length;
				destination += length;
				return;
			}
		}
		pose->copies.push_back({window.buffer, offset, destination, length});
		destination += length;
	};
	if (!ForEachPaletteSlice(weights->groups, windows, copy))
		return {};
	UINT64 remaining = budget;
	if (!acquire(context, remaining, pose->palette, destination, D3D12_RESOURCE_STATE_COMMON) ||
			!acquire(context, remaining, pose->output, bytes, D3D12_RESOURCE_STATE_COMMON))
		return {};
	pose->weights = std::move(weights);
	pose->program = std::move(program);
	pose->streams = streams;
	pose->vector_offset = UINT(vector_offset);
	pose->scale = scale;
	budget = remaining;
	return pose;
}

void SkinnedMesh::Record(ID3D12GraphicsCommandList *list) const
{
	for (const auto &copy : copies)
		list->CopyBufferRegion(palette.get(), copy.destination, copy.source.Get(), copy.offset, copy.bytes);
	D3D12_RESOURCE_BARRIER barriers[2] = {};
	barriers[0].Transition = {palette.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
	barriers[1].Transition = {output.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		mesh_reads, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
	list->ResourceBarrier(2, barriers);
	list->SetPipelineState(program->pipeline.Get());
	list->SetComputeRootSignature(program->root.Get());
	const auto &[positions, deltas, vectors] = streams;
	const UINT constants[] = {weights->selected, positions.view.StrideInBytes,
		deltas ? deltas->view.StrideInBytes : 0, std::bit_cast<UINT>(scale), vector_offset, UINT(!weights->CompactIndices().empty())};
	list->SetComputeRoot32BitConstants(0, ARRAYSIZE(constants), constants, 0);
	const auto address = positions.view.BufferLocation;
	list->SetComputeRootShaderResourceView(1, address);
	list->SetComputeRootShaderResourceView(2, weights->vertices->GetGPUVirtualAddress());
	list->SetComputeRootShaderResourceView(3, palette->GetGPUVirtualAddress());
	list->SetComputeRootShaderResourceView(4, deltas ? deltas->view.BufferLocation : address);
	list->SetComputeRootShaderResourceView(5, vectors ? vectors->view.BufferLocation : address);
	list->SetComputeRootUnorderedAccessView(6, output->GetGPUVirtualAddress());
	list->Dispatch((weights->selected + 63) / 64, 1, 1);
	for (auto &barrier : barriers)
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	list->ResourceBarrier(2, barriers);
}

D3D12_VERTEX_BUFFER_VIEW SkinnedMesh::Positions() const
{
	return {output->GetGPUVirtualAddress(), weights->OutputCount() * 12, 12};
}

D3D12_VERTEX_BUFFER_VIEW SkinnedMesh::Vectors() const
{
	if (!vector_offset)
		return {};
	return {output->GetGPUVirtualAddress() + vector_offset, weights->OutputCount() * 16, 16};
}

RasterFormat RasterFormat::From(const SkinFiles &files, UINT vertices)
{
	RasterFormat format;
	if (files.channels && files.channels->data.size() == UINT64(vertices) * files.channels->stride) {
		format.channels = files.channels->format;
		format.channel_stride = files.channels->stride;
	}
	format.colors = files.colors && files.colors->stride == 4 && files.colors->data.size() == UINT64(vertices) * 4;
	return format;
}

RasterFormat RasterFormat::From(const RasterStreams &streams, UINT vertices)
{
	RasterFormat format;
	if (streams.channels) {
		const auto &[stream, kind] = *streams.channels;
		if (valid_stream(stream, vertices, 4) && (kind != DXGI_FORMAT_R32G32_FLOAT || !(stream.view.BufferLocation % 8))) {
			format.channels = kind;
			format.channel_stride = stream.view.StrideInBytes;
		}
	}
	format.colors = streams.rgba8 && streams.rgba8->view.StrideInBytes == 4 && valid_stream(*streams.rgba8, vertices, 4);
	return format;
}

std::optional<RasterLayout> RasterLayout::Resolve(const DxilVertexFetch &fetch, RasterFormat format,
		UINT vertices, UINT bytes, const char **failure)
{
	auto reject = [&](const char *reason) -> std::optional<RasterLayout> {
		if (failure)
			*failure = reason;
		return {};
	};
	constexpr UINT max_elements = 1u << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP;
	const UINT words = bytes / sizeof(UINT);
	if (!vertices || vertices > max_elements / 3 || bytes % sizeof(UINT) ||
			words > D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 4 || !fetch.pair ||
			fetch.xyz == fetch.pair->reg || fetch.pair->word >= words)
		return reject("vertex_fields");
	RasterLayout result{};
	result.fields[result.count++] = {fetch.pair->word, 0};
	if (fetch.channels) {
		const auto &layout = *fetch.channels;
		if (!format.channel_stride)
			return reject("missing_channels");
		if (layout.reg == fetch.xyz || layout.reg == fetch.pair->reg ||
				layout.width_word >= words || layout.width_word == fetch.pair->word)
			return reject("channel_fields");
		if (format.channels == DXGI_FORMAT_R16G16_FLOAT)
			result.channel_bytes = 4;
		else if (format.channels == DXGI_FORMAT_R32G32_FLOAT)
			result.channel_bytes = 8;
		else
			return reject("channel_format");
		if (format.channel_stride % result.channel_bytes)
			return reject("channel_stride");
		result.width = format.channel_stride / result.channel_bytes;
		if (result.width > max_elements / vertices)
			return reject("channel_capacity");
		result.fields[result.count++] = {layout.width_word, result.width};
	}
	if (fetch.masked) {
		const auto &layout = *fetch.masked;
		if (!format.colors)
			return reject("missing_colors");
		if (layout.reg == fetch.xyz || layout.reg == fetch.pair->reg ||
				layout.mask_word >= words || layout.mask_word == fetch.pair->word ||
				(fetch.channels && (layout.reg == fetch.channels->reg || layout.mask_word == fetch.channels->width_word)))
			return reject("color_fields");
		result.fields[result.count++] = {layout.mask_word, UINT_MAX};
	}
	std::ranges::sort(std::span(result.fields, result.count), {}, &Field::word);
	return result;
}

std::optional<RasterSlots> RasterSlots::Resolve(const DxilVertexFetch &fetch, std::span<const Dx12RootRange> ranges)
{
	if (!fetch.pair)
		return {};
	RasterSlots slots;
	for (const auto &range : ranges) {
		if (!range.count || range.count == UINT_MAX || range.offset > UINT_MAX - range.count)
			return {};
		slots.count = (std::max)(slots.count, range.offset + range.count);
		if (range.space || range.type != D3D12_DESCRIPTOR_RANGE_TYPE_SRV)
			continue;
		auto bind = [&](UINT reg, UINT &offset) {
			if (reg < range.base || reg - range.base >= range.count)
				return true;
			if (offset != UINT_MAX || !(range.flags & D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE))
				return false;
			offset = range.offset + (reg - range.base);
			return true;
		};
		if ((fetch.xyz && !bind(*fetch.xyz, slots.xyz)) || !bind(fetch.pair->reg, slots.vectors) ||
				(fetch.channels && !bind(fetch.channels->reg, slots.channels)) ||
				(fetch.masked && !bind(fetch.masked->reg, slots.colors)))
			return {};
	}
	if ((fetch.xyz && slots.xyz == UINT_MAX) || slots.vectors == UINT_MAX || (fetch.channels && slots.channels == UINT_MAX) ||
			(fetch.masked && slots.colors == UINT_MAX))
		return {};
	// An unrelated range can alias an otherwise unique register's heap slot.
	for (UINT offset : {slots.xyz, slots.vectors, slots.channels, slots.colors})
		if (offset != UINT_MAX && std::ranges::count_if(ranges, [offset](const auto &range) {
			return offset >= range.offset && offset - range.offset < range.count;
		}) != 1)
			return {};
	return slots;
}

struct RasterDraw {
	D3D12_VERTEX_BUFFER_VIEW positions;
	D3D12_INDEX_BUFFER_VIEW indices;
	D3D12_DRAW_INDEXED_ARGUMENTS draw;
};
static_assert(offsetof(RasterDraw, draw) == sizeof(D3D12_VERTEX_BUFFER_VIEW) + sizeof(D3D12_INDEX_BUFFER_VIEW));

static void raster_view(ID3D12Device *device, D3D12_CPU_DESCRIPTOR_HANDLE handle, ID3D12Resource *buffer,
		DXGI_FORMAT format, UINT64 first, UINT elements)
{
	D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
	view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	view.Format = format;
	view.Buffer.FirstElement = first;
	view.Buffer.NumElements = elements;
	device->CreateShaderResourceView(buffer, &view, handle);
}

SkinRaster::~SkinRaster()
{
	if (mapped)
		arguments->Unmap(0, nullptr);
}

std::unique_ptr<SkinRaster> SkinRaster::Prepare(const SceneDevice &context,
		const VertexStream &positions, std::span<const UINT> run_limits, const DxilVertexFetch &fetch, RasterFormat format,
		ID3D12Resource *source, UINT bytes, const RasterTable &table, const RasterBindings &native, UINT64 &budget, const char **failure)
{
	auto reject = [&](const char *reason) -> std::unique_ptr<SkinRaster> {
		if (failure)
			*failure = reason;
		return {};
	};
	if (!positions.view.StrideInBytes || run_limits.empty())
		return reject("position_layout");
	const UINT count = positions.view.SizeInBytes / positions.view.StrideInBytes;
	if (!valid_stream(positions, count, 12))
		return reject("position_stream");
	const auto layout = RasterLayout::Resolve(fetch, format, count, bytes, failure);
	if (!layout)
		return {};
	auto *device = context.device;
	if (!device || !source || !table.heap || table.table_parameter == table.cb_parameter ||
			!native.constants || native.constants % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)
		return reject("raster_bindings");
	const auto cb = source->GetDesc();
	if (cb.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || bytes > cb.Width)
		return reject("constant_buffer_size");
	const UINT64 base = source->GetGPUVirtualAddress();
	if (!base || native.constants < base || native.constants - base > cb.Width - bytes)
		return reject("constant_buffer_range");
	auto desc = table.heap->GetDesc();
	const auto slots = RasterSlots::Resolve(fetch, table.ranges);
	if (!slots || desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !(desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) ||
			table.start > desc.NumDescriptors || slots->count > desc.NumDescriptors - table.start)
		return reject("descriptor_heap");
	const UINT step = device->GetDescriptorHandleIncrementSize(desc.Type);
	const auto gpu = table.heap->GetGPUDescriptorHandleForHeapStart().ptr;
	if (native.table.ptr < gpu || (native.table.ptr - gpu) % step)
		return reject("descriptor_alignment");
	const UINT64 start = (native.table.ptr - gpu) / step;
	if (start > desc.NumDescriptors - slots->count || (start < table.start + slots->count && table.start < start + slots->count))
		return reject("descriptor_range");
	std::unique_ptr<SkinRaster> raster(new SkinRaster);
	UINT64 remaining = budget;
	UINT64 size = sizeof(RasterUpload);
	raster->sections.reserve(run_limits.size());
	for (UINT limit : run_limits) {
		raster->sections.push_back({size, limit});
		if (limit) {
			// The 32-bit command count precedes the 8-byte aligned views.
			const UINT64 block = sizeof(UINT64) + UINT64(limit) * sizeof(RasterDraw);
			if (size > budget || block > budget - size)
				return reject("raster_budget");
			size += block;
		}
	}
	if (context.pool) {
		std::lock_guard guard(context.pool->lock);
		raster->signature = context.pool->raster_signature;
	}
	if (!raster->signature) {
		D3D12_INDIRECT_ARGUMENT_DESC actions[3] = {};
		actions[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
		actions[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW;
		actions[2].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
		D3D12_COMMAND_SIGNATURE_DESC signature = {sizeof(RasterDraw), ARRAYSIZE(actions), actions};
		if (FAILED(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&raster->signature))))
			return reject("raster_allocation");
		if (context.pool) {
			std::lock_guard guard(context.pool->lock);
			if (!context.pool->raster_signature)
				context.pool->raster_signature = raster->signature;
		}
	}
	if (!acquire(context, remaining, raster->arguments, size, D3D12_RESOURCE_STATE_GENERIC_READ))
		return reject("raster_allocation");
	D3D12_RANGE no_read = {};
	if (FAILED(raster->arguments->Map(0, &no_read, reinterpret_cast<void**>(&raster->mapped))))
		return reject("argument_mapping");
	const auto fields = std::span(layout->fields, layout->count);
	auto *header = reinterpret_cast<RasterUpload*>(raster->mapped);
	std::ranges::transform(fields, header->fields, &RasterLayout::Field::value);
	raster->source = source;
	raster->source_offset = native.constants - base;
	raster->constant_bytes = bytes;
	raster->layout = *layout;
	raster->positions = positions;
	raster->heap = table.heap;
	raster->native = native;
	raster->table_parameter = table.table_parameter;
	raster->cb_parameter = table.cb_parameter;
	raster->replacement = {gpu + UINT64(table.start) * step};
	auto slot = [&](UINT offset) {
		auto handle = table.heap->GetCPUDescriptorHandleForHeapStart();
		handle.ptr += SIZE_T(table.start + offset) * step;
		return handle;
	};
	if (fetch.xyz)
		raster->xyz = slot(slots->xyz);
	raster->vectors = slot(slots->vectors);
	if (fetch.channels) {
		raster->channels = slot(slots->channels);
		raster->channel_format = format.channels;
		raster->channel_bytes = layout->channel_bytes;
		raster->width = layout->width;
	}
	if (fetch.masked)
		raster->colors = slot(slots->colors);
	raster->BindPose(device, nullptr, nullptr);
	budget = remaining;
	return raster;
}

bool SkinRaster::BindHidden(SubmittedSection section)
{
	if (sections.size() != 1 || !section.vertices ||
			section.first >= native.positions.SizeInBytes / 12 || section.vertices > native.positions.SizeInBytes / 12 - section.first)
		return false;
	auto *header = reinterpret_cast<RasterUpload*>(mapped);
	if (sections.front().limit)
		*reinterpret_cast<UINT*>(mapped + sections.front().offset) = 0;
	header->disabled = false;
	header->enabled = 1;
	header->low = section.first;
	header->high = section.first + section.vertices - 1;
	return true;
}

bool SkinRaster::BindPose(ID3D12Device *device, const SkinnedMesh *pose, const SkinnedMesh *history,
		const RasterStreams &attributes, std::optional<SubmittedSection> section)
{
	auto matches = [&](const VertexStream &stream) {
		return stream.buffer == positions.buffer && stream.view.BufferLocation == positions.view.BufferLocation &&
			stream.view.StrideInBytes == positions.view.StrideInBytes && stream.view.SizeInBytes == positions.view.SizeInBytes;
	};
	// A submitted section can start without history. Reusing its current positions
	// gives zero local motion without reading uninitialized vertices from an older selection.
	const auto *previous_pose = history;
	if (!history && section)
		previous_pose = pose;
	bool valid = pose && previous_pose && (!history || pose->output != history->output) &&
		previous_pose->weights->Covers(*pose->weights, section ? std::optional(section->index) : std::nullopt) &&
		pose->vector_offset && matches(pose->streams.positions) && matches(previous_pose->streams.positions) &&
		(section ? sections.size() == 1 && section->vertices && section->first < native.positions.SizeInBytes / 12 &&
			section->vertices <= native.positions.SizeInBytes / 12 - section->first :
			pose->weights->section_ends.size() == sections.size());
	for (UINT i = 0; valid && i < sections.size(); ++i)
		valid = pose->weights->Runs(section ? section->index : i).size() <= sections[i].limit;
	const UINT count = valid ? pose->weights->OutputCount() : positions.view.SizeInBytes / positions.view.StrideInBytes;
	// Static attributes can remain bound when history rejects the pose.
	// Compact attributes are owned by the selected weights.
	const auto format = RasterFormat::From(attributes, count);
	const bool have_channels = format.channels == channel_format && format.channel_stride == width * channel_bytes;
	valid = valid && (!channels.ptr || have_channels) && (!colors.ptr || format.colors);
	const bool keep_attributes = valid || !pose || pose->weights->CompactIndices().empty();
	selection = valid ? pose->weights : nullptr;
	current = valid ? pose->output : nullptr;
	previous = valid ? previous_pose->output : nullptr;
	auto bind = [&](D3D12_CPU_DESCRIPTOR_HANDLE handle, const VertexStream *stream, DXGI_FORMAT format,
			UINT stride, UINT elements) {
		auto *buffer = stream ? stream->buffer.Get() : nullptr;
		const auto offset = stream ? stream->view.BufferLocation - buffer->GetGPUVirtualAddress() : 0;
		raster_view(device, handle, buffer, format, offset / stride, elements);
	};
	if (channels.ptr)
		bind(channels, keep_attributes && have_channels ? &attributes.channels->stream : nullptr, channel_format, channel_bytes, count * width);
	if (colors.ptr)
		bind(colors, keep_attributes && format.colors ? &*attributes.rgba8 : nullptr, DXGI_FORMAT_R8G8B8A8_UNORM, 4, count);
	if (xyz.ptr)
		raster_view(device, xyz, previous.get(), DXGI_FORMAT_R32_FLOAT, 0, count * 3);
	raster_view(device, vectors, current.get(), DXGI_FORMAT_R16G16B16A16_SNORM,
		valid ? pose->vector_offset / 8 : 0, count * 2);
	for (UINT i = 0; i < sections.size(); ++i) {
		if (!sections[i].limit)
			continue;
		auto *block = mapped + sections[i].offset;
		auto *commands = reinterpret_cast<RasterDraw*>(block + sizeof(UINT64));
		const auto runs = valid ? selection->Runs(section ? section->index : i) : std::span<const SkinWeights::Run>{};
		*reinterpret_cast<UINT*>(block) = UINT(runs.size());
		for (const auto &run : runs)
			*commands++ = {pose->Positions(), selection->Indices(), {run.count, 1, run.first, 0, 0}};
	}
	auto *header = reinterpret_cast<RasterUpload*>(mapped);
	header->disabled = !valid;
	header->enabled = valid;
	header->low = valid && section ? section->first : 0;
	header->high = valid && section ? section->first + section->vertices - 1 : 0;
	return valid;
}

bool SkinRaster::Record(ID3D12GraphicsCommandList *list, const SkinGuard &guard, UINT section,
		const PixelTable *material) const
{
	if (&guard.raster != this || section >= guard.windows.size() || guard.windows.size() != sections.size())
		return false;
	const auto &window = guard.windows[section];
	if (guard.view.BufferLocation != native.indices.BufferLocation || guard.view.Format != native.indices.Format ||
			guard.view.SizeInBytes != native.indices.SizeInBytes ||
			window.positions.BufferLocation != native.positions.BufferLocation ||
			window.positions.SizeInBytes != native.positions.SizeInBytes ||
			window.positions.StrideInBytes != native.positions.StrideInBytes)
		return false;
	list->SetPredication(guard.predicate.get(), 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
	list->DrawIndexedInstanced(window.index_count, 1, window.first_index, window.base_vertex, 0);
	const auto [offset, limit] = sections[section];
	if (limit) {
		list->SetPredication(guard.predicate.get(), 0, D3D12_PREDICATION_OP_NOT_EQUAL_ZERO);
		list->SetGraphicsRootDescriptorTable(table_parameter, replacement);
		list->SetGraphicsRootConstantBufferView(cb_parameter, guard.predicate->GetGPUVirtualAddress() + constants_offset);
		const UINT64 start = offset + sizeof(UINT64);
		if (material && material->replacements.size() > 1) {
			for (UINT i = 0; i < material->replacements.size();) {
				const auto table = material->replacements[i];
				UINT end = i + 1;
				while (end < material->replacements.size() && material->replacements[end].ptr == table.ptr)
					++end;
				list->SetGraphicsRootDescriptorTable(material->parameter, table);
				// Material groups are fixed at recording, but BindHidden can zero the entire section on replay.
				list->ExecuteIndirect(signature.Get(), end - i, arguments.get(), start + i * sizeof(RasterDraw), arguments.get(), offset);
				i = end;
			}
		} else {
			if (material)
				list->SetGraphicsRootDescriptorTable(material->parameter, material->replacements.front());
			list->ExecuteIndirect(signature.Get(), limit, arguments.get(), start, arguments.get(), offset);
		}
		list->IASetVertexBuffers(0, 1, &native.positions);
		list->IASetIndexBuffer(&native.indices);
		if (material)
			list->SetGraphicsRootDescriptorTable(material->parameter, material->original);
		list->SetGraphicsRootDescriptorTable(table_parameter, native.table);
		list->SetGraphicsRootConstantBufferView(cb_parameter, native.constants);
	}
	list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
	return true;
}

static std::shared_ptr<ID3D12Resource> capture_buffer(const SceneDevice &context,
		ID3D12GraphicsCommandList *list, ID3D12Resource *source, UINT64 offset, UINT64 bytes,
		D3D12_RESOURCE_STATES reads, UINT64 &budget)
{
	std::shared_ptr<ID3D12Resource> copy;
	if (!acquire(context, budget, copy, bytes, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE))
		return {};
	D3D12_RESOURCE_BARRIER barrier = {};
	barrier.Transition = {copy.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, reads, D3D12_RESOURCE_STATE_COPY_DEST};
	list->ResourceBarrier(1, &barrier);
	list->CopyBufferRegion(copy.get(), 0, source, offset, bytes);
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	list->ResourceBarrier(1, &barrier);
	return copy;
}

std::shared_ptr<ID3D12Resource> CaptureInstances(const SceneDevice &context,
		ID3D12GraphicsCommandList *list, const InstanceInput &input, UINT64 &budget)
{
	return capture_buffer(context, list, input.buffer, input.offset, UINT64(input.count) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
		D3D12_RESOURCE_STATE_COPY_SOURCE, budget);
}

std::optional<VertexStream> VertexStream::Capture(const SceneDevice &context, ID3D12GraphicsCommandList *list,
		UINT count, UINT64 &budget) const
{
	if (!context.device || !list || !valid_stream(*this, count, 4))
		return {};
	auto copy = capture_buffer(context, list, buffer.Get(), view.BufferLocation - buffer->GetGPUVirtualAddress(),
		view.SizeInBytes, mesh_reads, budget);
	if (!copy)
		return {};
	return VertexStream{copy.get(), {copy->GetGPUVirtualAddress(), view.SizeInBytes, view.StrideInBytes}, std::move(copy)};
}

D3D12_BUFFER_SRV HitCoordinates::Channel::BufferView() const
{
	return {(address - resource->GetGPUVirtualAddress()) / sizeof(UINT),
		UINT(vertices * stride / sizeof(UINT)), 0, D3D12_BUFFER_SRV_FLAG_RAW};
}

void HitCoordinates::Add(UINT index, DXGI_FORMAT format, UINT offset, const VertexStream &stream, UINT vertices)
{
	const UINT width = format == DXGI_FORMAT_R32G32_FLOAT ? 8 : format == DXGI_FORMAT_R16G16_FLOAT ? 4 : 0;
	auto view = stream.view;
	if (!vertices || !width || offset % 4 || offset > view.StrideInBytes || width > view.StrideInBytes - offset ||
			view.BufferLocation % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT || UINT64(vertices) * view.StrideInBytes > view.SizeInBytes)
		return;
	view.SizeInBytes = vertices * view.StrideInBytes;
	if (view.SizeInBytes / sizeof(UINT) > (1u << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP) ||
			!valid_stream({stream.buffer, view}, vertices, width))
		return;
	channels.emplace(index, Channel{stream.buffer, view.BufferLocation, view.StrideInBytes, offset, vertices, format});
}

const HitMaterials *BottomLevel::Materials(UINT slot) const
{
	auto hit = hits.find(slot);
	return hit != hits.end() ? hit->second.materials.get() : nullptr;
}

std::optional<HitSurface> BottomLevel::WriteHitSurface(ID3D12Device *device, UINT slot, UINT channel, const HitTable &table) const
{
	const auto &[heap, textures, count, coordinates, positions, indices, alternate] = table;
	auto hit = hits.find(slot);
	if (!device || !heap || (!indices && textures.empty()) || hit == hits.end() || !hit->second.materials ||
			count != (hit->second.draw ? 1 : hit->second.runs.size()))
		return {};
	const auto &materials = *hit->second.materials;
	const auto &channels = materials.coordinates.Channels();
	auto selected = channels.find(channel);
	if (selected == channels.end())
		return {};
	auto uv = selected->second;
	const auto &tri = geometry[slot].Triangles;
	const auto &buffer = hit->second.positions.buffer;
	const auto &view = tri.VertexBuffer;
	const UINT64 words = view.StrideInBytes * tri.VertexCount / sizeof(UINT);
	if (uv.vertices != (hit->second.draw ? hit->second.draw->source_vertices : tri.VertexCount))
		return {};
	if (const auto &draw = hit->second.draw) {
		uv.address += UINT64(draw->first_vertex) * uv.stride;
		uv.vertices = tri.VertexCount;
	}
	if (view.StartAddress % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT ||
			words > (1u << D3D12_REQ_BUFFER_RESOURCE_TEXEL_COUNT_2_TO_EXP) ||
			(buffer->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
		return {};
	const auto desc = heap->GetDesc();
	if (desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !(desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) ||
			coordinates >= desc.NumDescriptors || positions >= desc.NumDescriptors || coordinates == positions)
		return {};
	if (alternate && (!indices || *alternate >= desc.NumDescriptors || *alternate == coordinates ||
			*alternate == positions || *alternate == *indices))
		return {};
	if (indices && (!hit->second.draw || *indices >= desc.NumDescriptors || *indices == coordinates ||
			*indices == positions || tri.IndexBuffer % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT))
		return {};
	UINT end = 0;
	for (const auto &[original, start, source] : textures) {
		auto column = materials.columns.find(original);
		if (start < end || start > desc.NumDescriptors || count > desc.NumDescriptors - start ||
				(coordinates >= start && coordinates - start < count) || (positions >= start && positions - start < count) ||
				(indices && *indices >= start && *indices - start < count) ||
				(alternate && *alternate >= start && *alternate - start < count) || column == materials.columns.end() ||
				column->second.front().source != source || (!hit->second.draw &&
				std::ranges::any_of(column->second, [](const auto &run) { return !run.resource; })))
			return {};
		end = start + count;
	}
	HitSurface surface;
	surface.address = hit->second.address;
	if (hit->second.draw) {
		surface.index_offset = UINT(tri.IndexBuffer % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT);
		surface.address = tri.IndexBuffer - *surface.index_offset;
	}
	surface.layout = {uv.stride, uv.offset, UINT(uv.format == DXGI_FORMAT_R16G16_FLOAT), count,
		UINT(view.StrideInBytes)};
	surface.heap = heap;
	surface.resources.reserve(textures.size() * count + 1);
	surface.indices = hit->second.packed;
	surface.resources.push_back(uv.resource);
	surface.positions = hit->second.positions;
	const auto base = heap->GetCPUDescriptorHandleForHeapStart();
	const auto step = device->GetDescriptorHandleIncrementSize(desc.Type);
	D3D12_SHADER_RESOURCE_VIEW_DESC raw = {};
	raw.Format = DXGI_FORMAT_R32_TYPELESS;
	raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	raw.Buffer = uv.BufferView();
	device->CreateShaderResourceView(uv.resource.Get(), &raw, {base.ptr + SIZE_T(coordinates) * step});
	raw.Buffer = {(view.StartAddress - buffer->GetGPUVirtualAddress()) / sizeof(UINT), UINT(words), 0, D3D12_BUFFER_SRV_FLAG_RAW};
	device->CreateShaderResourceView(buffer.Get(), &raw, {base.ptr + SIZE_T(positions) * step});
	if (alternate)
		device->CreateShaderResourceView(buffer.Get(), &raw, {base.ptr + SIZE_T(*alternate) * step});
	if (indices) {
		const auto &packed = hit->second.packed;
		const UINT size = tri.IndexFormat == DXGI_FORMAT_R16_UINT ? (tri.IndexCount + 1) / 2 : tri.IndexCount;
		raw.Buffer = {(tri.IndexBuffer - packed->GetGPUVirtualAddress()) / sizeof(UINT), size, 0, D3D12_BUFFER_SRV_FLAG_RAW};
		device->CreateShaderResourceView(packed.get(), &raw, {base.ptr + SIZE_T(*indices) * step});
	}
	for (const auto &range : textures) {
		D3D12_CPU_DESCRIPTOR_HANDLE handle{base.ptr + SIZE_T(range.start) * step};
		auto column = std::span(materials.columns.at(range.original)).subspan(hit->second.draw ? hit->second.draw->index : 0, count);
		for (const auto &texture : column) {
			if (!texture.resource)
				continue;
			surface.resources.push_back(texture.resource);
			device->CreateShaderResourceView(texture.resource.Get(), &texture.view, handle);
			handle.ptr += step;
		}
	}
	return surface;
}

bool AccelerationStructure::PrepareScratch(const SceneDevice &context, UINT64 &budget, UINT64 size,
		const AccelerationStructure *previous)
{
	if (previous && previous->scratch->GetDesc().Width >= size) {
		scratch = previous->scratch;
		return true;
	}
	return acquire(context, budget, scratch, size, D3D12_RESOURCE_STATE_COMMON);
}

std::unique_ptr<BottomLevel> BottomLevel::Prepare(const SceneDevice &context,
		std::span<const D3D12_RAYTRACING_GEOMETRY_DESC> original,
		std::span<const Replacement> replacements, UINT64 &budget, const AccelerationStructure *predecessor,
		const BottomUpdate *previous)
{
	UINT64 remaining = budget;
	auto scene = Pack(context, original, replacements, remaining, previous);
	if (!scene || !scene->Allocate(context, remaining, predecessor))
		return {};
	budget = remaining;
	return scene;
}

std::unique_ptr<BottomLevel> BottomLevel::Pack(const SceneDevice &context,
		std::span<const D3D12_RAYTRACING_GEOMETRY_DESC> original,
		std::span<const Replacement> replacements, UINT64 &budget, const BottomUpdate *previous)
{
	auto *device = context.device;
	size_t slots = original.empty() ? replacements.size() : original.size();
	if (!device || device->GetNodeCount() != 1 || !slots || replacements.size() > slots ||
			slots > D3D12_RAYTRACING_MAX_GEOMETRIES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE)
		return {};
	auto scene = std::unique_ptr<BottomLevel>(new BottomLevel);
	scene->geometry.assign(original.begin(), original.end());
	scene->geometry.resize(slots);
	struct LocalIndices {
		UINT slot;
		UINT64 offset;
		std::span<const UINT> values;
	};
	std::vector<LocalIndices> local_indices;
	UINT64 words = 0, local_words = 0;
	bool hidden = false;
	UINT next_slot = 0;
	for (const auto &replacement : replacements) {
		if (replacement.slot < next_slot || replacement.slot >= slots)
			return {};
		next_slot = replacement.slot + 1;
		auto &geometry = scene->geometry[replacement.slot];
		if (original.empty())
			geometry.Flags = replacement.flags;
		if (geometry.Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES ||
				(!original.empty() && !geometry.Triangles.VertexBuffer.StartAddress))
			return {};
		auto &tri = geometry.Triangles;
		if (auto *captured = std::get_if<CapturedMesh>(&replacement.surface)) {
			scene->blas.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_MINIMIZE_MEMORY;
			const auto &source = captured->source;
			if (source.geometry.size() != 1 || !source.hits.contains(0))
				return {};
			const auto &input = source.geometry.front().Triangles;
			if (input.Transform3x4 || captured->positions.view.StrideInBytes != input.VertexBuffer.StrideInBytes ||
					!valid_stream(captured->positions, input.VertexCount, 12))
				return {};
			tri = input;
			tri.VertexBuffer.StartAddress = captured->positions.view.BufferLocation;
			const auto &hit = source.hits.at(0);
			if (hit.draw)
				return {};
			if (captured->layout == CapturedMesh::Layout::Packed) {
				scene->hits.emplace(replacement.slot, HitGeometry{hit.address, hit.runs, replacement.materials,
					hit.packed, captured->positions});
				continue;
			}
			const auto &runs = hit.runs;
			if (!replacement.materials || runs.size() != replacement.materials->run_count || runs.empty() ||
					runs.size() > D3D12_RAYTRACING_MAX_GEOMETRIES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE - scene->geometry.size() + 1)
				return {};
			// Hidden slots always contain the same inactive triangle. A live
			// native slot would require its own proof of index stability.
			if (!replacement.slot && original.empty() && std::ranges::all_of(replacements.subspan(1),
					[](const auto &part) { return std::holds_alternative<Hidden>(part.surface); }))
				scene->update = std::make_shared<BottomUpdate>(captured->layout, geometry.Flags, input.VertexCount,
					UINT(input.VertexBuffer.StrideInBytes), runs);
			// Keep the first draw in its native slot. Only the private hit table
			// can address additional geometries, all sourced from that same slot.
			auto part = geometry;
			for (UINT draw = 0; draw < runs.size(); ++draw) {
				const auto indices = runs[draw]->Values();
				const UINT slot = draw ? UINT(scene->geometry.size()) : replacement.slot;
				auto &range = part.Triangles;
				range.IndexCount = UINT(indices.size());
				HitGeometry::Draw window{draw, 0, input.VertexCount};
				if (captured->layout == CapturedMesh::Layout::PerDraw16) {
					const auto [low, high] = runs[draw]->VertexBounds();
					// Four vertices preserve 16-byte SRV alignment for every DWORD stride.
					window.first_vertex = low & ~3u;
					if (high - window.first_vertex > UINT16_MAX)
						return {};
					range.VertexBuffer.StartAddress = captured->positions.view.BufferLocation +
						UINT64(window.first_vertex) * range.VertexBuffer.StrideInBytes;
					range.VertexCount = high - window.first_vertex + 1;
					range.IndexFormat = DXGI_FORMAT_R16_UINT;
					local_indices.push_back({slot, local_words, indices});
					local_words += ((UINT64(indices.size()) + 7) / 8) * 4;
				} else if (range.IndexBuffer % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT) {
					local_indices.push_back({slot, local_words, indices});
					local_words += (indices.size() + 3) & ~size_t(3);
				}
				if (draw) {
					scene->geometry.push_back(part);
					scene->appended_sources.push_back(replacement.slot);
				} else {
					geometry = part;
				}
				scene->hits.emplace(slot, HitGeometry{0, {}, replacement.materials, hit.packed, captured->positions, window});
				if (range.IndexFormat == DXGI_FORMAT_R32_UINT)
					range.IndexBuffer += indices.size_bytes();
			}
			continue;
		}
		if (std::holds_alternative<Hidden>(replacement.surface)) {
			hidden = true;
			if (scene->update)
				scene->update->hidden_flags.push_back(geometry.Flags);
			tri = {};
			tri.VertexCount = 3;
			tri.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			tri.VertexBuffer.StrideInBytes = 12;
			continue;
		}
		const auto &mesh = std::get<TriangleMesh>(replacement.surface);
		if (!mesh.positions || !mesh.selection.indices)
			return {};
		const auto &view = mesh.xyz;
		auto buffer = mesh.positions->GetDesc();
		UINT64 address = mesh.positions->GetGPUVirtualAddress();
		if (buffer.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !address || view.BufferLocation < address ||
				view.BufferLocation % 4 || view.StrideInBytes < 12 || view.StrideInBytes % 4 ||
				!view.SizeInBytes || view.SizeInBytes % view.StrideInBytes ||
				view.SizeInBytes > buffer.Width || view.BufferLocation - address > buffer.Width - view.SizeInBytes)
			return {};
		tri.VertexBuffer = {view.BufferLocation, view.StrideInBytes};
		tri.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
		tri.VertexCount = view.SizeInBytes / view.StrideInBytes;
		tri.IndexCount = mesh.selection.indices;
		tri.IndexFormat = DXGI_FORMAT_R32_UINT;
		if (mesh.hit_attributes) {
			if (1 + mesh.selection.runs.size() + UINT64(tri.IndexCount) > UINT_MAX / sizeof(UINT))
				return {};
			words = (words + 3) & ~3ull;
			HitGeometry hit{words * sizeof(UINT), {}, replacement.materials, {}, {replacement.materials ? mesh.positions : nullptr, mesh.xyz}};
			hit.runs.reserve(mesh.selection.runs.size());
			for (const auto &run : mesh.selection.runs)
				hit.runs.push_back(run.packed);
			scene->hits.emplace(replacement.slot, std::move(hit));
			words += 1 + mesh.selection.runs.size();
		}
		words += tri.IndexCount;
	}
	for (auto &[slot, hit] : scene->hits)
		if (hit.materials && !hit.draw && hit.materials->run_count != hit.runs.size())
			hit.materials.reset();
	UINT64 primitives = 0;
	for (auto &geometry : scene->geometry) {
		if (geometry.Type != D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES)
			return {};
		auto &tri = geometry.Triangles;
		primitives += (tri.IndexCount ? tri.IndexCount : tri.VertexCount) / 3;
	}
	if (primitives > D3D12_RAYTRACING_MAX_PRIMITIVES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE)
		return {};

	// The immutable blocks fix the version, range, base vertex and packing
	// windows. Only the per-draw R16 layout owns every packed index here.
	auto &update = scene->update;
	if (update && previous && previous->layout == update->layout && previous->flags == update->flags &&
			previous->vertices == update->vertices && previous->stride == update->stride &&
			previous->hidden_flags == update->hidden_flags && previous->runs == update->runs)
		scene->update_source = previous->result;

	// One inactive triangle preserves the slot without reading hidden native buffers.
	constexpr float inactive[9] = {std::numeric_limits<float>::quiet_NaN()};
	UINT64 remaining = budget;
	if (local_words)
		words = (words + 3) & ~3ull;
	if (words || local_words || hidden) {
		UINT *mapped = nullptr;
		if (scene->update_source && previous->packed) {
			if (previous->packed_bytes > remaining)
				return {};
			remaining -= previous->packed_bytes;
			scene->upload = previous->packed;
		} else {
			if (!acquire(context, remaining, scene->upload, (words + local_words) * sizeof(UINT) + (hidden ? sizeof(inactive) : 0),
					D3D12_RESOURCE_STATE_GENERIC_READ))
				return {};
			D3D12_RANGE no_read = {};
			if (FAILED(scene->upload->Map(0, &no_read, reinterpret_cast<void**>(&mapped))))
				return {};
			if (hidden)
				memcpy(mapped + words + local_words, inactive, sizeof(inactive));
		}
		if (update && update->layout == CapturedMesh::Layout::PerDraw16) {
			update->packed = scene->upload;
			update->packed_bytes = budget - remaining;
		}
		const UINT64 address = scene->upload->GetGPUVirtualAddress();
		for (const auto &[slot, offset, indices] : local_indices) {
			auto &hit = scene->hits.at(slot);
			hit.packed = scene->upload;
			scene->geometry[slot].Triangles.IndexBuffer = address + (words + offset) * sizeof(UINT);
			if (!mapped)
				continue;
			if (scene->geometry[slot].Triangles.IndexFormat == DXGI_FORMAT_R32_UINT) {
				memcpy(mapped + words + offset, indices.data(), indices.size_bytes());
				continue;
			}
			auto *dst = reinterpret_cast<UINT16*>(mapped + words + offset);
			for (UINT vertex : indices)
				*dst++ = UINT16(vertex - hit.draw->first_vertex);
			if (indices.size() & 1)
				*dst = 0;
		}
		UINT64 written = 0;
		for (auto &replacement : replacements) {
			auto &tri = scene->geometry[replacement.slot].Triangles;
			if (std::holds_alternative<Hidden>(replacement.surface)) {
				tri.VertexBuffer.StartAddress = address + (words + local_words) * sizeof(UINT);
				continue;
			}
			const auto *mesh = std::get_if<TriangleMesh>(&replacement.surface);
			if (!mesh)
				continue;
			if (mesh->hit_attributes) {
				auto &hit = scene->hits.at(replacement.slot);
				hit.packed = scene->upload;
				auto &base = hit.address;
				written = base / sizeof(UINT);
				base += address;
				mapped[written++] = UINT(mesh->selection.runs.size());
				for (const auto &run : mesh->selection.runs)
					mapped[written++] = run.first_primitive;
			}
			tri.IndexBuffer = address + written * sizeof(UINT);
			if (!mesh->remapped.empty() && mesh->remapped.size() == tri.IndexCount &&
					std::ranges::all_of(mesh->remapped, [&](UINT v) { return v < tri.VertexCount; })) {
				memcpy(mapped + written, mesh->remapped.data(), mesh->remapped.size_bytes());
			} else if (!mesh->remapped.empty() || !mesh->selection.CopyIndices(tri.VertexCount, {mapped + written, tri.IndexCount})) {
				scene->upload->Unmap(0, nullptr);
				return {};
			}
			written += tri.IndexCount;
		}
		if (mapped)
			scene->upload->Unmap(0, nullptr);
	}

	auto &bottom = scene->blas.Inputs;
	bottom.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	bottom.NumDescs = UINT(scene->geometry.size());
	bottom.pGeometryDescs = scene->geometry.data();
	budget = remaining;
	return scene;
}

bool BottomLevel::Allocate(const SceneDevice &context, UINT64 &budget, const AccelerationStructure *predecessor)
{
	const auto flags = blas.Inputs.Flags;
	if (update) {
		blas.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	}
	for (;;) {
		UINT64 remaining = budget;
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
		context.device->GetRaytracingAccelerationStructurePrebuildInfo(&blas.Inputs, &info);
		const auto required = update_source ? info.UpdateScratchDataSizeInBytes : info.ScratchDataSizeInBytes;
		if (acquire(context, remaining, bottom, info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) &&
				PrepareScratch(context, remaining, required, predecessor)) {
			budget = remaining;
			break;
		}
		if (!update)
			return false;
		bottom.reset();
		update.reset();
		update_source.reset();
		blas.Inputs.Flags = flags;
	}
	if (update)
		update->result = bottom;
	if (update_source) {
		blas.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
		blas.SourceAccelerationStructureData = update_source->GetGPUVirtualAddress();
	}
	blas.DestAccelerationStructureData = bottom->GetGPUVirtualAddress();
	blas.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
	return true;
}

bool BottomLevel::EnableSizeQuery(ID3D12Device5 *device, UINT64 &budget)
{
	return allocate(device, budget, size, sizeof(UINT64), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
}

void AccelerationStructure::OrderBuild(ID3D12GraphicsCommandList4 *list, ID3D12Resource *result) const
{
	D3D12_RESOURCE_BARRIER barriers[2] = {};
	barriers[0].Type = barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	barriers[0].UAV.pResource = scratch.get();
	barriers[1].UAV.pResource = result;
	list->ResourceBarrier(2, barriers);
}

void BottomLevel::Record(ID3D12GraphicsCommandList4 *list, ID3D12Resource *readback, UINT64 offset) const
{
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC query = {};
	if (readback && size) {
		query.DestBuffer = size->GetGPUVirtualAddress();
		query.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE;
	}
	list->BuildRaytracingAccelerationStructure(&blas, query.DestBuffer ? 1 : 0, query.DestBuffer ? &query : nullptr);
	OrderBuild(list, bottom.get());
	if (query.DestBuffer) {
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Transition = {size.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
		list->ResourceBarrier(1, &barrier);
		list->CopyBufferRegion(readback, offset, size.Get(), 0, sizeof(UINT64));
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->ResourceBarrier(1, &barrier);
	}
}

std::unique_ptr<PrivateScene> PrivateScene::Prepare(const SceneDevice &context, const InstanceInput &input,
		std::span<const InstancePatch> changes, UINT64 &budget, const SkinGuard *guard,
		std::unique_ptr<BottomLevel> combined)
{
	auto *device = context.device;
	using Instance = D3D12_RAYTRACING_INSTANCE_DESC;
	struct Patch {
		Instance expected;
		UINT64 replacement;
		UINT row, contribution_flags;
	};
	static_assert(sizeof(Instance) == 64 && offsetof(Instance, AccelerationStructure) == 56);
	static_assert(sizeof(Patch) == 80 && offsetof(Patch, row) == 72);
	if (!device || device->GetNodeCount() != 1 || !input.buffer || !input.count || changes.empty() ||
			changes.size() > 64 * D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION ||
			input.offset % D3D12_RAYTRACING_INSTANCE_DESCS_BYTE_ALIGNMENT)
		return {};
	const bool search = changes.front().match != InstancePatch::Match::FullRow;
	const bool live = changes.front().match == InstancePatch::Match::LiveContribution;
	if (combined && (changes.size() != 1 || &changes.front().replacement != combined.get()))
		return {};
	const bool distinct = live || changes.front().match == InstancePatch::Match::DistinctAddresses;
	const UINT extra = search && !distinct ? UINT(changes.size() - 1) : 0;
	const bool remap = search && changes.front().private_contribution.has_value();
	if (distinct && (changes.size() > 64 || live != remap))
		return {};
	if ((remap && extra) || extra >= 64 || input.count > D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE - extra)
		return {};
	auto desc = input.buffer->GetDesc();
	UINT64 row_bytes = UINT64(input.count) * sizeof(Instance);
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || input.offset > desc.Width ||
			row_bytes > desc.Width - input.offset)
		return {};
	UINT next = 0;
	std::set<UINT64> addresses;
	for (const auto &change : changes) {
		if (distinct && (!addresses.insert(change.expected.AccelerationStructure).second ||
				(live && change.expected.InstanceContributionToHitGroupIndex)))
			return {};
		if (!change.replacement.Address() || (!change.private_contribution && !change.replacement.appended_sources.empty()) ||
				change.match != changes.front().match ||
				change.private_contribution.has_value() != changes.front().private_contribution.has_value() ||
				(change.private_contribution && *change.private_contribution > 0xffffff) ||
				(search && (change.row || (!distinct && change.expected.AccelerationStructure != changes.front().expected.AccelerationStructure))))
			return {};
		if ((!search && (change.row < next || change.row >= input.count || !change.expected.InstanceMask)) ||
				!change.expected.AccelerationStructure ||
				change.expected.AccelerationStructure % D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT)
			return {};
		next = change.row + 1;
	}

	auto scene = std::unique_ptr<PrivateScene>(new PrivateScene);
	scene->source_offset = input.offset;
	scene->source = input.buffer;
	scene->snapshot = input.snapshot;
	scene->live_contribution = live;
	scene->distinct_addresses = distinct;
	auto &top = scene->tlas.Inputs;
	top.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	top.NumDescs = input.count + extra;
	const UINT bytes = top.NumDescs * sizeof(Instance);
	scene->guard_offset = guard || remap ? bytes : 0;
	if (guard)
		scene->predicate = guard->predicate;
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
	device->GetRaytracingAccelerationStructurePrebuildInfo(&top, &info);
	UINT64 remaining = budget;
	// Only a BLAS owned and recorded here has an ordered scratch lifetime.
	scene->combined = std::move(combined);
	if (!scene->PrepareScratch(context, remaining, info.ScratchDataSizeInBytes, scene->combined.get()))
		return {};
	if (!acquire(context, remaining, scene->top, info.ResultDataMaxSizeInBytes, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE) ||
			!acquire(context, remaining, scene->rows, bytes + (scene->guard_offset ? sizeof(UINT64) * (live ? changes.size() : 1) : 0), D3D12_RESOURCE_STATE_COPY_DEST) ||
			!acquire(context, remaining, scene->patches, changes.size() * sizeof(Patch), D3D12_RESOURCE_STATE_GENERIC_READ))
		return {};
	scene->patch_count = UINT(changes.size());
	scene->source_count = input.count;
	scene->results.reserve(changes.size());
	D3D12_RANGE no_read = {};
	Patch *mapped;
	if (FAILED(scene->patches->Map(0, &no_read, reinterpret_cast<void**>(&mapped))))
		return {};
	for (const auto &change : changes) {
		const UINT contribution = change.expected.InstanceContributionToHitGroupIndex;
		scene->results.push_back({search ? UINT_MAX : change.row, change.replacement.blas.Inputs.NumDescs,
			change.replacement.appended_sources, change.replacement.bottom, contribution, change.private_contribution});
		*mapped++ = {change.expected, change.replacement.Address(), change.row,
			(UINT(change.expected.Flags) << 24) | change.private_contribution.value_or(contribution)};
	}
	scene->patches->Unmap(0, nullptr);
	top.InstanceDescs = scene->rows->GetGPUVirtualAddress();
	scene->tlas.DestAccelerationStructureData = scene->top->GetGPUVirtualAddress();
	scene->tlas.ScratchAccelerationStructureData = scene->scratch->GetGPUVirtualAddress();
	if (context.pool) {
		std::lock_guard guard(context.pool->lock);
		scene->root = context.pool->root;
		scene->patch = context.pool->patch;
	}
	if (!scene->patch) {
		if (FAILED(device->CreateRootSignature(0, ray_instance_shader, sizeof(ray_instance_shader), IID_PPV_ARGS(&scene->root))))
			return {};
		D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline = {};
		pipeline.pRootSignature = scene->root.Get();
		pipeline.CS = {ray_instance_shader, sizeof(ray_instance_shader)};
		if (FAILED(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&scene->patch))))
			return {};
		if (context.pool) {
			std::lock_guard guard(context.pool->lock);
			context.pool->root = scene->root;
			context.pool->patch = scene->patch;
		}
	}
	budget = remaining;
	return scene;
}

void PrivateScene::Record(ID3D12GraphicsCommandList4 *list) const
{
	if (combined)
		combined->Record(list);
	list->CopyBufferRegion(rows.get(), 0, source.Get(), source_offset,
		UINT64(source_count) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
	// Keep the decision with this TLAS even when a later pass reuses the predicate.
	if (predicate)
		list->CopyBufferRegion(rows.get(), guard_offset, predicate.get(), 0, sizeof(UINT64));
	auto transition = [&](D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Transition = {rows.get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
		list->ResourceBarrier(1, &barrier);
	};
	transition(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	list->SetPipelineState(patch.Get());
	list->SetComputeRootSignature(root.Get());
	const bool search = results.front().row == UINT_MAX;
	const UINT layout[] = {patch_count, predicate ? guard_offset : 0, search ? source_count : 0,
		search && results.front().private_contribution ? guard_offset : 0, live_contribution ? 1u : distinct_addresses ? 2u : 0u};
	list->SetComputeRoot32BitConstants(0, ARRAYSIZE(layout), layout, 0);
	list->SetComputeRootShaderResourceView(1, patches->GetGPUVirtualAddress());
	list->SetComputeRootUnorderedAccessView(2, tlas.Inputs.InstanceDescs);
	list->Dispatch((patch_count + 511) / 512, 1, 1);
	transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	list->BuildRaytracingAccelerationStructure(&tlas, 0, nullptr);
	OrderBuild(list, top.get());
	transition(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
}

static bool probe_format(DXGI_FORMAT format, bool integer)
{
	if (integer)
		return format == DXGI_FORMAT_R32_UINT;
	switch (format) {
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
	case DXGI_FORMAT_R16G16B16A16_FLOAT:
	case DXGI_FORMAT_BC1_UNORM:
	case DXGI_FORMAT_BC1_UNORM_SRGB:
	case DXGI_FORMAT_BC3_UNORM:
	case DXGI_FORMAT_BC3_UNORM_SRGB:
	case DXGI_FORMAT_BC5_UNORM:
	case DXGI_FORMAT_BC6H_UF16:
	case DXGI_FORMAT_BC7_UNORM:
	case DXGI_FORMAT_BC7_UNORM_SRGB:
		return true;
	default:
		return false;
	}
}

std::unique_ptr<MaterialProbe> MaterialProbe::Record(ID3D12Device5 *device, ID3D12GraphicsCommandList4 *list,
		const PrivateScene &scene, ID3D12Resource *readback, UINT64 offset, UINT64 &budget)
{
	const auto *bottom = scene.Combined();
	if (!bottom)
		return {};
	D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
	if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) ||
			options.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_2)
		return {};
	constexpr UINT batch_limit = 32;
	D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, capacity + 2 * batch_limit,
		D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
	auto probe = std::unique_ptr<MaterialProbe>(new MaterialProbe);
	UINT total = 0;
	for (UINT slot = 0; slot < bottom->GeometryCount(); ++slot) {
		const auto *materials = bottom->Materials(slot);
		if (!materials)
			continue;
		for (const auto &[source, runs] : materials->Columns()) {
			if (runs.empty() || runs.size() > 64)
				continue;
			const bool integer = runs.front().view.Format == DXGI_FORMAT_R32_UINT;
			if (!std::ranges::all_of(runs, [&](const auto &run) { return probe_format(run.view.Format, integer); }))
				continue;
			for (const auto &[channel, uv] : materials->coordinates.Channels()) {
				if (runs.size() > capacity - total || probe->batches.size() == batch_limit)
					break;
				if (!probe->heap && FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&probe->heap))))
					return {};
				const UINT start = total + 2 * UINT(probe->batches.size());
				const HitTextureRange map{source, start + 2, runs.front().source};
				auto surface = bottom->WriteHitSurface(device, slot, channel,
					{probe->heap.Get(), {&map, 1}, UINT(runs.size()), start, start + 1});
				if (!surface)
					continue;
				probe->surfaces.push_back(std::move(*surface));
				probe->batches.push_back({slot, channel, UINT(runs.size()), source, integer});
				total += UINT(runs.size());
			}
		}
	}
	if (!total || FAILED(device->CreateRootSignature(0, ray_material_shader, sizeof(ray_material_shader),
			IID_PPV_ARGS(&probe->root))))
		return {};
	for (const auto &batch : probe->batches) {
		auto &pipeline = probe->shaders[batch.integer];
		if (pipeline)
			continue;
		D3D12_COMPUTE_PIPELINE_STATE_DESC state{};
		state.pRootSignature = probe->root.Get();
		state.CS = batch.integer ? D3D12_SHADER_BYTECODE{ray_material_uint_shader, sizeof(ray_material_uint_shader)} :
			D3D12_SHADER_BYTECODE{ray_material_shader, sizeof(ray_material_shader)};
		if (FAILED(device->CreateComputePipelineState(&state, IID_PPV_ARGS(&pipeline))))
			return {};
	}
	static_assert(sizeof(Result) == 32);
	const UINT64 size = total * sizeof(Result);
	if (!allocate(device, budget, probe->output, size, D3D12_RESOURCE_STATE_COMMON))
		return {};
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {scene.Instances(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
	list->ResourceBarrier(1, &barrier);
	list->SetDescriptorHeaps(1, probe->heap.GetAddressOf());
	list->SetComputeRootSignature(probe->root.Get());
	list->SetComputeRootShaderResourceView(1, scene.Address());
	list->SetComputeRootShaderResourceView(2, scene.Instances()->GetGPUVirtualAddress());
	list->SetComputeRootUnorderedAccessView(5, probe->output->GetGPUVirtualAddress());
	auto handle = probe->heap->GetGPUDescriptorHandleForHeapStart();
	const UINT step = device->GetDescriptorHandleIncrementSize(desc.Type);
	UINT first = 0;
	for (size_t i = 0; i < probe->batches.size(); ++i) {
		const auto &batch = probe->batches[i];
		const auto &surface = probe->surfaces[i];
		const auto &uv = surface.layout;
		const UINT constants[] = {UINT(bottom->Address()), UINT(bottom->Address() >> 32), scene.InstanceCount(), batch.slot,
			uv.stride, uv.offset, uv.half_precision, batch.count, uv.position_stride, first};
		list->SetPipelineState(probe->shaders[batch.integer].Get());
		list->SetComputeRoot32BitConstants(0, ARRAYSIZE(constants), constants, 0);
		list->SetComputeRootShaderResourceView(3, surface.address);
		list->SetComputeRootDescriptorTable(4, handle);
		list->Dispatch(1, 1, 1);
		handle.ptr += UINT64(step) * (2 + batch.count);
		first += batch.count;
	}
	std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
	list->ResourceBarrier(1, &barrier);
	barrier.Transition = {probe->output.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
		D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
	list->ResourceBarrier(1, &barrier);
	list->CopyBufferRegion(readback, offset, probe->output.Get(), 0, size);
	return probe;
}

std::shared_ptr<DispatchProgram> DispatchProgram::Create(ID3D12Device5 *device)
{
	D3D12_FEATURE_DATA_D3D12_OPTIONS5 options = {};
	if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options, sizeof(options))) ||
			options.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
		return {};
	std::shared_ptr<DispatchProgram> program(new DispatchProgram);
	D3D12_INDIRECT_ARGUMENT_DESC action = {D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS};
	D3D12_COMMAND_SIGNATURE_DESC signature = {sizeof(D3D12_DISPATCH_RAYS_DESC), 1, &action};
	if (FAILED(device->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&program->command))) ||
			FAILED(device->CreateRootSignature(0, ray_dispatch_shader, sizeof(ray_dispatch_shader), IID_PPV_ARGS(&program->root))))
		return {};
	D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline = {};
	pipeline.pRootSignature = program->root.Get();
	pipeline.CS = {ray_dispatch_shader, sizeof(ray_dispatch_shader)};
	if (!create_table_signature(device, program->root.Get(), program->bind_tables, true) ||
			FAILED(device->CreateComputePipelineState(&pipeline, IID_PPV_ARGS(&program->check))))
		return {};
	return program;
}

static bool contains_table(ID3D12Resource *buffer, UINT64 address, UINT64 bytes)
{
	if (!buffer || !bytes || address % D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT)
		return false;
	const auto desc = buffer->GetDesc();
	const UINT64 base = buffer->GetGPUVirtualAddress();
	return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
		base && address >= base && bytes <= desc.Width && address - base <= desc.Width - bytes;
}

static bool valid_record(ShaderRecord record, UINT64 bytes, bool prefix = false)
{
	const auto checked = record.expected.size();
	if (checked < D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES || bytes > D3D12_RAYTRACING_MAX_SHADER_RECORD_STRIDE ||
			(prefix ? checked > bytes : checked != bytes) || (bytes | checked) % sizeof(UINT))
		return false;
	UINT end = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;
	for (const auto &change : record.changes) {
		if (!change.value || change.offset < end || change.offset % sizeof(UINT64) || change.offset > checked - sizeof(UINT64))
			return false;
		end = change.offset + sizeof(UINT64);
	}
	return true;
}

static void write_record(BYTE *dst, ShaderRecord record)
{
	memcpy(dst, record.expected.data(), record.expected.size());
	for (const auto &change : record.changes)
		memcpy(dst + change.offset, &change.value, sizeof(change.value));
}

struct RequiredRow {
	UINT row, mask;
	UINT64 address;
};
static_assert(sizeof(RequiredRow) == 16 && offsetof(RequiredRow, address) == 8);

struct ResolvedHit {
	UINT source, instance;
	HitRecord record;
	bool edited;
};

struct HitPatch {
	UINT source, destination, offset;
	UINT16 count, instance;
};
static_assert(sizeof(HitPatch) == 16 && HitRecord::max_variants <= UINT16_MAX);

static bool resolve_hits(std::span<const HitTrace> traces, UINT rows, const auto &patches, UINT64 count, UINT64 stride,
		std::map<UINT, ResolvedHit> &hits, std::vector<RequiredRow> &required)
{
	auto patch = patches.begin();
	const bool search = patch->row == UINT_MAX;
	const bool isolated = patch->private_contribution.has_value();
	if (search && !isolated)
		return false;
	for (const auto &trace : traces)
		if (trace.instances.size() != rows || trace.mask > 255 || trace.contribution > 15 || trace.multiplier > 65535)
			return false;
	for (UINT i = 0; i < rows; ++i) {
		const auto &row = traces.front().instances[i];
		if (search)
			patch = patches.begin() + i;
		while (patch != patches.end() && patch->row < i)
			++patch;
		const bool patched = search || (patch != patches.end() && patch->row == i);
		const bool remap = isolated && patched;
		if (remap && (patch->contribution != row.contribution || *patch->private_contribution < count))
			return false;
		size_t geometries = 0;
		UINT mask = 0;
		for (const auto &trace : traces) {
			const auto &instance = trace.instances[i];
			if ((search && (instance.mask != 255 || instance.access != HitInstance::Access::RequireReplacement)) ||
					instance.contribution > 0xffffff || instance.mask > 255 ||
					instance.mask != row.mask || instance.contribution != row.contribution)
				return false;
			if (!(trace.mask & instance.mask))
				continue;
			const UINT64 first = UINT64(instance.contribution) + trace.contribution;
			if (instance.access == HitInstance::Access::NativeTable) {
				if (!isolated || patched || !instance.geometry.empty() || first >= count)
					return false;
				continue;
			}
			if (instance.geometry.empty() || (geometries && instance.geometry.size() != geometries) ||
					instance.geometry.size() > D3D12_RAYTRACING_MAX_GEOMETRIES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE ||
					(remap && instance.geometry.size() != patch->geometries))
				return false;
			geometries = instance.geometry.size();
			const size_t native = geometries - (remap ? patch->appended_sources.size() : 0);
			if (first + (native - 1) * trace.multiplier >= count)
				return false;
			UINT64 destination = remap ? UINT64(*patch->private_contribution) + trace.contribution : first;
			if (destination + (geometries - 1) * trace.multiplier >= UINT_MAX / stride)
				return false;
			bool edited = false;
			for (size_t slot = 0; slot < geometries; ++slot) {
				const auto &record = instance.geometry[slot];
				const auto source = slot < native ? slot : patch->appended_sources[slot - native];
				const UINT64 index = first + source * trace.multiplier;
				if (remap || !record.variants.empty()) {
					if (record.variants.empty() || record.variants.size() > (remap ? HitRecord::max_variants : 1))
						return false;
					bool changed = false;
					for (const auto &variant : record.variants) {
						if (!valid_record(variant, stride, remap))
							return false;
						changed |= !variant.changes.empty();
					}
					if (isolated && !patched && changed)
						return false;
					edited |= changed;
					auto [it, inserted] = hits.try_emplace(UINT(destination), ResolvedHit{UINT(index), search ? i : 0, record, changed});
					if (hits.size() > 256 || (!inserted && (it->second.source != index || (search && it->second.instance != i) ||
							!std::ranges::equal(it->second.record.variants, record.variants, [](auto &a, auto &b) {
								return std::ranges::equal(a.expected, b.expected) && std::ranges::equal(a.changes, b.changes);
							}))))
						return false;
				}
				destination += trace.multiplier;
			}
			if (remap || (edited && instance.access == HitInstance::Access::RequireReplacement))
				mask |= instance.mask & trace.mask;
		}
		if (mask) {
			if (!patched || patch->geometries != geometries)
				return false;
			if (!search)
				required.push_back({i, mask << 24, patch->bottom->GetGPUVirtualAddress()});
		}
	}
	if (isolated)
		return search ? !hits.empty() : !required.empty();
	// Check native users after collecting edits so aliases are independent of
	// instance and call order. A zero multiplier aliases every geometry.
	for (const auto &trace : traces) {
		for (const auto &instance : trace.instances) {
			if (!(trace.mask & instance.mask))
				continue;
			UINT index = instance.contribution + trace.contribution;
			auto hit = hits.lower_bound(index);
			for (const auto &record : instance.geometry) {
				while (hit != hits.end() && hit->first < index)
					++hit;
				if (hit == hits.end())
					break;
				if (hit->first == index && hit->second.edited && record.variants.empty())
					return false;
				index += trace.multiplier;
			}
		}
	}
	return !hits.empty();
}

static constexpr UINT table_alignment = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;
static constexpr UINT private_args_offset = (sizeof(D3D12_DISPATCH_RAYS_DESC) + table_alignment - 1) & ~(table_alignment - 1);
static_assert(offsetof(D3D12_DISPATCH_RAYS_DESC, Width) + 3 * sizeof(UINT) == dispatch_offset);
static_assert(table_command_size <= private_args_offset);

struct GuardedDispatch::Plan {
	std::map<UINT, ResolvedHit> hits;
	std::vector<RequiredRow> checks;
	Layout layout = {};
	UINT aligned, first_variant, check_offset, bytes, hit_offset;

	bool Resolve(const D3D12_DISPATCH_RAYS_DESC &desc, const PrivateScene &scene, ShaderRecord raygen,
			std::span<const HitTrace> traces, bool live)
	{
		const auto &rg = desc.RayGenerationShaderRecord;
		const auto &ht = desc.HitGroupTable;
		const bool isolated = scene.results.front().private_contribution.has_value();
		if (!valid_record(raygen, rg.SizeInBytes, live) || (live && !isolated) ||
				(isolated && (traces.empty() || raygen.changes.empty())))
			return false;
		const bool search = scene.results.front().row == UINT_MAX;
		const UINT rows = traces.empty() || search ? 0 : scene.InstanceCount();
		if (!traces.empty() && (ht.SizeInBytes > UINT_MAX || ht.StrideInBytes > D3D12_RAYTRACING_MAX_SHADER_RECORD_STRIDE ||
				!ht.StrideInBytes || ht.StrideInBytes % D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT ||
				ht.SizeInBytes % ht.StrideInBytes ||
				!resolve_hits(traces, search ? scene.patch_count : rows, scene.results, ht.SizeInBytes / ht.StrideInBytes, ht.StrideInBytes, hits, checks)))
			return false;
		if (raygen.changes.empty() && std::ranges::none_of(hits, [](const auto &hit) { return hit.second.edited; }))
			return false;

		aligned = (UINT(rg.SizeInBytes) + table_alignment - 1) & ~(table_alignment - 1);
		const UINT first_patch = 2 * (private_args_offset + aligned);
		const UINT stride = hits.empty() ? 0 : UINT(ht.StrideInBytes);
		const UINT64 table_bytes = hits.empty() ? 0 : (std::max)(ht.SizeInBytes, UINT64(hits.rbegin()->first + 1) * stride);
		hit_offset = private_args_offset + (live ? aligned : 0);
		if (table_bytes > UINT_MAX - hit_offset)
			return false;
		first_variant = first_patch + UINT(hits.size()) * sizeof(HitPatch);
		UINT instance_offset = first_variant;
		for (const auto &[_, hit] : hits)
			for (const auto &variant : hit.record.variants)
				instance_offset += sizeof(UINT) + 2 * UINT(variant.expected.size());
		check_offset = instance_offset + rows * sizeof(UINT);
		bytes = check_offset + UINT(checks.size()) * sizeof(RequiredRow);
		layout = {dispatch_offset, private_args_offset, UINT(rg.SizeInBytes), first_patch, stride, UINT(hits.size()),
			instance_offset, rows, scene.guard_offset, UINT(checks.size()), 0,
			hits.empty() ? 0 : UINT(ht.SizeInBytes), UINT(table_bytes), live ? UINT(raygen.expected.size()) : 0,
			scene.live_contribution ? scene.guard_offset + 4u : 0};
		return true;
	}

	void Write(BYTE *data, const D3D12_DISPATCH_RAYS_DESC &desc, const PrivateScene &scene, ShaderRecord raygen,
			std::span<const HitTrace> traces, UINT64 plan, UINT64 output) const
	{
		const UINT rg_offset = 2 * private_args_offset;
		auto edited = desc;
		edited.RayGenerationShaderRecord.StartAddress = layout.live_prefix ? output + private_args_offset : plan + rg_offset + aligned;
		if (layout.table_bytes) {
			edited.HitGroupTable.StartAddress = output + hit_offset;
			edited.HitGroupTable.SizeInBytes = layout.table_bytes;
		}
		memcpy(data, &desc, sizeof(desc));
		memcpy(data + private_args_offset, &edited, sizeof(edited));
		memcpy(data + rg_offset, raygen.expected.data(), raygen.expected.size());
		write_record(data + rg_offset + aligned, raygen);
		const UINT first_patch = layout.first_patch, stride = layout.hit_stride;
		const UINT instance_offset = layout.instance_offset, rows = layout.instance_count;
		auto *patch = reinterpret_cast<HitPatch*>(data + first_patch);
		UINT offset = first_variant;
		for (const auto &[index, hit] : hits) {
			*patch++ = {hit.source * stride, index * stride, offset, UINT16(hit.record.variants.size()), UINT16(hit.instance)};
			for (const auto &variant : hit.record.variants) {
				const UINT prefix = UINT(variant.expected.size());
				memcpy(data + offset, &prefix, sizeof(prefix));
				offset += sizeof(prefix);
				memcpy(data + offset, variant.expected.data(), prefix);
				write_record(data + offset + prefix, variant);
				offset += 2 * prefix;
			}
		}
		for (UINT i = 0; i < rows; ++i) {
			const auto &row = traces.front().instances[i];
			UINT packed = (row.mask << 24) | row.contribution;
			memcpy(data + instance_offset + i * sizeof(UINT), &packed, sizeof(packed));
		}
		if (scene.results.front().private_contribution && rows) {
			for (const auto &patch : scene.results) {
				UINT packed = (traces.front().instances[patch.row].mask << 24) | *patch.private_contribution;
				memcpy(data + instance_offset + patch.row * sizeof(UINT), &packed, sizeof(packed));
			}
		}
		if (!checks.empty())
			memcpy(data + check_offset, checks.data(), checks.size() * sizeof(RequiredRow));
	}
};

std::unique_ptr<GuardedDispatch> GuardedDispatch::Prepare(ID3D12Device5 *device, std::shared_ptr<DispatchProgram> program,
		const DispatchInput &input, ShaderRecord raygen, std::span<const HitTrace> traces, UINT64 &budget)
{
	const auto &desc = input.expected;
	const auto &rg = desc.RayGenerationShaderRecord;
	const auto &ht = desc.HitGroupTable;
	if (!program || !desc.Width || !desc.Height || !desc.Depth ||
			!contains_table(input.raygen, rg.StartAddress, rg.SizeInBytes) ||
			(!traces.empty() && !contains_table(input.hits, ht.StartAddress, ht.SizeInBytes)))
		return {};
	if (input.arguments) {
		const auto args = input.arguments->GetDesc();
		if (!(input.argument_state & D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT) ||
				(!(input.argument_state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) &&
					(input.argument_state != D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT ||
						input.arguments == input.raygen || input.arguments == input.hits)) ||
				args.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || (args.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
				input.argument_offset % 4 || args.Width < sizeof(desc) || input.argument_offset > args.Width - sizeof(desc))
			return {};
	} else if (input.argument_offset)
		return {};
	Plan compiled;
	if (!compiled.Resolve(desc, input.scene, raygen, traces, false))
		return {};
	std::unique_ptr<GuardedDispatch> result(new GuardedDispatch);
	result->program = std::move(program);
	UINT64 remaining = budget;
	if (!acquire(device, remaining, result->plan, compiled.bytes, D3D12_RESOURCE_STATE_GENERIC_READ) ||
			!acquire(device, remaining, result->output, compiled.hit_offset + compiled.layout.table_bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
		return {};
	result->layout = compiled.layout;
	result->layout.argument_prefix = UINT(input.argument_offset & 15);
	result->raygen = input.raygen;
	if (compiled.layout.instance_count || input.scene.guard_offset)
		result->rows = input.scene.rows;
	result->raygen_address = rg.StartAddress;
	result->hit_address = compiled.hits.empty() ? rg.StartAddress : ht.StartAddress;
	result->hits = compiled.hits.empty() ? input.raygen : input.hits;
	result->arguments = input.arguments ? input.arguments : result->plan.get();
	result->argument_offset = input.argument_offset;
	result->transition_arguments = input.arguments && input.argument_state == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
	D3D12_RANGE no_read = {};
	BYTE *data;
	if (FAILED(result->plan->Map(0, &no_read, reinterpret_cast<void**>(&data))))
		return {};
	compiled.Write(data, desc, input.scene, raygen, traces, result->plan->GetGPUVirtualAddress(), result->output->GetGPUVirtualAddress());
	result->plan->Unmap(0, nullptr);
	budget = remaining;
	return result;
}

std::unique_ptr<GuardedDispatch> GuardedDispatch::PrepareIndirect(const SceneDevice &context, std::shared_ptr<DispatchProgram> program,
		ID3D12Resource *arguments, UINT64 offset, UINT64 &budget, UINT hit_capacity, UINT plan_bytes)
{
	if (plan_bytes < D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
		return {};
	const auto args = arguments->GetDesc();
	if (!program || offset % 4 || args.Width < sizeof(D3D12_DISPATCH_RAYS_DESC) || offset > args.Width - sizeof(D3D12_DISPATCH_RAYS_DESC))
		return {};
	std::unique_ptr<GuardedDispatch> result(new GuardedDispatch);
	UINT64 remaining = budget;
	if (!acquire(context, remaining, result->table_command, dispatch_offset + submission_bytes, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE) ||
			!acquire(context, remaining, result->plan, plan_bytes, D3D12_RESOURCE_STATE_GENERIC_READ) ||
			!acquire(context, remaining, result->output, private_args_offset + table_alignment + UINT64(hit_capacity), D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
		return {};
	D3D12_RANGE empty = {};
	if (FAILED(result->plan->Map(0, &empty, reinterpret_cast<void**>(&result->submitted))))
		return {};
	result->program = std::move(program);
	result->arguments = arguments;
	result->submission_offset = plan_bytes - submission_bytes;
	result->argument_offset = offset;
	result->transition_arguments = true;
	result->layout = {dispatch_offset, private_args_offset, table_alignment};
	result->layout.live_prefix = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES + sizeof(UINT64);
	result->Reset();
	budget = remaining;
	return result;
}

GuardedDispatch::~GuardedDispatch()
{
	if (submitted)
		plan->Unmap(0, nullptr);
}

void GuardedDispatch::SubmitLayout(const Layout &bindings, std::shared_ptr<ID3D12Resource> instances)
{
	static_assert(sizeof(Layout) == layout_words * sizeof(UINT));
	rows = std::move(instances);
	const UINT64 address = (rows ? rows.get() : plan.get())->GetGPUVirtualAddress();
	const UINT blocks = (bindings.table_bytes / 16 + 63) / 64;
	const D3D12_DISPATCH_ARGUMENTS grid{(std::min)(1 + blocks, UINT(D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)), 1, 1};
	auto *tail = submitted + submission_offset;
	memcpy(tail, &bindings, sizeof(bindings));
	memcpy(tail + sizeof(bindings), &address, sizeof(address));
	memcpy(tail + sizeof(bindings) + sizeof(address), &grid, sizeof(grid));
}

void GuardedDispatch::Reset()
{
	// No valid live record can match a zero byte length.
	memset(submitted, 0, dispatch_offset);
	SubmitLayout(layout);
}

void GuardedDispatch::BindRaygen(const D3D12_DISPATCH_RAYS_DESC &desc, std::span<const BYTE, 40> prefix, UINT64 table)
{
	auto edited = desc;
	edited.RayGenerationShaderRecord.StartAddress = output->GetGPUVirtualAddress() + private_args_offset;
	memcpy(submitted, &desc, dispatch_offset);
	memcpy(submitted + private_args_offset, &edited, dispatch_offset);
	auto *record = submitted + 2 * private_args_offset;
	memcpy(record, prefix.data(), prefix.size());
	memcpy(record + table_alignment, prefix.data(), D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
	memcpy(record + table_alignment + D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, &table, sizeof(table));
	SubmitLayout(layout);
}

bool GuardedDispatch::BindHits(const D3D12_DISPATCH_RAYS_DESC &desc, const PrivateScene &scene, ShaderRecord raygen,
		std::span<const HitTrace> traces)
{
	if (!submitted)
		return false;
	Plan compiled;
	if (!compiled.Resolve(desc, scene, raygen, traces, true) || compiled.bytes > submission_offset ||
			compiled.hit_offset + compiled.layout.table_bytes > output->GetDesc().Width) {
		Reset();
		return false;
	}
	compiled.Write(submitted, desc, scene, raygen, traces, plan->GetGPUVirtualAddress(), output->GetGPUVirtualAddress());
	SubmitLayout(compiled.layout, scene.rows);
	return true;
}

static constexpr auto table_read = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

void GuardedDispatch::Check(ID3D12GraphicsCommandList4 *list) const
{
	if (transition_arguments) {
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Transition = {arguments.Get(), 0, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT,
			table_command ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
		list->ResourceBarrier(1, &barrier);
	}
	list->SetComputeRootSignature(program->root.Get());
	list->SetPipelineState(program->check.Get());
	list->SetComputeRootShaderResourceView(5, plan->GetGPUVirtualAddress());
	list->SetComputeRootUnorderedAccessView(8, output->GetGPUVirtualAddress());
	if (table_command) {
		list->CopyBufferRegion(table_command.get(), 0, arguments.Get(), argument_offset, dispatch_offset);
		list->CopyBufferRegion(table_command.get(), dispatch_offset, plan.get(), submission_offset, submission_bytes);
		D3D12_RESOURCE_BARRIER barrier = {};
		barrier.Transition = {table_command.get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, table_read};
		list->ResourceBarrier(1, &barrier);
		list->SetComputeRootShaderResourceView(6, table_command->GetGPUVirtualAddress());
		list->ExecuteIndirect(program->bind_tables.Get(), 1, table_command.get(), 0, nullptr, 0);
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->ResourceBarrier(1, &barrier);
	} else {
		list->SetComputeRoot32BitConstants(4, layout_words, &layout, 0);
		list->SetComputeRootShaderResourceView(7, (rows ? rows.get() : raygen.Get())->GetGPUVirtualAddress());
		list->SetComputeRootShaderResourceView(0, raygen_address);
		list->SetComputeRootShaderResourceView(2, hit_address);
		list->SetComputeRootShaderResourceView(6, arguments->GetGPUVirtualAddress() + argument_offset - layout.argument_prefix);
		const UINT blocks = (layout.table_bytes / 16 + 63) / 64;
		list->Dispatch((std::min)(1 + blocks, UINT(D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)), 1, 1);
	}
}

void GuardedDispatch::Issue(ID3D12GraphicsCommandList4 *list, DecisionReadback decision) const
{
	const auto reads = decision.buffer ? table_read | D3D12_RESOURCE_STATE_COPY_SOURCE : table_read;
	D3D12_RESOURCE_BARRIER barriers[2] = {};
	barriers[0].Transition = {output.get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, reads};
	barriers[1].Transition = {arguments.Get(), 0,
		table_command ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
		D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
	list->ResourceBarrier(transition_arguments ? 2 : 1, barriers);
	list->ExecuteIndirect(program->command.Get(), 1, output.get(), 2 * sizeof(UINT), nullptr, 0);
	if (decision.buffer)
		list->CopyBufferRegion(decision.buffer, decision.offset, output.get(), 0, 2 * sizeof(UINT));
	std::swap(barriers[0].Transition.StateBefore, barriers[0].Transition.StateAfter);
	list->ResourceBarrier(1, barriers);
}

}
