#include "DescriptorShadow.h"

#include "ResourceTracker.h"
#include <algorithm>
#include <bit>
#include <cmath>

// D3D12 requires writes to a given descriptor to be externally serialized.
// Independent slots have independent writers. A ray scan can visit a slot
// the game is updating, including unused entries in a volatile table.
static void publish_slot(Dx12DescriptorHeap *heap, Dx12DescriptorSlot *slot, const Dx12DescriptorSlot &value, UINT16 stride)
{
	const auto index = slot - heap->mSlots;
	if (!heap->mRayVersions) {
		*slot = value;
		if (heap->mBufferStrides)
			heap->mBufferStrides[index] = stride;
		return;
	}
	auto &version = heap->mRayVersions[index];
	const UINT before = version.load(std::memory_order_relaxed);
	version.store(before + 1, std::memory_order_relaxed);
	std::atomic_ref(slot->resource).store(value.resource, std::memory_order_release);
	std::atomic_ref(slot->offset).store(value.offset, std::memory_order_release);
	std::atomic_ref(slot->size).store(value.size, std::memory_order_release);
	std::atomic_ref(slot->format).store(value.format, std::memory_order_release);
	std::atomic_ref(slot->kind).store(value.kind, std::memory_order_release);
	std::atomic_ref(slot->dimension).store(value.dimension, std::memory_order_release);
	if (heap->mBufferStrides)
		std::atomic_ref(heap->mBufferStrides[index]).store(stride, std::memory_order_release);
	if (value.IsRawBuffer()) {
		auto &block = heap->mRawBuffers[index / Dx12DescriptorHeap::raw_block_size];
		const auto bit = Dx12DescriptorHeap::RawResourceBit(value.resource);
		if (!(block.load(std::memory_order_relaxed) & bit))
			block.fetch_or(bit, std::memory_order_release);
	}
	version.store(before + 2, std::memory_order_release);
}

Dx12DescriptorSlot Dx12DescriptorHeap::ReadSlot(const Dx12DescriptorSlot *slot, UINT16 *stride) const
{
	if (!slot) {
		if (stride)
			*stride = 0;
		return {};
	}
	const auto index = slot - mSlots;
	if (!mRayVersions) {
		if (stride)
			*stride = mBufferStrides ? mBufferStrides[index] : 0;
		return *slot;
	}
	auto &version = mRayVersions[index];
	Dx12DescriptorSlot value;
	for (;;) {
		const UINT before = version.load(std::memory_order_acquire);
		if (!(before & 1)) {
			value.resource = std::atomic_ref(slot->resource).load(std::memory_order_acquire);
			value.offset = std::atomic_ref(slot->offset).load(std::memory_order_acquire);
			value.size = std::atomic_ref(slot->size).load(std::memory_order_acquire);
			value.format = std::atomic_ref(slot->format).load(std::memory_order_acquire);
			value.kind = std::atomic_ref(slot->kind).load(std::memory_order_acquire);
			value.dimension = std::atomic_ref(slot->dimension).load(std::memory_order_acquire);
			if (stride)
				*stride = mBufferStrides ? std::atomic_ref(mBufferStrides[index]).load(std::memory_order_acquire) : 0;
			if (before == version.load(std::memory_order_acquire))
				return value;
		}
		YieldProcessor();
	}
}

static Dx12DescriptorSlot *write_slot(D3D12_CPU_DESCRIPTOR_HANDLE dest, UINT8 kind, ID3D12Resource *resource,
		DXGI_FORMAT format, UINT dimension, UINT64 offset, UINT size, UINT stride = 0)
{
	auto *slot = Dx12SlotsFromCpuHandle(dest, 1);
	if (!slot)
		return nullptr;
	Dx12DescriptorSlot value{resource, {offset}, size, UINT16(format), kind, UINT8(dimension)};
#ifdef _WIN64
	publish_slot(Dx12HeapFromCpuHandle(dest), slot, value, stride <= UINT16_MAX ? UINT16(stride) : 0);
#endif
	return slot;
}

