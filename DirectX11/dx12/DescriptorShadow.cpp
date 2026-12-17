#include "DescriptorShadow.h"

#include "ResourceTracker.h"
#include <cmath>

static Dx12DescriptorSlot *write_slot(D3D12_CPU_DESCRIPTOR_HANDLE dest, UINT8 kind, ID3D12Resource *resource,
		DXGI_FORMAT format, UINT dimension, UINT64 offset, UINT size)
{
	Dx12DescriptorSlot *slot = Dx12SlotsFromCpuHandle(dest, 1);

	if (!slot)
		return nullptr;

	slot->resource = resource;
	slot->offset = offset;
	slot->size = size;
	slot->format = (UINT16)format;
	slot->kind = kind;
	slot->dimension = (UINT8)dimension;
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
	UINT size = 0;

	if (desc && desc->ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
		offset = desc->Buffer.FirstElement;
		size = desc->Buffer.NumElements;
	}

	if (desc && desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
		size = desc->Texture2D.MipLevels;
	}

	if (resource && desc && (desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE
	    || desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY))
		Dx12MarkCubeTexture(resource);

	auto *slot = write_slot(dest, DX12_VIEW_SRV, resource, desc ? desc->Format : DXGI_FORMAT_UNKNOWN,
		desc ? desc->ViewDimension : 0, offset, size);
	if (slot && desc && desc->ViewDimension == D3D12_SRV_DIMENSION_TEXTURE2D) {
		const auto &view = desc->Texture2D;
		slot->texture.first_mip = UINT16(view.MostDetailedMip);
		if (view.ResourceMinLODClamp != 0)
			slot->texture.min_mip = view.ResourceMinLODClamp > 0 && view.ResourceMinLODClamp < D3D12_REQ_MIP_LEVELS
				? UINT16(std::ceil(view.ResourceMinLODClamp)) : D3D12_REQ_MIP_LEVELS;
		slot->texture.component_mapping = view.PlaneSlice ? 0 : desc->Shader4ComponentMapping;
	}
}

void Dx12ShadowUnorderedAccessView(ID3D12Resource *resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc, D3D12_CPU_DESCRIPTOR_HANDLE dest)
{
	UINT64 offset = 0;
	UINT size = 0;

	if (desc && desc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
		offset = desc->Buffer.FirstElement;
		size = desc->Buffer.NumElements;
	}

	auto *slot = write_slot(dest, DX12_VIEW_UAV, resource, desc ? desc->Format : DXGI_FORMAT_UNKNOWN,
		desc ? desc->ViewDimension : 0, offset, size);
	if (slot && desc && desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D)
		slot->target = {UINT16(desc->Texture2D.MipSlice), 0, 1, UINT16(desc->Texture2D.PlaneSlice)};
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
	UINT dest_range = 0, src_range = 0, dest_done = 0, src_done = 0;
	UINT dest_size, src_size, count;

	while (dest_range < dest_range_count && src_range < src_range_count) {
		dest_size = dest_sizes ? dest_sizes[dest_range] : 1;
		src_size = src_sizes ? src_sizes[src_range] : 1;

		count = dest_size - dest_done;
		if (count > src_size - src_done)
			count = src_size - src_done;

		if (count) {
			copy_slots(Dx12AdvanceCpuHandle(dest_ranges[dest_range], dest_done),
				Dx12AdvanceCpuHandle(src_ranges[src_range], src_done), count);
		}

		dest_done += count;
		src_done += count;
		if (dest_done >= dest_size) {
			dest_range++;
			dest_done = 0;
		}
		if (src_done >= src_size) {
			src_range++;
			src_done = 0;
		}
	}
}

#else

void Dx12ShadowCopyDescriptors(UINT dest_range_count, const D3D12_CPU_DESCRIPTOR_HANDLE *dest_ranges, const UINT *dest_sizes,
		UINT src_range_count, const D3D12_CPU_DESCRIPTOR_HANDLE *src_ranges, const UINT *src_sizes)
{
}

#endif
