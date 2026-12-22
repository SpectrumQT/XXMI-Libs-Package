#include "ShimDevice.h"
#include "../ResourceLoading.h"
#include "../vk/shim/VkShimBridge.h"
#include "../vk/shim/VkShimShader.h"

#include <algorithm>
#include <bit>
#include <span>
#include "um/d3d11TokenizedProgramFormat.hpp"
#include <d3dcompiler.h>

#include "Dxc.h"
#include "PipelineRegistry.h"
#include "ShimContext.h"
#include "ShimPipeline.h"
#include "util.h"
#include "../profiling.h"

#include "../globals.h"

ShimDevice::ShimDevice() :
	mRef(1)
{
}

HRESULT STDMETHODCALLTYPE ShimDevice::QueryInterface(REFIID riid, void **ppvObject)
{
	static const IID *const iids[] = { &__uuidof(IUnknown), &__uuidof(ID3D11Device), &__uuidof(ID3D11Device1) };
	HRESULT hr = ShimQueryInterface(this, iids, ARRAYSIZE(iids), riid, ppvObject);

	if (FAILED(hr))
		Dx12LogForwardedQuery("ShimDevice", riid, hr);
	return hr;
}

ULONG STDMETHODCALLTYPE ShimDevice::AddRef()
{
	return InterlockedIncrement(&mRef);
}

ULONG STDMETHODCALLTYPE ShimDevice::Release()
{
	return InterlockedDecrement(&mRef);
}