void Dx12ShadowConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
	if (desc)
		write_slot(dest, DX12_VIEW_CBV, NULL, DXGI_FORMAT_UNKNOWN, 0, desc->BufferLocation, desc->SizeInBytes);
	else
		write_slot(dest, DX12_VIEW_CBV, NULL, DXGI_FORMAT_UNKNOWN, 0, 0, 0);
}

void Dx12ShadowShaderResourceView(ID3D12Resource *resource, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
	UINT64 offset = 0;
	UINT size = 0, stride = 0;

	if (desc && desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
		offset = desc->Buffer.FirstElement;
		size = desc->Buffer.NumElements;
		stride = desc->Buffer.StructureByteStride;
	}
	if (desc && desc->ViewDimension == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE)
		offset = desc->RaytracingAccelerationStructure.Location;

	if (resource && desc && (desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE
	    || desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY))
		Dx12MarkCubeTexture(resource);

	if (desc && desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
		size = desc->Texture2D.MipLevels;
		decltype(Dx12DescriptorSlot::texture) texture{};
		const auto &view = desc->Texture2D;
		texture.first_mip = UINT16(view.MostDetailedMip);
		if (view.ResourceMinLODClamp != 0)
			texture.min_mip = view.ResourceMinLODClamp > 0 && view.ResourceMinLODClamp < D3D12_REQ_MIP_LEVELS
				? UINT16(std::ceil(view.ResourceMinLODClamp)) : D3D12_REQ_MIP_LEVELS;
		texture.component_mapping = view.PlaneSlice ? 0 : desc->Shader4ComponentMapping;
		offset = std::bit_cast<UINT64>(texture);
	}
	write_slot(dest, DX12_VIEW_SRV, resource, desc ? desc->Format : DXGI_FORMAT_UNKNOWN,
		desc ? desc->ViewDimension : 0, offset, size, stride);
}

void Dx12ShadowUnorderedAccessView(ID3D12Resource *resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
	UINT64 offset = 0;
	UINT size = 0;

	if (desc && desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
		offset = desc->Buffer.FirstElement;
		size = desc->Buffer.NumElements;
	}

	if (desc && desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D)
		offset = std::bit_cast<UINT64>(decltype(Dx12DescriptorSlot::target){UINT16(desc->Texture2D.MipSlice), 0, 1, UINT16(desc->Texture2D.PlaneSlice)});
	write_slot(dest, DX12_VIEW_UAV, resource, desc ? desc->Format : DXGI_FORMAT_UNKNOWN,
		desc ? desc->ViewDimension : 0, offset, size);
}

void Dx12ShadowRenderTargetView(ID3D12Resource *resource, const D3D12_RENDER_TARGET_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
	auto *slot = write_slot(dest, DX12_VIEW_RTV, resource, desc ? desc->Format : DXGI_FORMAT_UNKNOWN,
		desc ? desc->ViewDimension : 0, 0, 0);
	if (!slot || !desc)
		return;
	switch (desc->ViewDimension) {
	case D3D12_RTV_DIMENSION_TEXTURE2D:
		slot->target = { (UINT16)desc->Texture2D.MipSlice, 0, 1, (UINT16)desc->Texture2D.PlaneSlice };
		break;
	case D3D12_RTV_DIMENSION_TEXTURE2DARRAY:
		slot->target = { (UINT16)desc->Texture2DArray.MipSlice, (UINT16)desc->Texture2DArray.FirstArraySlice,
			(UINT16)desc->Texture2DArray.ArraySize, (UINT16)desc->Texture2DArray.PlaneSlice };
		break;
	case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY:
		slot->target = { 0, (UINT16)desc->Texture2DMSArray.FirstArraySlice, (UINT16)desc->Texture2DMSArray.ArraySize, 0 };
		break;
	}
}

void Dx12ShadowDepthStencilView(ID3D12Resource *resource, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
	auto *slot = write_slot(dest, DX12_VIEW_DSV, resource, desc ? desc->Format : DXGI_FORMAT_UNKNOWN,
		desc ? desc->ViewDimension : 0, 0, desc ? desc->Flags : 0);
	if (!slot || !desc)
		return;
	switch (desc->ViewDimension) {
	case D3D12_DSV_DIMENSION_TEXTURE2D:
		slot->target = { (UINT16)desc->Texture2D.MipSlice, 0, 1, 0 };
		break;
	case D3D12_DSV_DIMENSION_TEXTURE2DARRAY:
		slot->target = { (UINT16)desc->Texture2DArray.MipSlice, (UINT16)desc->Texture2DArray.FirstArraySlice,
			(UINT16)desc->Texture2DArray.ArraySize, 0 };
		break;
	case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY:
		slot->target = { 0, (UINT16)desc->Texture2DMSArray.FirstArraySlice, (UINT16)desc->Texture2DMSArray.ArraySize, 0 };
		break;
	}
}

static void copy_slots(D3D12_CPU_DESCRIPTOR_HANDLE dest, D3D12_CPU_DESCRIPTOR_HANDLE src, UINT count)
{
	Dx12DescriptorSlot *dest_slots = Dx12SlotsFromCpuHandle(dest, count);
	Dx12DescriptorSlot *src_slots;

	if (!dest_slots)
		return;

	// Copied from a heap we know nothing about
	src_slots = Dx12SlotsFromCpuHandle(src, count);
#ifdef _WIN64
	auto *target = Dx12HeapFromCpuHandle(dest);
	if (target->mRayVersions) {
		auto *source = Dx12HeapFromCpuHandle(src);
		auto *strides = src_slots && source->mBufferStrides ? source->mBufferStrides.get() + (src_slots - source->mSlots) : nullptr;
		for (UINT i = 0; i < count; ++i)
			publish_slot(target, dest_slots + i, src_slots ? src_slots[i] : Dx12DescriptorSlot{}, strides ? strides[i] : 0);
		return;
	}
	if (target->mBufferStrides) {
		auto *strides = target->mBufferStrides.get() + (dest_slots - target->mSlots);
		auto *source = Dx12HeapFromCpuHandle(src);
		if (src_slots && source->mBufferStrides)
			memmove(strides, source->mBufferStrides.get() + (src_slots - source->mSlots), count * sizeof(UINT16));
		else
			memset(strides, 0, count * sizeof(UINT16));
	}
#endif
	if (!src_slots) {
		memset(dest_slots, 0, count * sizeof(Dx12DescriptorSlot));
		return;
	}

	memmove(dest_slots, src_slots, count * sizeof(Dx12DescriptorSlot));
}

void Dx12ShadowCopyDescriptorsSimple(UINT count, D3D12_CPU_DESCRIPTOR_HANDLE dest, D3D12_CPU_DESCRIPTOR_HANDLE src)
{
	copy_slots(dest, src, count);
}

#ifdef _WIN64

// The source ranges taken together are copied to the destination ranges taken
// together, the ranges of the two sides need not line up.
void Dx12ShadowCopyDescriptors(UINT dest_range_count, const D3D12_CPU_DESCRIPTOR_HANDLE *dest_ranges, const UINT *dest_sizes,
		UINT src_range_count, const D3D12_CPU_DESCRIPTOR_HANDLE *src_ranges, const UINT *src_sizes)
{
	UINT src_range = 0, src_done = 0;
	for (UINT dest = 0; dest < dest_range_count && src_range < src_range_count; ++dest) {
		const UINT size = dest_sizes ? dest_sizes[dest] : 1;
		if (!size)
			continue;
		for (UINT done = 0; done < size && src_range < src_range_count;) {
			const UINT src_size = src_sizes ? src_sizes[src_range] : 1;
			const UINT count = (std::min)(size - done, src_size - src_done);
			if (count) {
				copy_slots(Dx12AdvanceCpuHandle(dest_ranges[dest], done),
					Dx12AdvanceCpuHandle(src_ranges[src_range], src_done), count);
				done += count;
				src_done += count;
			}
			if (src_done == src_size) {
				++src_range;
				src_done = 0;
			}
		}
	}
}

#else

void Dx12ShadowCopyDescriptors(UINT dest_range_count, const D3D12_CPU_DESCRIPTOR_HANDLE *dest_ranges, const UINT *dest_sizes,
		UINT src_range_count, const D3D12_CPU_DESCRIPTOR_HANDLE *src_ranges, const UINT *src_sizes)
{
}

#endif