HRESULT STDMETHODCALLTYPE ShimDevice::GetPrivateData(REFGUID guid, UINT *pDataSize, void *pData)
{
	return mPrivate.Get(guid, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE ShimDevice::SetPrivateData(REFGUID guid, UINT DataSize, const void *pData)
{
	return mPrivate.Set(guid, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE ShimDevice::SetPrivateDataInterface(REFGUID guid, const IUnknown *pData)
{
	return mPrivate.SetInterface(guid, pData);
}

D3D_FEATURE_LEVEL STDMETHODCALLTYPE ShimDevice::GetFeatureLevel()
{
	return D3D_FEATURE_LEVEL_11_1;
}

UINT STDMETHODCALLTYPE ShimDevice::GetCreationFlags()
{
	return 0;
}

HRESULT STDMETHODCALLTYPE ShimDevice::GetDeviceRemovedReason()
{
	return ShimNative() ? VkShimDeviceStatus() : dx12_shim->device->GetDeviceRemovedReason();
}

void STDMETHODCALLTYPE ShimDevice::GetImmediateContext(ID3D11DeviceContext **ppImmediateContext)
{
	dx12_shim->shim_context->AddRef();
	*ppImmediateContext = dx12_shim->shim_context;
}

void STDMETHODCALLTYPE ShimDevice::GetImmediateContext1(ID3D11DeviceContext1 **ppImmediateContext)
{
	dx12_shim->shim_context->AddRef();
	*ppImmediateContext = dx12_shim->shim_context;
}

HRESULT STDMETHODCALLTYPE ShimDevice::CheckFormatSupport(DXGI_FORMAT Format, UINT *pFormatSupport)
{
	if (ShimNative())
		return VkShimFormatSupport(Format, pFormatSupport);
	D3D12_FEATURE_DATA_FORMAT_SUPPORT support = { Format };
	HRESULT hr = dx12_shim->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support));

	// D3D12_FORMAT_SUPPORT1 has the values of D3D11_FORMAT_SUPPORT
	if (pFormatSupport)
		*pFormatSupport = SUCCEEDED(hr) ? support.Support1 : 0;
	return hr;
}

// -----------------------------------------------------------------------------
// Resources

// The earlier writes this one covers are dropped, so that a resource written
// every frame while it stays evicted keeps one
static void defer_write(ShimResource *resource, UINT subresource, UINT64 offset, UINT row_pitch, std::vector<BYTE> data)
{
	auto &writes = resource->deferred_writes;
	bool buffer = resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;

	writes.erase(std::remove_if(writes.begin(), writes.end(), [&](const ShimResource::DeferredWrite &write) {
		return write.subresource == subresource
			&& (!buffer || (write.offset >= offset && write.offset + write.data.size() <= offset + data.size()));
	}), writes.end());
	writes.push_back({ subresource, offset, row_pitch, std::move(data) });
}

bool ShimApplyDeferredWrites(ShimResource *resource)
{
	std::vector<ShimResource::DeferredWrite> writes;
	// Each deferred write counted as a write when it was made, so a shadow
	// that is still all of the contents has them already
	bool shadow_whole = resource->shadow_version == resource->version;
	size_t i;
	bool pending = resource->write_pending;

	// First, as writing goes through Dx12ShimTransition itself
	writes.swap(resource->deferred_writes);
	resource->write_pending = false;
	for (i = 0; i < writes.size(); i++) {
		const auto &write = writes[i];

		if (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER
		    ? !ShimWriteBuffer(resource, write.offset, write.data.data(), write.data.size(), false)
		    : !ShimWriteSubresource(resource, write.subresource, write.data.data(), write.row_pitch, 0, false))
			break;
	}
	resource->write_pending = pending;
	if (shadow_whole)
		resource->shadow_version = resource->version;
	if (i == writes.size())
		return true;
	// Out of upload memory: the rest, in order, for the next use
	writes.erase(writes.begin(), writes.begin() + i);
	resource->deferred_writes.swap(writes);
	return false;
}

bool ShimWriteBuffer(ShimResource *resource, UINT64 offset, const void *data, UINT64 size, bool allow_defer)
{
	if (ShimNative())
		return VkShimWriteBuffer(resource, offset, data, size);
	// Past byte_width is the padding to 256 bytes, which has no D3D11 contents
	const bool whole = resource->byte_width && !offset && size >= resource->byte_width;
	ID3D12Resource *upload_buffer;
	UINT64 upload_offset;
	BYTE *upload;

	if (!resource->resource || !size)
		return false;

	upload = Dx12ShimUpload(size, 16, &upload_buffer, &upload_offset, NULL);
	if (!upload)
		return false;

	if (!Dx12ShimTransition(resource, D3D12_RESOURCE_STATE_COPY_DEST, whole)) {
		if (!allow_defer)
			return false;
		const BYTE *bytes = static_cast<const BYTE*>(data);
		defer_write(resource, 0, offset, 0, std::vector<BYTE>(bytes, bytes + size));
		resource->version++;
		return true;
	}
	{
		Profiling::Spike::Scope spike(Profiling::Spike::DX12_UPLOAD_COPY, L"buffer bytes", size);
		memcpy(upload, data, size);
	}
	Dx12ShimList()->CopyBufferRegion(resource->resource, offset, upload_buffer, upload_offset, size);
	return true;
}

void ShimFootprint(ShimResource *resource, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layout, UINT *rows, UINT64 *row_size, UINT64 *total)
{
	if (!resource->footprint_known) {
		if (ShimNative())
			VkShimFootprint(resource, 0, &resource->footprint, &resource->footprint_rows, &resource->footprint_row_size, &resource->footprint_total);
		else
			dx12_shim->device->GetCopyableFootprints(&resource->desc, 0, 1, 0, &resource->footprint, &resource->footprint_rows,
			&resource->footprint_row_size, &resource->footprint_total);
		resource->footprint_known = true;
	}
	if (layout)
		*layout = resource->footprint;
	if (rows)
		*rows = resource->footprint_rows;
	if (row_size)
		*row_size = resource->footprint_row_size;
	if (total)
		*total = resource->footprint_total;
}

// Initial contents only. A failed read must not publish a copy command.
bool ShimUploadFile(ShimResource *resource, const FileContents &file, size_t offset, size_t bytes)
{
	if (ShimNative())
		return VkShimUploadFile(resource, file, offset, bytes);

	const bool buffer = resource->dimension == D3D11_RESOURCE_DIMENSION_BUFFER;
	D3D12_TEXTURE_COPY_LOCATION src = {};
	if (!buffer) {
		UINT64 pitch, total;
		ShimFootprint(resource, &src.PlacedFootprint, nullptr, &pitch, &total);
		if (total != bytes || src.PlacedFootprint.Footprint.RowPitch != pitch)
			return false;
	}
	UINT64 start;
	BYTE *dst = Dx12ShimUpload(bytes, buffer ? 16 : D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &src.pResource, &start, nullptr);
	if (!dst || !file.read_into(dst, offset, bytes))
		return false;
	if (buffer) {
		if (!Dx12ShimTransition(resource, D3D12_RESOURCE_STATE_COPY_DEST, true))
			return false;
		Dx12ShimList()->CopyBufferRegion(resource->resource, 0, src.pResource, start, bytes);
	} else {
		if (!Dx12ShimTransitionSubresource(resource, 0, D3D12_RESOURCE_STATE_COPY_DEST, true))
			return false;
		src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		src.PlacedFootprint.Offset = start;
		D3D12_TEXTURE_COPY_LOCATION target = {};
		target.pResource = resource->resource;
		target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		Dx12ShimList()->CopyTextureRegion(&target, 0, 0, 0, &src, nullptr);
	}
	return true;
}

void ShimCopyTextureRows(BYTE *dst, SIZE_T dst_pitch, const BYTE *src, SIZE_T src_pitch, SIZE_T src_slice_pitch,
		SIZE_T row_size, UINT rows, UINT depth)
{
	if (dst_pitch == row_size && src_pitch == row_size && (depth == 1 || src_slice_pitch == row_size * rows)) {
		memcpy(dst, src, row_size * rows * depth);
		return;
	}
	for (UINT z = 0; z < depth; z++) {
		for (UINT y = 0; y < rows; y++)
			memcpy(dst + ((SIZE_T)z * rows + y) * dst_pitch, src + z * src_slice_pitch + y * src_pitch, row_size);
	}
}

bool ShimWriteSubresource(ShimResource *resource, UINT subresource, const void *data, UINT row_pitch, UINT slice_pitch,
		bool allow_defer)
{
	if (ShimNative())
		return VkShimWriteImage(resource, subresource, data, row_pitch, slice_pitch);
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout;
	D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
	UINT64 row_size, total, upload_offset;
	UINT rows;
	BYTE *upload;

	if (!resource->resource || !data)
		return false;

	if (!subresource)
		ShimFootprint(resource, &layout, &rows, &row_size, &total);
	else
		dx12_shim->device->GetCopyableFootprints(&resource->desc, subresource, 1, 0, &layout, &rows, &row_size, &total);
	if (total == UINT64_MAX)
		return false;

	upload = Dx12ShimUpload(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &src.pResource, &upload_offset, NULL);
	if (!upload)
		return false;

	const BYTE *bytes = static_cast<const BYTE*>(data);
	const SIZE_T src_pitch = row_pitch ? row_pitch : (SIZE_T)row_size;
	const SIZE_T src_slice_pitch = slice_pitch ? slice_pitch : src_pitch * rows;
	// The transition may give the resource another D3D12 resource.
	if (!Dx12ShimTransitionSubresource(resource, subresource, D3D12_RESOURCE_STATE_COPY_DEST, true)) {
		if (!allow_defer)
			return false;
		std::vector<BYTE> packed((size_t)row_size * rows * layout.Footprint.Depth);
		ShimCopyTextureRows(packed.data(), (SIZE_T)row_size, bytes, src_pitch, src_slice_pitch,
			(SIZE_T)row_size, rows, layout.Footprint.Depth);
		defer_write(resource, subresource, 0, (UINT)row_size, std::move(packed));
		resource->version++;
		return true;
	}
	{
		Profiling::Spike::Scope spike(Profiling::Spike::DX12_UPLOAD_COPY, L"texture bytes", total);
		ShimCopyTextureRows(upload, layout.Footprint.RowPitch, bytes, src_pitch, src_slice_pitch,
			(SIZE_T)row_size, rows, layout.Footprint.Depth);
	}

	dst.pResource = resource->resource;
	dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	dst.SubresourceIndex = subresource;
	src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	src.PlacedFootprint = layout;
	src.PlacedFootprint.Offset = upload_offset;

	Dx12ShimList()->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
	return true;
}

bool ShimFlushWrite(ShimResource *resource)
{
	// First, as writing goes through Dx12ShimTransition itself
	resource->write_pending = false;
	if (ShimWriteSubresource(resource, 0, resource->shadow.data(), 0, 0, false)) {
		if (resource->dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D &&
		    resource->desc.MipLevels == 1 && resource->desc.DepthOrArraySize == 1)
			resource->shadow_version = resource->version;
		return true;
	}
	resource->write_pending = true;
	return false;
}

static D3D12_RESOURCE_FLAGS resource_flags(UINT bind_flags)
{
	D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;

	if (bind_flags & D3D11_BIND_RENDER_TARGET)
		flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	if (bind_flags & D3D11_BIND_DEPTH_STENCIL)
		flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
	if (bind_flags & D3D11_BIND_UNORDERED_ACCESS)
		flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	return flags;
}

void ShimCountResource(ShimResource *resource, int sign)
{
	const UINT64 SMALL = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	LONG64 bytes = (LONG64)resource->allocated * sign;

	if (resource->desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
		InterlockedAdd64(&dx12_memory.buffer_bytes, bytes);
		InterlockedAdd(&dx12_memory.buffers, sign);
		if (resource->desc.Width < SMALL) {
			InterlockedAdd(&dx12_memory.small_buffers, sign);
			InterlockedAdd64(&dx12_memory.small_buffer_asked, (LONG64)resource->desc.Width * sign);
		}
	} else {
		InterlockedAdd64(&dx12_memory.texture_bytes, bytes);
		InterlockedAdd(&dx12_memory.textures, sign);
	}
	if (!resource->spares.empty()) {
		InterlockedAdd64(&dx12_memory.spare_bytes, bytes * (LONG64)resource->spares.size());
		InterlockedAdd(&dx12_memory.spares, sign * (LONG)resource->spares.size());
		InterlockedAdd(&dx12_memory.renamed, sign);
	}
	Dx12ShimTrackResidency(resource, sign > 0);
}

static HRESULT create_resource(ShimResource *resource, const D3D12_RESOURCE_DESC *desc, UINT misc = 0, bool prefer_mapped = false)
{
	if (ShimNative())
		return VkShimCreateResource(resource, *desc, misc, prefer_mapped);
	HRESULT hr;

	{
		Profiling::Spike::Scope spike(Profiling::Spike::DX12_MOD_RESOURCE, L"bytes or texels wide", desc->Width);
		hr = Dx12ShimCreateResource(desc, &resource->resource);
	}
	if (FAILED(hr)) {
		Dx12LogInfo("*** Failed to create a resource for a mod: dimension %d, %llux%ux%u, %u mips, format %d, flags 0x%x = 0x%x\n",
			desc->Dimension, desc->Width, desc->Height, desc->DepthOrArraySize, desc->MipLevels,
			desc->Format, desc->Flags, hr);
		return hr;
	}

	resource->desc = resource->resource->GetDesc();
	resource->state = D3D12_RESOURCE_STATE_COMMON;
	resource->allocated = dx12_shim->device->GetResourceAllocationInfo(0, 1, &resource->desc).SizeInBytes;
	ShimCountResource(resource, 1);
	return S_OK;
}

// A resource written for each of the draws of a frame that use it goes
// through as many D3D12 resources a frame, which the lists of the last two or
// three frames hold until the GPU is done with them. All of those are kept,
// as letting go of one the lists still hold frees no memory, and a spare is
// only let go of once no list has used it for SPARE_IDLE_MS. SPARES_MAX only
// bounds the search when completion could not be recorded for some lists.
const ULONGLONG SPARE_IDLE_MS = 1000;
const size_t SPARES_MAX = 256;

// The resources with spares, for ShimTrimSpares
static std::vector<ShimResource*> spare_holders;

// After resource->spares changed by one
static void count_spares(ShimResource *resource, int sign)
{
	InterlockedAdd64(&dx12_memory.spare_bytes, (LONG64)resource->allocated * sign);
	InterlockedAdd(&dx12_memory.spares, sign);
	if (resource->spares.size() != (sign > 0 ? 1 : 0))
		return;
	InterlockedAdd(&dx12_memory.renamed, sign);
	if (sign > 0) {
		resource->spare_index = spare_holders.size();
		spare_holders.push_back(resource);
	} else {
		spare_holders.back()->spare_index = resource->spare_index;
		spare_holders[resource->spare_index] = spare_holders.back();
		spare_holders.pop_back();
	}
}

static bool spare_unused(ID3D12Resource *spare)
{
	spare->AddRef();
	return spare->Release() == 1;
}

// Our list may still read it, as the source of the copy that renamed it
static void release_spare(ID3D12Resource *spare)
{
	Dx12ShimDeferRelease(spare);
	spare->Release();
}

void ShimTrimSpares()
{
	ULONGLONG idle_since = GetTickCount64() - SPARE_IDLE_MS;

	// Backwards, as a resource that has none left takes the place of the
	// last in spare_holders
	for (size_t h = spare_holders.size(); h-- > 0;) {
		ShimResource *resource = spare_holders[h];

		for (size_t i = resource->spares.size(); i-- > 0;) {
			if (resource->spares[i].stashed > idle_since || !spare_unused(resource->spares[i].resource))
				continue;
			release_spare(resource->spares[i].resource);
			resource->spares.erase(resource->spares.begin() + i);
			count_spares(resource, -1);
		}
	}
}

void ShimForgetSpares(ShimResource *resource)
{
	if (resource->spares.empty())
		return;
	for (ShimResource::Spare &spare : resource->spares)
		release_spare(spare.resource);
	resource->spares.clear();
	spare_holders.back()->spare_index = resource->spare_index;
	spare_holders[resource->spare_index] = spare_holders.back();
	spare_holders.pop_back();
}

struct RenameSpike {
	LARGE_INTEGER start = {};
	UINT64 width;
	bool keep_contents;
	size_t spares_before;
	size_t busy_spares_checked = 0;
	bool succeeded = false;
	Dx12ResourceCreationTiming creation;

	RenameSpike(UINT64 width, bool keep_contents, size_t spares_before) :
		width(width), keep_contents(keep_contents), spares_before(spares_before)
	{
		if (Profiling::Spike::threshold)
			QueryPerformanceCounter(&start);
	}

	~RenameSpike()
	{
		if (start.QuadPart)
			Profiling::Spike::add_dx12_rename(start.QuadPart, width, keep_contents, succeeded,
					spares_before, busy_spares_checked, creation);
	}
};

bool ShimRenameResource(ShimResource *resource, bool keep_contents)
{
	if (ShimNative())
		return false;
	static bool failed;
	ID3D12Resource *old = resource->resource, *fresh = NULL;
	D3D12_RESOURCE_BARRIER barrier = {};
	RenameSpike spike(resource->desc.Width, keep_contents, resource->spares.size());

	// One the lists are done with comes before a new one
	auto unused = [](const ShimResource::Spare &spare) { return spare_unused(spare.resource); };
	auto &spares = resource->spares;
	auto spare = std::find_if(spares.begin(), spares.end(), unused);
	if (spare == spares.end() && !spares.empty() && Dx12ShimReclaimRetired())
		spare = std::find_if(spares.begin(), spares.end(), unused);
	spike.busy_spares_checked = spare - spares.begin();
	if (spare != spares.end()) {
		fresh = spare->resource;
		spares.erase(spare);
		count_spares(resource, -1);
	}
	if (!fresh) {
		if (resource->dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
			InterlockedIncrement64(&dx12_stats.rename_allocations);
		if (FAILED(Dx12ShimCreateResource(&resource->desc, &fresh,
				spike.start.QuadPart ? &spike.creation : nullptr))) {
			if (!failed)
				Dx12LogInfo("*** Failed to create a resource for a mod to write while the game's lists use it.\n");
			failed = true;
			return false;
		}
	}

	if (keep_contents) {
		Dx12ShimSetState(resource, D3D12_RESOURCE_STATE_COPY_SOURCE);
		barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		barrier.Transition.pResource = fresh;
		barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
		barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
		Dx12ShimList()->ResourceBarrier(1, &barrier);
		Dx12ShimList()->CopyResource(fresh, old);
	}
	Dx12ShimSetState(resource, D3D12_RESOURCE_STATE_COMMON);

	resource->resource = fresh;
	resource->state = keep_contents ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;
	resource->promoted = false;
	resource->spares.push_back({ old, GetTickCount64() });
	count_spares(resource, 1);
	if (resource->spares.size() > SPARES_MAX) {
		release_spare(resource->spares.front().resource);
		resource->spares.erase(resource->spares.begin());
		count_spares(resource, -1);
	}
	for (ShimView *view : resource->views)
		ShimRecreateView(view);
	InterlockedIncrement64(&dx12_stats.resources_renamed);
	spike.succeeded = true;
	return true;
}

bool ShimBufferToGpu(ShimResource *resource)
{
	D3D12_RESOURCE_DESC desc = {};

	if (!resource->cpu_only)
		return true;

	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = resource->shadow.size();
	desc.Height = 1;
	desc.DepthOrArraySize = 1;
	desc.MipLevels = 1;
	desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	if (!desc.Width || FAILED(create_resource(resource, &desc)))
		return false;

	resource->cpu_only = false;
	ShimReadShadow(resource);
	return ShimWriteBuffer(resource, 0, resource->shadow.data(), resource->shadow.size());
}

bool ShimUploadShadow(ShimResource *resource, UINT64 offset, UINT64 size)
{
	return !resource->upload_pending || VkScopeUploadShadow(resource, offset, size);
}

bool Dx12ShimBufferDesc(const D3D11_BUFFER_DESC &buffer, D3D12_RESOURCE_DESC *desc)
{
	const UINT address_binds = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_CONSTANT_BUFFER;
	if (buffer.Usage == D3D11_USAGE_STAGING
			|| (buffer.BindFlags && !(buffer.BindFlags & ~address_binds)
				&& (buffer.Usage == D3D11_USAGE_DYNAMIC || (buffer.BindFlags & D3D11_BIND_CONSTANT_BUFFER))))
		return false;

	*desc = {};
	desc->Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc->Width = ShimAlign(buffer.ByteWidth, 256);
	desc->Height = 1;
	desc->DepthOrArraySize = 1;
	desc->MipLevels = 1;
	desc->SampleDesc.Count = 1;
	desc->Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc->Flags = resource_flags(buffer.BindFlags & D3D11_BIND_UNORDERED_ACCESS);
	return true;
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateBuffer(const D3D11_BUFFER_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Buffer **ppBuffer)
{
	return ShimCreateBuffer(pDesc, pInitialData, ppBuffer, false);
}

HRESULT ShimCreateBuffer(const D3D11_BUFFER_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Buffer **ppBuffer,
		bool prefer_mapped)
{
	D3D12_RESOURCE_DESC desc = {};
	ShimBuffer *buffer;
	bool keep_contents;
	ShimResource *r;
	HRESULT hr;

	if (!pDesc || !pDesc->ByteWidth)
		return E_INVALIDARG;
	if (!ppBuffer)
		return S_FALSE;
	*ppBuffer = NULL;

	buffer = new ShimBuffer();
	buffer->id = ShimNextId();
	buffer->mDesc = *pDesc;
	// D3D11 reports no stride for a buffer that is not structured, and the
	// engine compares descriptions to tell whether a copy needs a new buffer
	if (!(pDesc->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED))
		buffer->mDesc.StructureByteStride = 0;
	r = &buffer->r;
	r->dimension = D3D11_RESOURCE_DIMENSION_BUFFER;
	r->byte_width = pDesc->ByteWidth;

	r->cpu_only = !Dx12ShimBufferDesc(*pDesc, &desc);

	if (!r->cpu_only) {
		hr = create_resource(r, &desc, 0, prefer_mapped);
		if (FAILED(hr)) {
			buffer->Release();
			return hr;
		}
	}

	// The engine may load meshes before a Vulkan device is detected. Keep
	// their source data for copying to that device once it is available.
	keep_contents = G->extended_rendering && pInitialData && pInitialData->pSysMem
		&& (pDesc->BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER));

	if (r->cpu_only || pDesc->Usage == D3D11_USAGE_DYNAMIC || keep_contents) {
		// Padded like the resource would be, so a constant buffer
		// view of the whole of it stays within what is uploaded
		r->shadow.reserve((size_t)ShimAlign(pDesc->ByteWidth, 256));
		if (pInitialData && pInitialData->pSysMem)
			r->shadow.assign((const BYTE*)pInitialData->pSysMem, (const BYTE*)pInitialData->pSysMem + pDesc->ByteWidth);
		r->shadow.resize((size_t)ShimAlign(pDesc->ByteWidth, 256));
	}
	if (!r->cpu_only && pInitialData && pInitialData->pSysMem &&
			!ShimWriteBuffer(r, 0, pInitialData->pSysMem, pDesc->ByteWidth) && ShimNative()) {
		buffer->Release();
		return E_FAIL;
	}
	r->shadow_version = r->version;

	*ppBuffer = buffer;
	return S_OK;
}

static HRESULT create_texture(ShimResource *r, D3D12_RESOURCE_DESC *desc, D3D11_USAGE usage, UINT bind_flags,
		UINT cpu_access, UINT misc, const D3D11_SUBRESOURCE_DATA *initial_data, UINT *mips)
{
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout;
	UINT64 row_size;
	UINT i, rows, subresources;
	HRESULT hr;

	desc->Flags = resource_flags(bind_flags);
	hr = create_resource(r, desc, misc);
	if (FAILED(hr))
		return hr;
	// 0 asks for the full chain in both APIs
	*mips = r->desc.MipLevels;

	if (usage == D3D11_USAGE_DYNAMIC || (cpu_access & D3D11_CPU_ACCESS_WRITE)) {
		ShimFootprint(r, &layout, &rows, &row_size, NULL);
		r->shadow.resize((size_t)(row_size * rows * layout.Footprint.Depth));
	}

	if (!initial_data)
		return S_OK;

	subresources = r->desc.MipLevels;
	if (desc->Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
		subresources *= r->desc.DepthOrArraySize;
	for (i = 0; i < subresources; i++) {
		if (!ShimWriteSubresource(r, i, initial_data[i].pSysMem, initial_data[i].SysMemPitch,
				initial_data[i].SysMemSlicePitch)) {
			if (ShimNative())
				return E_FAIL;
			continue;
		}
		if (!i && !r->shadow.empty()) {
			ShimFootprint(r, &layout, &rows, &row_size, NULL);
			for (UINT y = 0; y < rows * layout.Footprint.Depth; y++) {
				memcpy(r->shadow.data() + y * row_size, (const BYTE*)initial_data[0].pSysMem
					+ (SIZE_T)y * (initial_data[0].SysMemPitch ? initial_data[0].SysMemPitch : row_size),
					(size_t)row_size);
			}
		}
	}
	return S_OK;
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateTexture1D(const D3D11_TEXTURE1D_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Texture1D **ppTexture1D)
{
	D3D12_RESOURCE_DESC desc = {};
	ShimTexture1D *texture;
	HRESULT hr;

	if (!pDesc)
		return E_INVALIDARG;
	if (!ppTexture1D)
		return S_FALSE;
	*ppTexture1D = NULL;

	texture = new ShimTexture1D();
	texture->mDesc = *pDesc;
	texture->r.dimension = D3D11_RESOURCE_DIMENSION_TEXTURE1D;

	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
	desc.Width = pDesc->Width;
	desc.Height = 1;
	desc.DepthOrArraySize = (UINT16)pDesc->ArraySize;
	desc.MipLevels = (UINT16)pDesc->MipLevels;
	desc.Format = pDesc->Format;
	desc.SampleDesc.Count = 1;

	hr = create_texture(&texture->r, &desc, pDesc->Usage, pDesc->BindFlags, pDesc->CPUAccessFlags, pDesc->MiscFlags,
			pInitialData, &texture->mDesc.MipLevels);
	if (FAILED(hr)) {
		texture->Release();
		return hr;
	}

	*ppTexture1D = texture;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateTexture2D(const D3D11_TEXTURE2D_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Texture2D **ppTexture2D)
{
	D3D12_RESOURCE_DESC desc = {};
	ShimTexture2D *texture;
	HRESULT hr;

	if (!pDesc)
		return E_INVALIDARG;
	if (!ppTexture2D)
		return S_FALSE;
	*ppTexture2D = NULL;

	texture = new ShimTexture2D();
	texture->mDesc = *pDesc;
	texture->r.dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;

	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	desc.Width = pDesc->Width;
	desc.Height = pDesc->Height;
	desc.DepthOrArraySize = (UINT16)pDesc->ArraySize;
	desc.MipLevels = (UINT16)pDesc->MipLevels;
	desc.Format = pDesc->Format;
	desc.SampleDesc = pDesc->SampleDesc;

	hr = create_texture(&texture->r, &desc, pDesc->Usage, pDesc->BindFlags, pDesc->CPUAccessFlags, pDesc->MiscFlags,
			pInitialData, &texture->mDesc.MipLevels);
	if (FAILED(hr)) {
		texture->Release();
		return hr;
	}

	*ppTexture2D = texture;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateTexture3D(const D3D11_TEXTURE3D_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, ID3D11Texture3D **ppTexture3D)
{
	D3D12_RESOURCE_DESC desc = {};
	ShimTexture3D *texture;
	HRESULT hr;

	if (!pDesc)
		return E_INVALIDARG;
	if (!ppTexture3D)
		return S_FALSE;
	*ppTexture3D = NULL;

	texture = new ShimTexture3D();
	texture->mDesc = *pDesc;
	texture->r.dimension = D3D11_RESOURCE_DIMENSION_TEXTURE3D;

	desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
	desc.Width = pDesc->Width;
	desc.Height = pDesc->Height;
	desc.DepthOrArraySize = (UINT16)pDesc->Depth;
	desc.MipLevels = (UINT16)pDesc->MipLevels;
	desc.Format = pDesc->Format;
	desc.SampleDesc.Count = 1;

	hr = create_texture(&texture->r, &desc, pDesc->Usage, pDesc->BindFlags, pDesc->CPUAccessFlags, pDesc->MiscFlags,
			pInitialData, &texture->mDesc.MipLevels);
	if (FAILED(hr)) {
		texture->Release();
		return hr;
	}

	*ppTexture3D = texture;
	return S_OK;
}

// -----------------------------------------------------------------------------
// Views
//
// The dimension enums of the view descriptions have the same values in both
// APIs, but the structs they select do not have the same members.

template <class View>
static HRESULT begin_view(ID3D11Resource *resource11, D3D12_DESCRIPTOR_HEAP_TYPE heap_type, DXGI_FORMAT format,
		View **out, bool allow_unbacked = false)
{
	ShimResource *resource = ShimResourceOf(resource11);
	View *view;

	if (!resource || !(ShimNative() ? resource->vk != nullptr && !resource->cpu_only : resource->resource != nullptr || allow_unbacked)) {
		Dx12LogDebug("No view can be made of %p: it has no D3D12 resource\n", resource11);
		return E_INVALIDARG;
	}

	view = new View();
	view->v.heap_type = heap_type;
	if (!ShimNative())
		view->v.handle = Dx12ShimAllocDescriptor(heap_type);
	if (!ShimNative() && !view->v.handle.ptr) {
		view->Release();
		return E_OUTOFMEMORY;
	}
	resource11->AddRef();
	view->v.resource11 = resource11;
	view->v.resource = resource;
	view->v.format = format;
	resource->views.push_back(&view->v);

	*out = view;
	return S_OK;
}

static UINT buffer_elements(const ShimResourceDesc *resource)
{
	return resource->byte_width / (resource->stride ? resource->stride : 4);
}

template <class View, class Interface>
static HRESULT finish_view(View *view, Interface **out)
{
	ShimSetViewRange(&view->v);
	if (ShimNative()) {
		HRESULT hr = VkShimCreateView(&view->v);
		if (FAILED(hr)) {
			view->Release();
			return hr;
		}
	} else if (view->v.resource->resource)
		ShimRecreateView(&view->v);

	*out = view;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateShaderResourceView(ID3D11Resource *pResource, const D3D11_SHADER_RESOURCE_VIEW_DESC *pDesc, ID3D11ShaderResourceView **ppSRView)
{
	D3D11_SHADER_RESOURCE_VIEW_DESC desc = {};
	D3D12_SHADER_RESOURCE_VIEW_DESC desc12 = {};
	ShimShaderResourceView *view;
	ShimResourceDesc resource;
	HRESULT hr;

	if (!pResource)
		return E_INVALIDARG;
	if (!ppSRView)
		return S_FALSE;
	*ppSRView = NULL;

	ShimGetResourceDesc(pResource, &resource);
	if (pDesc) {
		desc = *pDesc;
	} else {
		desc.Format = resource.format;
		switch (ShimResourceOf(pResource)->dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			desc.Buffer.NumElements = buffer_elements(&resource);
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			desc.ViewDimension = resource.array_size > 1 ? D3D11_SRV_DIMENSION_TEXTURE1DARRAY : D3D11_SRV_DIMENSION_TEXTURE1D;
			desc.Texture1DArray.MipLevels = (UINT)-1;
			desc.Texture1DArray.ArraySize = resource.array_size;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			if (resource.samples > 1) {
				desc.ViewDimension = resource.array_size > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D11_SRV_DIMENSION_TEXTURE2DMS;
				desc.Texture2DMSArray.ArraySize = resource.array_size;
			} else if (resource.misc_flags & D3D11_RESOURCE_MISC_TEXTURECUBE) {
				desc.ViewDimension = resource.array_size > 6 ? D3D11_SRV_DIMENSION_TEXTURECUBEARRAY : D3D11_SRV_DIMENSION_TEXTURECUBE;
				desc.TextureCubeArray.MipLevels = (UINT)-1;
				desc.TextureCubeArray.NumCubes = resource.array_size / 6;
			} else {
				desc.ViewDimension = resource.array_size > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DARRAY : D3D11_SRV_DIMENSION_TEXTURE2D;
				desc.Texture2DArray.MipLevels = (UINT)-1;
				desc.Texture2DArray.ArraySize = resource.array_size;
			}
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
			desc.Texture3D.MipLevels = (UINT)-1;
			break;
		}
	}

	desc12.Format = desc.Format;
	desc12.ViewDimension = (D3D12_SRV_DIMENSION)desc.ViewDimension;
	desc12.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	switch (desc.ViewDimension) {
	case D3D11_SRV_DIMENSION_BUFFER:
	case D3D11_SRV_DIMENSION_BUFFEREX:
		// Both members of the union start with the same two fields
		desc12.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		desc12.Buffer.FirstElement = desc.Buffer.FirstElement;
		desc12.Buffer.NumElements = desc.Buffer.NumElements;
		if (desc.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX && (desc.BufferEx.Flags & D3D11_BUFFEREX_SRV_FLAG_RAW))
			desc12.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		else if (desc.Format == DXGI_FORMAT_UNKNOWN)
			desc12.Buffer.StructureByteStride = resource.stride;
		// D3D11 refuses such a view. D3D12 removes the device for it, which
		// may be one that is not ours to lose.
		if (desc.Format == DXGI_FORMAT_UNKNOWN && !desc12.Buffer.StructureByteStride)
			return E_INVALIDARG;
		break;
	case D3D11_SRV_DIMENSION_TEXTURE1D:
		desc12.Texture1D.MostDetailedMip = desc.Texture1D.MostDetailedMip;
		desc12.Texture1D.MipLevels = desc.Texture1D.MipLevels;
		break;
	case D3D11_SRV_DIMENSION_TEXTURE1DARRAY:
		desc12.Texture1DArray.MostDetailedMip = desc.Texture1DArray.MostDetailedMip;
		desc12.Texture1DArray.MipLevels = desc.Texture1DArray.MipLevels;
		desc12.Texture1DArray.FirstArraySlice = desc.Texture1DArray.FirstArraySlice;
		desc12.Texture1DArray.ArraySize = desc.Texture1DArray.ArraySize;
		break;
	case D3D11_SRV_DIMENSION_TEXTURE2D:
		desc12.Texture2D.MostDetailedMip = desc.Texture2D.MostDetailedMip;
		desc12.Texture2D.MipLevels = desc.Texture2D.MipLevels;
		break;
	case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
		desc12.Texture2DArray.MostDetailedMip = desc.Texture2DArray.MostDetailedMip;
		desc12.Texture2DArray.MipLevels = desc.Texture2DArray.MipLevels;
		desc12.Texture2DArray.FirstArraySlice = desc.Texture2DArray.FirstArraySlice;
		desc12.Texture2DArray.ArraySize = desc.Texture2DArray.ArraySize;
		break;
	case D3D11_SRV_DIMENSION_TEXTURE2DMS:
		break;
	case D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY:
		desc12.Texture2DMSArray.FirstArraySlice = desc.Texture2DMSArray.FirstArraySlice;
		desc12.Texture2DMSArray.ArraySize = desc.Texture2DMSArray.ArraySize;
		break;
	case D3D11_SRV_DIMENSION_TEXTURE3D:
		desc12.Texture3D.MostDetailedMip = desc.Texture3D.MostDetailedMip;
		desc12.Texture3D.MipLevels = desc.Texture3D.MipLevels;
		break;
	case D3D11_SRV_DIMENSION_TEXTURECUBE:
		desc12.TextureCube.MostDetailedMip = desc.TextureCube.MostDetailedMip;
		desc12.TextureCube.MipLevels = desc.TextureCube.MipLevels;
		break;
	case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
		desc12.TextureCubeArray.MostDetailedMip = desc.TextureCubeArray.MostDetailedMip;
		desc12.TextureCubeArray.MipLevels = desc.TextureCubeArray.MipLevels;
		desc12.TextureCubeArray.First2DArrayFace = desc.TextureCubeArray.First2DArrayFace;
		desc12.TextureCubeArray.NumCubes = desc.TextureCubeArray.NumCubes;
		break;
	default:
		return E_INVALIDARG;
	}

	// The stencil half of a depth stencil texture is its second plane
	if (desc.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT || desc.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) {
		if (desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D)
			desc12.Texture2D.PlaneSlice = 1;
		else if (desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY)
			desc12.Texture2DArray.PlaneSlice = 1;
	}

	const auto *source = ShimResourceOf(pResource);
	bool skinned = desc12.ViewDimension == D3D12_SRV_DIMENSION_BUFFER && source->foreign && source->skin_va;
	hr = begin_view(pResource, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, desc.Format, &view, skinned);
	if (FAILED(hr))
		return hr;
	view->mDesc = desc;
	view->v.kind = ShimView::SRV;
	view->v.desc12.srv = desc12;
	return finish_view(view, ppSRView);
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateUnorderedAccessView(ID3D11Resource *pResource, const D3D11_UNORDERED_ACCESS_VIEW_DESC *pDesc, ID3D11UnorderedAccessView **ppUAView)
{
	static bool counter_reported;
	D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {};
	D3D12_UNORDERED_ACCESS_VIEW_DESC desc12 = {};
	ShimUnorderedAccessView *view;
	ShimResourceDesc resource;
	HRESULT hr;

	if (!pResource)
		return E_INVALIDARG;
	if (!ppUAView)
		return S_FALSE;
	*ppUAView = NULL;

	ShimGetResourceDesc(pResource, &resource);
	if (pDesc) {
		desc = *pDesc;
	} else {
		desc.Format = resource.format;
		switch (ShimResourceOf(pResource)->dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			desc.Buffer.NumElements = buffer_elements(&resource);
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			desc.ViewDimension = resource.array_size > 1 ? D3D11_UAV_DIMENSION_TEXTURE1DARRAY : D3D11_UAV_DIMENSION_TEXTURE1D;
			desc.Texture1DArray.ArraySize = resource.array_size;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			desc.ViewDimension = resource.array_size > 1 ? D3D11_UAV_DIMENSION_TEXTURE2DARRAY : D3D11_UAV_DIMENSION_TEXTURE2D;
			desc.Texture2DArray.ArraySize = resource.array_size;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
			desc.Texture3D.WSize = (UINT)-1;
			break;
		}
	}

	desc12.Format = desc.Format;
	desc12.ViewDimension = (D3D12_UAV_DIMENSION)desc.ViewDimension;
	switch (desc.ViewDimension) {
	case D3D11_UAV_DIMENSION_BUFFER:
		desc12.Buffer.FirstElement = desc.Buffer.FirstElement;
		desc12.Buffer.NumElements = desc.Buffer.NumElements;
		if (desc.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_RAW)
			desc12.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		else if (desc.Format == DXGI_FORMAT_UNKNOWN)
			desc12.Buffer.StructureByteStride = resource.stride;
		// As for a shader resource view
		if (desc.Format == DXGI_FORMAT_UNKNOWN && !desc12.Buffer.StructureByteStride)
			return E_INVALIDARG;
		// D3D12 keeps the hidden counter of these in a resource the
		// application provides, which the shim does not do
		if (desc.Buffer.Flags & (D3D11_BUFFER_UAV_FLAG_APPEND | D3D11_BUFFER_UAV_FLAG_COUNTER))
			Dx12ShimNotImplemented("An append or counter buffer view: its counter", &counter_reported);
		break;
	case D3D11_UAV_DIMENSION_TEXTURE1D:
		desc12.Texture1D.MipSlice = desc.Texture1D.MipSlice;
		break;
	case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
		desc12.Texture1DArray.MipSlice = desc.Texture1DArray.MipSlice;
		desc12.Texture1DArray.FirstArraySlice = desc.Texture1DArray.FirstArraySlice;
		desc12.Texture1DArray.ArraySize = desc.Texture1DArray.ArraySize;
		break;
	case D3D11_UAV_DIMENSION_TEXTURE2D:
		desc12.Texture2D.MipSlice = desc.Texture2D.MipSlice;
		break;
	case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
		desc12.Texture2DArray.MipSlice = desc.Texture2DArray.MipSlice;
		desc12.Texture2DArray.FirstArraySlice = desc.Texture2DArray.FirstArraySlice;
		desc12.Texture2DArray.ArraySize = desc.Texture2DArray.ArraySize;
		break;
	case D3D11_UAV_DIMENSION_TEXTURE3D:
		desc12.Texture3D.MipSlice = desc.Texture3D.MipSlice;
		desc12.Texture3D.FirstWSlice = desc.Texture3D.FirstWSlice;
		desc12.Texture3D.WSize = desc.Texture3D.WSize;
		break;
	default:
		return E_INVALIDARG;
	}

	hr = begin_view(pResource, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, desc.Format, &view);
	if (FAILED(hr))
		return hr;
	view->mDesc = desc;
	view->v.kind = ShimView::UAV;
	view->v.desc12.uav = desc12;
	return finish_view(view, ppUAView);
}

static bool deferred_game_target(ID3D11Resource *resource, const ShimResource *backing)
{
	// DrawPath supplies the descriptor for published textures. Detached swap-chain
	// buffers are also foreign, but have no published source to bind.
	return backing->foreign && backing->dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D
		&& static_cast<ShimTexture2D*>(resource)->dhash_source;
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateRenderTargetView(ID3D11Resource *pResource, const D3D11_RENDER_TARGET_VIEW_DESC *pDesc, ID3D11RenderTargetView **ppRTView)
{
	D3D11_RENDER_TARGET_VIEW_DESC desc = {};
	D3D12_RENDER_TARGET_VIEW_DESC desc12 = {};
	ShimRenderTargetView *view;
	ShimResourceDesc resource;
	HRESULT hr;

	if (!pResource)
		return E_INVALIDARG;
	if (!ppRTView)
		return S_FALSE;
	*ppRTView = NULL;

	auto *backing = ShimResourceOf(pResource);
	ShimGetResourceDesc(pResource, &resource);
	if (pDesc) {
		desc = *pDesc;
	} else {
		desc.Format = resource.format;
		switch (backing->dimension) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			return E_INVALIDARG;
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			desc.ViewDimension = resource.array_size > 1 ? D3D11_RTV_DIMENSION_TEXTURE1DARRAY : D3D11_RTV_DIMENSION_TEXTURE1D;
			desc.Texture1DArray.ArraySize = resource.array_size;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			if (resource.samples > 1) {
				desc.ViewDimension = resource.array_size > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D11_RTV_DIMENSION_TEXTURE2DMS;
				desc.Texture2DMSArray.ArraySize = resource.array_size;
			} else {
				desc.ViewDimension = resource.array_size > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DARRAY : D3D11_RTV_DIMENSION_TEXTURE2D;
				desc.Texture2DArray.ArraySize = resource.array_size;
			}
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
			desc.Texture3D.WSize = (UINT)-1;
			break;
		}
	}

	desc12.Format = desc.Format;
	if (!pDesc || desc.Format == DXGI_FORMAT_UNKNOWN) {
		UINT support = 0;
		if (resource.format == DXGI_FORMAT_UNKNOWN
		    || FAILED(CheckFormatSupport(resource.format, &support))
		    || !(support & D3D11_FORMAT_SUPPORT_RENDER_TARGET))
			return E_INVALIDARG;
		desc12.Format = desc.Format = resource.format;
	}
	desc12.ViewDimension = (D3D12_RTV_DIMENSION)desc.ViewDimension;
	switch (desc.ViewDimension) {
	case D3D11_RTV_DIMENSION_BUFFER:
		desc12.Buffer.FirstElement = desc.Buffer.FirstElement;
		desc12.Buffer.NumElements = desc.Buffer.NumElements;
		break;
	case D3D11_RTV_DIMENSION_TEXTURE1D:
		desc12.Texture1D.MipSlice = desc.Texture1D.MipSlice;
		break;
	case D3D11_RTV_DIMENSION_TEXTURE1DARRAY:
		desc12.Texture1DArray.MipSlice = desc.Texture1DArray.MipSlice;
		desc12.Texture1DArray.FirstArraySlice = desc.Texture1DArray.FirstArraySlice;
		desc12.Texture1DArray.ArraySize = desc.Texture1DArray.ArraySize;
		break;
	case D3D11_RTV_DIMENSION_TEXTURE2D:
		desc12.Texture2D.MipSlice = desc.Texture2D.MipSlice;
		break;
	case D3D11_RTV_DIMENSION_TEXTURE2DARRAY:
		desc12.Texture2DArray.MipSlice = desc.Texture2DArray.MipSlice;
		desc12.Texture2DArray.FirstArraySlice = desc.Texture2DArray.FirstArraySlice;
		desc12.Texture2DArray.ArraySize = desc.Texture2DArray.ArraySize;
		break;
	case D3D11_RTV_DIMENSION_TEXTURE2DMS:
		break;
	case D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY:
		desc12.Texture2DMSArray.FirstArraySlice = desc.Texture2DMSArray.FirstArraySlice;
		desc12.Texture2DMSArray.ArraySize = desc.Texture2DMSArray.ArraySize;
		break;
	case D3D11_RTV_DIMENSION_TEXTURE3D:
		desc12.Texture3D.MipSlice = desc.Texture3D.MipSlice;
		desc12.Texture3D.FirstWSlice = desc.Texture3D.FirstWSlice;
		desc12.Texture3D.WSize = desc.Texture3D.WSize;
		break;
	default:
		return E_INVALIDARG;
	}

	hr = begin_view(pResource, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, desc.Format, &view,
		deferred_game_target(pResource, backing));
	if (FAILED(hr))
		return hr;
	view->mDesc = desc;
	view->v.kind = ShimView::RTV;
	view->v.desc12.rtv = desc12;
	return finish_view(view, ppRTView);
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateDepthStencilView(ID3D11Resource *pResource, const D3D11_DEPTH_STENCIL_VIEW_DESC *pDesc, ID3D11DepthStencilView **ppDepthStencilView)
{
	D3D11_DEPTH_STENCIL_VIEW_DESC desc = {};
	D3D12_DEPTH_STENCIL_VIEW_DESC desc12 = {};
	ShimDepthStencilView *view;
	ShimResourceDesc resource;
	HRESULT hr;

	if (!pResource)
		return E_INVALIDARG;
	if (!ppDepthStencilView)
		return S_FALSE;
	*ppDepthStencilView = NULL;

	auto *backing = ShimResourceOf(pResource);
	ShimGetResourceDesc(pResource, &resource);
	if (pDesc) {
		desc = *pDesc;
	} else {
		desc.Format = resource.format;
		switch (backing->dimension) {
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			desc.ViewDimension = resource.array_size > 1 ? D3D11_DSV_DIMENSION_TEXTURE1DARRAY : D3D11_DSV_DIMENSION_TEXTURE1D;
			desc.Texture1DArray.ArraySize = resource.array_size;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			if (resource.samples > 1) {
				desc.ViewDimension = resource.array_size > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D11_DSV_DIMENSION_TEXTURE2DMS;
				desc.Texture2DMSArray.ArraySize = resource.array_size;
			} else {
				desc.ViewDimension = resource.array_size > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DARRAY : D3D11_DSV_DIMENSION_TEXTURE2D;
				desc.Texture2DArray.ArraySize = resource.array_size;
			}
			break;
		default:
			return E_INVALIDARG;
		}
	}

	desc12.Format = desc.Format;
	if (desc.Format == DXGI_FORMAT_UNKNOWN)
		desc12.Format = desc.Format = resource.format;
	if (desc.Format != DXGI_FORMAT_D32_FLOAT && desc.Format != DXGI_FORMAT_D16_UNORM
	    && desc.Format != DXGI_FORMAT_D24_UNORM_S8_UINT && desc.Format != DXGI_FORMAT_D32_FLOAT_S8X24_UINT)
		return E_INVALIDARG;
	if ((desc.Format == DXGI_FORMAT_D32_FLOAT || desc.Format == DXGI_FORMAT_D16_UNORM)
	    && (desc.Flags & D3D11_DSV_READ_ONLY_STENCIL))
		return E_INVALIDARG;
	desc12.ViewDimension = (D3D12_DSV_DIMENSION)desc.ViewDimension;
	// D3D12_DSV_FLAGS has the values of D3D11_DSV_FLAG
	desc12.Flags = (D3D12_DSV_FLAGS)desc.Flags;
	switch (desc.ViewDimension) {
	case D3D11_DSV_DIMENSION_TEXTURE1D:
		desc12.Texture1D.MipSlice = desc.Texture1D.MipSlice;
		break;
	case D3D11_DSV_DIMENSION_TEXTURE1DARRAY:
		desc12.Texture1DArray.MipSlice = desc.Texture1DArray.MipSlice;
		desc12.Texture1DArray.FirstArraySlice = desc.Texture1DArray.FirstArraySlice;
		desc12.Texture1DArray.ArraySize = desc.Texture1DArray.ArraySize;
		break;
	case D3D11_DSV_DIMENSION_TEXTURE2D:
		desc12.Texture2D.MipSlice = desc.Texture2D.MipSlice;
		break;
	case D3D11_DSV_DIMENSION_TEXTURE2DARRAY:
		desc12.Texture2DArray.MipSlice = desc.Texture2DArray.MipSlice;
		desc12.Texture2DArray.FirstArraySlice = desc.Texture2DArray.FirstArraySlice;
		desc12.Texture2DArray.ArraySize = desc.Texture2DArray.ArraySize;
		break;
	case D3D11_DSV_DIMENSION_TEXTURE2DMS:
		break;
	case D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY:
		desc12.Texture2DMSArray.FirstArraySlice = desc.Texture2DMSArray.FirstArraySlice;
		desc12.Texture2DMSArray.ArraySize = desc.Texture2DMSArray.ArraySize;
		break;
	default:
		return E_INVALIDARG;
	}

	hr = begin_view(pResource, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, desc.Format, &view,
		deferred_game_target(pResource, backing));
	if (FAILED(hr))
		return hr;
	view->mDesc = desc;
	view->v.kind = ShimView::DSV;
	view->v.desc12.dsv = desc12;
	return finish_view(view, ppDepthStencilView);
}

// -----------------------------------------------------------------------------
// Shaders

static std::span<const UINT32> dxbc_instructions(const ShimShader &shader)
{
	const BYTE *data = shader.bytecode.data();
	size_t size = shader.bytecode.size();
	const UINT32 *code = NULL;
	UINT32 chunks, offset, bytes = 0, i;

	if (size < 32 || memcmp(data, "DXBC", 4))
		return {};
	memcpy(&chunks, data + 28, 4);
	for (i = 0; i < chunks && 32 + (size_t)(i + 1) * 4 <= size; i++) {
		memcpy(&offset, data + 32 + i * 4, 4);
		if ((size_t)offset + 8 > size)
			return {};
		memcpy(&bytes, data + offset + 4, 4);
		if ((!memcmp(data + offset, "SHDR", 4) || !memcmp(data + offset, "SHEX", 4))
		    && bytes >= 8 && (size_t)offset + 8 + bytes <= size) {
			code = (const UINT32*)(data + offset + 8);
			break;
		}
	}
	if (!code || (code[0] >> 4 & 0xf) > 5 || ((code[0] >> 4 & 0xf) == 5 && (code[0] & 0xf)))
		return {};

	if (code[1] < 2 || code[1] != bytes / sizeof(UINT32))
		return {};
	return {code + 2, code[1] - 2};
}

// Dispatch dimensions alone do not prove coverage. Require a straight-line
// shader with no UAV reads and a full store at SV_DispatchThreadID.xy.
bool ShimOverwritesTexture2D(const ShimShader &shader, const ShimView &view, UINT x, UINT y, UINT z)
{
	const UINT output = std::countr_zero(shader.uav_used);
	if (view.desc12.uav.ViewDimension != D3D12_UAV_DIMENSION_TEXTURE2D
	    || shader.uav_dimension[output] != D3D12_UAV_DIMENSION_TEXTURE2D || z != 1)
		return false;

	const auto &desc = view.resource->desc;
	bool covered = false, stored = false;
	auto code = dxbc_instructions(shader);
	while (!code.empty()) {
		const UINT length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(code[0]);
		if (!length || length > code.size())
			return false;
		const auto op = code.first(length);
		code = code.subspan(length);
		switch (DECODE_D3D10_SB_OPCODE_TYPE(op[0])) {
		case D3D11_SB_OPCODE_DCL_THREAD_GROUP:
			covered = length == 4 && op[3] == 1 && UINT64(x) * op[1] >= max(1ull, desc.Width >> view.range.mip)
				&& UINT64(y) * op[2] >= max(1u, desc.Height >> view.range.mip);
			break;
		case D3D11_SB_OPCODE_STORE_UAV_TYPED:
			if (length < 5 || DECODE_IS_D3D10_SB_OPCODE_EXTENDED(op[0]) || DECODE_IS_D3D10_SB_OPERAND_EXTENDED(op[1])
			    || DECODE_D3D10_SB_OPERAND_TYPE(op[1]) != D3D11_SB_OPERAND_TYPE_UNORDERED_ACCESS_VIEW
			    || DECODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(op[1]) != D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL
			    || op[2] != output || DECODE_IS_D3D10_SB_OPERAND_EXTENDED(op[3])
			    || DECODE_D3D10_SB_OPERAND_TYPE(op[3]) != D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID
			    || DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(op[3]) != D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE
			    || DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_SOURCE(op[3], 0) != D3D10_SB_4_COMPONENT_X
			    || DECODE_D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_SOURCE(op[3], 1) != D3D10_SB_4_COMPONENT_Y)
				return false;
			stored = true;
			break;
		case D3D10_SB_OPCODE_RET:
			return covered && stored && code.empty();
		case D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS:
		case D3D10_SB_OPCODE_DCL_INPUT:
		case D3D10_SB_OPCODE_DCL_TEMPS:
		case D3D10_SB_OPCODE_DCL_CONSTANT_BUFFER:
		case D3D10_SB_OPCODE_DCL_RESOURCE:
		case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_TYPED:
		case D3D10_SB_OPCODE_LD:
		case D3D10_SB_OPCODE_MOV:
		case D3D10_SB_OPCODE_MOVC:
		case D3D10_SB_OPCODE_ADD:
		case D3D10_SB_OPCODE_MUL:
		case D3D10_SB_OPCODE_MAD:
		case D3D10_SB_OPCODE_DIV:
		case D3D10_SB_OPCODE_MIN:
		case D3D10_SB_OPCODE_MAX:
			break;
		default:
			return false;
		}
	}
	return false;
}

// A reset makes the previous contents irrelevant only if no thread can
// observe another thread's writes. Accept direct per-element accesses and
// literal IniParams loads. Unknown instructions leave the dispatch intact.
bool ShimAnalyzeElementwiseCompute(const ShimShader &shader, std::vector<UINT> &param_rows)
{
	if (shader.dxil || !std::has_single_bit(shader.uav_used) || shader.cbv_used
	    || shader.sampler_used || shader.unsupported_srv_range)
		return false;

	const UINT output = std::countr_zero(shader.uav_used);
	auto code = dxbc_instructions(shader);
	bool writes = false, group = false;
	while (!code.empty()) {
		auto opcode = DECODE_D3D10_SB_OPCODE_TYPE(code[0]);
		UINT length = DECODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(code[0]);
		if (!length || length > code.size())
			return false;
		auto args = code.first(length);
		code = code.subspan(length);
		while (DECODE_IS_D3D10_SB_OPCODE_EXTENDED(args.front())) {
			args = args.subspan(1);
			if (args.empty())
				return false;
			auto extension = DECODE_D3D10_SB_EXTENDED_OPCODE_TYPE(args.front());
			if (extension != D3D11_SB_EXTENDED_OPCODE_RESOURCE_DIM && extension != D3D11_SB_EXTENDED_OPCODE_RESOURCE_RETURN_TYPE)
				return false;
		}
		args = args.subspan(1);
		switch (opcode) {
		case D3D11_SB_OPCODE_DCL_THREAD_GROUP:
			if (args.size() != 3 || args[1] != 1 || args[2] != 1)
				return false;
			group = true;
			break;
		case D3D10_SB_OPCODE_DCL_RESOURCE:
			if (args.size() != 3 || args[1] != G->IniParamsReg || args[1] >= SHIM_SRV_SLOTS
			    || shader.srv_dimension[args[1]] != D3D12_SRV_DIMENSION_TEXTURE1D)
				return false;
			break;
		case D3D11_SB_OPCODE_DCL_RESOURCE_STRUCTURED:
			if (args.size() != 3 || args[1] >= SHIM_SRV_SLOTS || !args[2] || args[2] != shader.srv_buffer[args[1]])
				return false;
			break;
		case D3D11_SB_OPCODE_DCL_UNORDERED_ACCESS_VIEW_STRUCTURED:
			if (args.size() != 3 || args[1] != output || !args[2] || args[2] != shader.uav_buffer[output])
				return false;
			break;
		case D3D10_SB_OPCODE_LD:
			// Destination register, literal int4 coordinates and source register.
			if (args.size() != 9 || DECODE_D3D10_SB_OPERAND_TYPE(args[0]) != D3D10_SB_OPERAND_TYPE_TEMP
			    || DECODE_D3D10_SB_OPERAND_TYPE(args[2]) != D3D10_SB_OPERAND_TYPE_IMMEDIATE32
			    || DECODE_D3D10_SB_OPERAND_NUM_COMPONENTS(args[2]) != D3D10_SB_OPERAND_4_COMPONENT
			    || DECODE_D3D10_SB_OPERAND_TYPE(args[7]) != D3D10_SB_OPERAND_TYPE_RESOURCE || args[8] != G->IniParamsReg)
				return false;
			if (std::find(param_rows.begin(), param_rows.end(), args[3]) == param_rows.end())
				param_rows.push_back(args[3]);
			break;
		case D3D11_SB_OPCODE_STORE_STRUCTURED:
		case D3D11_SB_OPCODE_LD_STRUCTURED:
			// The first operand is a register. The next two are the
			// element index (SV_DispatchThreadID.x) and a byte offset.
			if (args.size() != 7 || DECODE_D3D10_SB_OPERAND_TYPE(args[2]) != D3D11_SB_OPERAND_TYPE_INPUT_THREAD_ID
			    || DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(args[2]) != D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE
			    || DECODE_D3D10_SB_OPERAND_4_COMPONENT_SELECT_1(args[2]) != D3D10_SB_4_COMPONENT_X
			    || DECODE_D3D10_SB_OPERAND_TYPE(args[3]) != D3D10_SB_OPERAND_TYPE_IMMEDIATE32
			    || DECODE_D3D10_SB_OPERAND_NUM_COMPONENTS(args[3]) != D3D10_SB_OPERAND_1_COMPONENT)
				return false;
			if (opcode == D3D11_SB_OPCODE_STORE_STRUCTURED) {
				if (DECODE_D3D10_SB_OPERAND_TYPE(args[0]) != D3D11_SB_OPERAND_TYPE_UNORDERED_ACCESS_VIEW || args[1] != output)
					return false;
				writes = true;
			}
			break;
		case D3D10_SB_OPCODE_DCL_GLOBAL_FLAGS:
		case D3D10_SB_OPCODE_DCL_INPUT:
		case D3D10_SB_OPCODE_DCL_TEMPS:
		case D3D10_SB_OPCODE_ADD:
		case D3D10_SB_OPCODE_MUL:
		case D3D10_SB_OPCODE_MAD:
		case D3D10_SB_OPCODE_DIV:
		case D3D10_SB_OPCODE_MIN:
		case D3D10_SB_OPCODE_MAX:
		case D3D10_SB_OPCODE_DP2:
		case D3D10_SB_OPCODE_DP3:
		case D3D10_SB_OPCODE_DP4:
		case D3D10_SB_OPCODE_RSQ:
		case D3D10_SB_OPCODE_SQRT:
		case D3D10_SB_OPCODE_MOV:
		case D3D10_SB_OPCODE_MOVC:
		case D3D10_SB_OPCODE_EQ:
		case D3D10_SB_OPCODE_NE:
		case D3D10_SB_OPCODE_LT:
		case D3D10_SB_OPCODE_GE:
		case D3D10_SB_OPCODE_IF:
		case D3D10_SB_OPCODE_ELSE:
		case D3D10_SB_OPCODE_ENDIF:
		case D3D10_SB_OPCODE_RET:
		case D3D10_SB_OPCODE_RETC:
			break;
		default:
			return false;
		}
	}
	return writes && group;
}

// DXBC declarations supply buffer strides even when reflection is stripped.
// Shader model 4 and 5.0 only, where a register is its own binding.
static void reflect_declarations(ShimShader *shader)
{
	static const BYTE dimensions[] = {
		0, D3D12_SRV_DIMENSION_BUFFER, D3D12_SRV_DIMENSION_TEXTURE1D, D3D12_SRV_DIMENSION_TEXTURE2D,
		D3D12_SRV_DIMENSION_TEXTURE2DMS, D3D12_SRV_DIMENSION_TEXTURE3D, D3D12_SRV_DIMENSION_TEXTURECUBE,
		D3D12_SRV_DIMENSION_TEXTURE1DARRAY, D3D12_SRV_DIMENSION_TEXTURE2DARRAY,
		D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY, D3D12_SRV_DIMENSION_TEXTURECUBEARRAY,
	};
	// Opcodes of the shader bytecode, from d3d11TokenizedProgramFormat.hpp
	enum {
		CUSTOMDATA = 53, DCL_RESOURCE = 88, DCL_CONSTANT_BUFFER = 89, DCL_SAMPLER = 90,
		DCL_UAV_TYPED = 156, DCL_UAV_RAW = 157, DCL_UAV_STRUCTURED = 158,
		DCL_RESOURCE_RAW = 161, DCL_RESOURCE_STRUCTURED = 162,
	};
	UINT32 token, opcode, length, reg, dimension;
	auto instructions = dxbc_instructions(*shader);
	if (instructions.empty())
		return;
	const UINT32 *code = instructions.data(), *end = code + instructions.size(), *operand;
	for (; code < end; code += length) {
		token = code[0];
		opcode = token & 0x7ff;
		length = opcode == CUSTOMDATA ? (code + 1 < end ? code[1] : 0) : token >> 24 & 0x7f;
		if (!length || code + length > end)
			return;
		if (opcode != DCL_RESOURCE && opcode != DCL_CONSTANT_BUFFER && opcode != DCL_SAMPLER
		    && opcode != DCL_RESOURCE_RAW && opcode != DCL_RESOURCE_STRUCTURED
		    && opcode != DCL_UAV_TYPED && opcode != DCL_UAV_RAW && opcode != DCL_UAV_STRUCTURED)
			continue;

		// Past the extensions of the opcode and of the operand to
		// the first index of the operand, the register
		for (operand = code; operand + 1 < code + length && (*operand & 0x80000000); operand++);
		for (operand++; operand + 1 < code + length && (*operand & 0x80000000); operand++);
		if (operand + 1 >= code + length)
			continue;
		reg = operand[1];

		switch (opcode) {
		case DCL_CONSTANT_BUFFER:
			if (reg < SHIM_CBV_SLOTS) {
				shader->cbv_used |= 1u << reg;
				shader->cbv_count = max(shader->cbv_count, reg + 1);
			}
			break;
		case DCL_SAMPLER:
			if (reg < SHIM_SAMPLER_SLOTS) {
				shader->sampler_used |= 1u << reg;
				shader->sampler_count = max(shader->sampler_count, reg + 1);
			}
			break;
		case DCL_RESOURCE:
			dimension = token >> 11 & 0x1f;
			if (reg < SHIM_SRV_SLOTS && dimension && dimension < ARRAYSIZE(dimensions)) {
				shader->srv_used[reg / 64] |= 1ull << (reg % 64);
				shader->srv_dimension[reg] = dimensions[dimension];
				if (dimension == 1 && operand + 2 < code + length)
					shader->srv_buffer[reg] = Dx12BufferBinding(D3D_SIT_TEXTURE, (D3D_RESOURCE_RETURN_TYPE)(operand[2] & 15), 0);
			}
			break;
		case DCL_RESOURCE_RAW:
		case DCL_RESOURCE_STRUCTURED:
			if (reg < SHIM_SRV_SLOTS) {
				shader->srv_used[reg / 64] |= 1ull << (reg % 64);
				shader->srv_dimension[reg] = D3D12_SRV_DIMENSION_BUFFER;
				shader->srv_buffer[reg] = opcode == DCL_RESOURCE_RAW ? (UINT16)DX12_BUFFER_RAW
					: Dx12BufferBinding(D3D_SIT_STRUCTURED, D3D_RETURN_TYPE_MIXED, operand + 2 < code + length ? operand[2] : 0);
			}
			break;
		case DCL_UAV_TYPED:
		case DCL_UAV_RAW:
		case DCL_UAV_STRUCTURED:
			if (reg >= SHIM_UAV_SLOTS)
				break;
			shader->uav_used |= 1ull << reg;
			shader->uav_count = max(shader->uav_count, reg + 1);
			shader->uav_dimension[reg] = D3D12_UAV_DIMENSION_BUFFER;
			// Of a typed view only, in the values of DCL_RESOURCE
			switch (opcode == DCL_UAV_TYPED ? token >> 11 & 0x1f : 1) {
			case 2: shader->uav_dimension[reg] = D3D12_UAV_DIMENSION_TEXTURE1D; break;
			case 3: shader->uav_dimension[reg] = D3D12_UAV_DIMENSION_TEXTURE2D; break;
			case 5: shader->uav_dimension[reg] = D3D12_UAV_DIMENSION_TEXTURE3D; break;
			case 7: shader->uav_dimension[reg] = D3D12_UAV_DIMENSION_TEXTURE1DARRAY; break;
			case 8: shader->uav_dimension[reg] = D3D12_UAV_DIMENSION_TEXTURE2DARRAY; break;
			}
			if (shader->uav_dimension[reg] == D3D12_UAV_DIMENSION_BUFFER) {
				UINT extra = operand + 2 < code + length ? operand[2] : 0;
				if (opcode == DCL_UAV_RAW)
					shader->uav_buffer[reg] = DX12_BUFFER_RAW;
				else if (opcode == DCL_UAV_STRUCTURED)
					shader->uav_buffer[reg] = Dx12BufferBinding(D3D_SIT_UAV_RWSTRUCTURED, D3D_RETURN_TYPE_MIXED, extra);
				else
					shader->uav_buffer[reg] = Dx12BufferBinding(D3D_SIT_UAV_RWTYPED, (D3D_RESOURCE_RETURN_TYPE)(extra & 15), 0);
			}
			break;
		}
	}
}

// The reflection of DXBC and that of DXIL have the same methods on different
// interfaces. False if the reflection could not be read.
template <class Reflection, class ShaderDesc, class BindDesc>
static bool reflect_bindings(Reflection *reflection, ShimShader *shader)
{
	BindDesc bind;
	ShaderDesc desc;
	UINT i, reg;

	if (FAILED(reflection->GetDesc(&desc)))
		return false;
	shader->reflected = true;

	for (i = 0; i < desc.BoundResources; i++) {
		if (FAILED(reflection->GetResourceBindingDesc(i, &bind)))
			continue;

		if (bind.Type == D3D_SIT_TBUFFER || bind.Type == D3D_SIT_TEXTURE || bind.Type == D3D_SIT_STRUCTURED
		    || bind.Type == D3D_SIT_BYTEADDRESS || bind.Type == D3D_SIT_RTACCELERATIONSTRUCTURE) {
			shader->uses_acceleration_structure |= bind.Type == D3D_SIT_RTACCELERATIONSTRUCTURE;
			if (!bind.BindCount || bind.BindPoint >= SHIM_SRV_SLOTS || bind.BindCount > SHIM_SRV_SLOTS - bind.BindPoint) {
				shader->unsupported_srv_range = true;
				Dx12LogInfo("*** Unsupported SRV range in mod %s shader: %s at t%u, count %u (limit: %u slots)\n",
					dx12_stage_names[shader->stage], bind.Name ? bind.Name : "(unnamed)",
					bind.BindPoint, bind.BindCount, SHIM_SRV_SLOTS);
			}
			for (reg = bind.BindPoint; reg < SHIM_SRV_SLOTS && reg - bind.BindPoint < max(1u, bind.BindCount); reg++) {
				shader->srv_used[reg / 64] |= 1ull << (reg % 64);
				shader->srv_dimension[reg] = D3D12_SRV_DIMENSION_BUFFER;
				if (bind.Type == D3D_SIT_RTACCELERATIONSTRUCTURE)
					shader->srv_dimension[reg] = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
				else if (bind.Type == D3D_SIT_TEXTURE && bind.Dimension != D3D_SRV_DIMENSION_BUFFEREX)
					shader->srv_dimension[reg] = (BYTE)bind.Dimension;
				if (shader->srv_dimension[reg] == D3D12_SRV_DIMENSION_BUFFER) {
					UINT16 binding = Dx12BufferBinding(bind.Type, bind.ReturnType, bind.NumSamples);
					if (binding)
						shader->srv_buffer[reg] = binding;
				}
			}
			continue;
		}

		for (reg = bind.BindPoint; reg < SHIM_SRV_SLOTS && reg - bind.BindPoint < max(1u, bind.BindCount); reg++) {
			switch (bind.Type) {
			case D3D_SIT_CBUFFER:
				if (reg < SHIM_CBV_SLOTS) {
					shader->cbv_used |= 1u << reg;
					shader->cbv_count = max(shader->cbv_count, reg + 1);
				}
				break;
			case D3D_SIT_SAMPLER:
				if (reg < SHIM_SAMPLER_SLOTS) {
					shader->sampler_used |= 1u << reg;
					shader->sampler_count = max(shader->sampler_count, reg + 1);
				}
				break;
			case D3D_SIT_UAV_RWTYPED:
			case D3D_SIT_UAV_RWSTRUCTURED:
			case D3D_SIT_UAV_RWBYTEADDRESS:
			case D3D_SIT_UAV_APPEND_STRUCTURED:
			case D3D_SIT_UAV_CONSUME_STRUCTURED:
			case D3D_SIT_UAV_RWSTRUCTURED_WITH_COUNTER:
				if (reg < SHIM_UAV_SLOTS) {
					shader->uav_used |= 1ull << reg;
					shader->uav_count = max(shader->uav_count, reg + 1);
					shader->uav_dimension[reg] = D3D12_UAV_DIMENSION_BUFFER;
					switch (bind.Type == D3D_SIT_UAV_RWTYPED ? bind.Dimension : D3D_SRV_DIMENSION_BUFFER) {
					case D3D_SRV_DIMENSION_TEXTURE1D:
						shader->uav_dimension[reg] = D3D12_UAV_DIMENSION_TEXTURE1D;
						break;
					case D3D_SRV_DIMENSION_TEXTURE1DARRAY:
						shader->uav_dimension[reg] = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
						break;
					case D3D_SRV_DIMENSION_TEXTURE2D:
						shader->uav_dimension[reg] = D3D12_UAV_DIMENSION_TEXTURE2D;
						break;
					case D3D_SRV_DIMENSION_TEXTURE2DARRAY:
						shader->uav_dimension[reg] = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
						break;
					case D3D_SRV_DIMENSION_TEXTURE3D:
						shader->uav_dimension[reg] = D3D12_UAV_DIMENSION_TEXTURE3D;
						break;
					}
					if (shader->uav_dimension[reg] == D3D12_UAV_DIMENSION_BUFFER) {
						UINT16 binding = Dx12BufferBinding(bind.Type, bind.ReturnType, bind.NumSamples);
						if (binding)
							shader->uav_buffer[reg] = binding;
					}
				}
				break;
			}
		}
	}

	return true;
}

static void reflect_shader(ShimShader *shader)
{
	ID3D11ShaderReflection *reflection11 = NULL;
	ID3D12ShaderReflection *reflection12 = NULL;
	bool read = false;

	shader->dxil = Dx12BytecodeIsDxil(shader->bytecode.data(), shader->bytecode.size());
	if (shader->stage == DX12_STAGE_PS)
		shader->targets = Dx12ReadPixelTargets(shader->bytecode.data(), shader->bytecode.size(), shader->target_mask);
	if (!shader->dxil)
		reflect_declarations(shader);
	if (shader->dxil) {
		if (Dx12DxcReflect(shader->bytecode.data(), shader->bytecode.size(), &reflection12)) {
			read = reflect_bindings<ID3D12ShaderReflection, D3D12_SHADER_DESC, D3D12_SHADER_INPUT_BIND_DESC>(reflection12, shader);
			reflection12->Release();
		}
	} else if (SUCCEEDED(D3DReflect(shader->bytecode.data(), shader->bytecode.size(), IID_PPV_ARGS(&reflection11)))) {
		read = reflect_bindings<ID3D11ShaderReflection, D3D11_SHADER_DESC, D3D11_SHADER_INPUT_BIND_DESC>(reflection11, shader);
		reflection11->Release();
	}
	if (!read) {
		Dx12LogInfo("*** No reflection for a %s %s shader of a mod, it will be given no resources\n",
			shader->dxil ? "DXIL" : "DXBC", dx12_stage_names[shader->stage]);
	}
	for (UINT64 slots : shader->srv_used) {
		for (; slots; slots &= slots - 1)
			shader->srv_count++;
	}
}

void ShimReflectShader(ShimShader *shader)
{
	reflect_shader(shader);
}

bool ShimSetShaderSpirv(ID3D11DeviceChild *shader, ID3DBlob *bytecode, std::string *errors)
{
	if (bytecode->GetBufferSize() % sizeof(uint32_t))
		return false;
	auto *object = ShimShaderOf(shader);
	std::vector<uint32_t> code(bytecode->GetBufferSize() / sizeof(uint32_t));
	memcpy(code.data(), bytecode->GetBufferPointer(), bytecode->GetBufferSize());
	VkShimShaderInfo info{};
	return ShimSupportsShaderSpirv(code) && VkShimFinishSpirv(&code, object->stage, &info, errors)
		&& VkShimAttachShader(object, code, info);
}

template <class Interface>
static HRESULT create_shader(Dx12ShaderStage stage, const void *bytecode, SIZE_T length, Interface **out)
{
	ShimShaderObject<Interface> *shader;

	if (!bytecode || !length)
		return E_INVALIDARG;
	if (!out)
		return S_FALSE;

	shader = new ShimShaderObject<Interface>();
	shader->s.stage = stage;
	shader->s.id = ShimNextId();
	shader->s.hash = fnv_64_buf(bytecode, length);
	shader->s.bytecode.assign((const BYTE*)bytecode, (const BYTE*)bytecode + length);
	reflect_shader(&shader->s);

	*out = shader;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateVertexShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11VertexShader **ppVertexShader)
{
	return create_shader(DX12_STAGE_VS, pShaderBytecode, BytecodeLength, ppVertexShader);
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateGeometryShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11GeometryShader **ppGeometryShader)
{
	return create_shader(DX12_STAGE_GS, pShaderBytecode, BytecodeLength, ppGeometryShader);
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreatePixelShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11PixelShader **ppPixelShader)
{
	return create_shader(DX12_STAGE_PS, pShaderBytecode, BytecodeLength, ppPixelShader);
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateHullShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11HullShader **ppHullShader)
{
	return create_shader(DX12_STAGE_HS, pShaderBytecode, BytecodeLength, ppHullShader);
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateDomainShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11DomainShader **ppDomainShader)
{
	return create_shader(DX12_STAGE_DS, pShaderBytecode, BytecodeLength, ppDomainShader);
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateComputeShader(const void *pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage *pClassLinkage, ID3D11ComputeShader **ppComputeShader)
{
	return create_shader(DX12_STAGE_CS, pShaderBytecode, BytecodeLength, ppComputeShader);
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC *pInputElementDescs, UINT NumElements, const void *pShaderBytecodeWithInputSignature, SIZE_T BytecodeLength, ID3D11InputLayout **ppInputLayout)
{
	ShimInputLayout *layout;
	UINT i;

	if (!pInputElementDescs && NumElements)
		return E_INVALIDARG;
	if (!ppInputLayout)
		return S_FALSE;

	layout = new ShimInputLayout();
	layout->mId = ShimNextId();
	layout->mSemantics.reserve(NumElements);
	for (i = 0; i < NumElements; i++) {
		const D3D11_INPUT_ELEMENT_DESC &element = pInputElementDescs[i];

		layout->mSemantics.push_back(element.SemanticName);
		// D3D12_INPUT_CLASSIFICATION has the values of
		// D3D11_INPUT_CLASSIFICATION
		layout->mElements.push_back({ layout->mSemantics.back().c_str(), element.SemanticIndex, element.Format,
			element.InputSlot, element.AlignedByteOffset, (D3D12_INPUT_CLASSIFICATION)element.InputSlotClass,
			element.InstanceDataStepRate });
	}

	*ppInputLayout = layout;
	return S_OK;
}

// -----------------------------------------------------------------------------
// State objects

HRESULT STDMETHODCALLTYPE ShimDevice::CreateBlendState(const D3D11_BLEND_DESC *pBlendStateDesc, ID3D11BlendState **ppBlendState)
{
	ShimBlendState *state;

	if (!pBlendStateDesc)
		return E_INVALIDARG;
	if (!ppBlendState)
		return S_FALSE;

	state = new ShimBlendState();
	state->mDesc = *pBlendStateDesc;
	*ppBlendState = state;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC *pDepthStencilDesc, ID3D11DepthStencilState **ppDepthStencilState)
{
	ShimDepthStencilState *state;

	if (!pDepthStencilDesc)
		return E_INVALIDARG;
	if (!ppDepthStencilState)
		return S_FALSE;

	state = new ShimDepthStencilState();
	state->mDesc = *pDepthStencilDesc;
	*ppDepthStencilState = state;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateRasterizerState(const D3D11_RASTERIZER_DESC *pRasterizerDesc, ID3D11RasterizerState **ppRasterizerState)
{
	ShimRasterizerState *state;

	if (!pRasterizerDesc)
		return E_INVALIDARG;
	if (!ppRasterizerState)
		return S_FALSE;

	state = new ShimRasterizerState();
	state->mDesc = *pRasterizerDesc;
	*ppRasterizerState = state;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE ShimDevice::CreateSamplerState(const D3D11_SAMPLER_DESC *pSamplerDesc, ID3D11SamplerState **ppSamplerState)
{
	ShimSamplerState *state;

	if (!pSamplerDesc)
		return E_INVALIDARG;
	if (!ppSamplerState)
		return S_FALSE;

	state = new ShimSamplerState();
	state->mDesc = *pSamplerDesc;
	if (ShimNative()) {
		HRESULT hr = VkShimCreateSampler(state);
		if (FAILED(hr)) {
			state->Release();
			*ppSamplerState = nullptr;
			return hr;
		}
		*ppSamplerState = state;
		return S_OK;
	}
	state->mHandle = Dx12ShimAllocDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
	if (!state->mHandle.ptr) {
		state->Release();
		return E_OUTOFMEMORY;
	}
	// The two sampler descriptions are the same struct
	dx12_shim->device->CreateSampler((const D3D12_SAMPLER_DESC*)pSamplerDesc, state->mHandle);

	*ppSamplerState = state;
	return S_OK;
}

#include "generated/ShimDevice.stub.inl"
