#include "VkShimInternal.h"
#include "../VkDrawPath.h"
#include "../../dx12/PresentPass.h"
#include <algorithm>
#include <cmath>

bool VkShimAccessible(ShimResource *r, bool write, bool overwrite)
{
	if (!r || !r->vk || r->vk->owner != vkshim || (r->vk->present_only && !Dx12ShimPresentBufferUsable(r)))
		return false;
	if (write && !r->cpu_only && r->readback_pending && FAILED(VkShimFetchReadback(r, r->byte_width, true)))
		return false;
	return ShimPrepareAccess(r, write, overwrite);
}

bool VkShimWriteBuffer(ShimResource *r, UINT64 offset, const void *data, UINT64 bytes)
{
	if (!data || !bytes || !r->vk || offset > r->desc.Width || bytes > r->desc.Width - offset)
		return false;
	VkBuffer upload;
	VkBufferCopy copy = {0, offset, bytes};
	BYTE *dst = VkShimUpload(bytes, 16, &upload, &copy.srcOffset);
	if (!dst || !VkShimAccessible(r, true, !offset && bytes >= r->byte_width))
		return false;
	memcpy(dst, data, (size_t)bytes);
	return VkShimRecord([s = r->vk, upload, copy](VkCommandBuffer cmd) {
		VkShimAccess(cmd, s, true);
		vkshim->api.CmdCopyBuffer(cmd, upload, s->buffer, 1, &copy);
	});
}

static VkImageSubresourceLayers layers(const ShimResource *r, UINT index)
{
	return {r->vk->aspects, index % r->desc.MipLevels, index / r->desc.MipLevels, 1};
}

static VkExtent3D mip_extent(const ShimResource *r, UINT mip)
{
	return {max(1u, (UINT)r->desc.Width >> mip), max(1u, r->desc.Height >> mip),
		r->dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? max(1u, (UINT)r->desc.DepthOrArraySize >> mip) : 1};
}

static bool region(VkExtent3D full, const D3D11_BOX *box, VkOffset3D &offset, VkExtent3D &size)
{
	size = full;
	if (!box)
		return true;
	if (box->right > full.width || box->bottom > full.height || box->back > full.depth ||
			box->left >= box->right || box->top >= box->bottom || box->front >= box->back)
		return false;
	offset = {(int32_t)box->left, (int32_t)box->top, (int32_t)box->front};
	size = {box->right - box->left, box->bottom - box->top, box->back - box->front};
	return true;
}

bool VkShimWriteImage(ShimResource *r, UINT index, const void *data, UINT pitch, UINT slice, const D3D11_BOX *box)
{
	if (!r->vk || (r->vk->present_only && !(r->vk->swapchain_usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) || !data || index >= (UINT)r->desc.MipLevels * ShimTextureArraySize(r->desc))
		return false;
	auto *s = r->vk;
	VkBufferImageCopy copy{};
	copy.imageSubresource = layers(r, index);
	if (!region(mip_extent(r, copy.imageSubresource.mipLevel), box, copy.imageOffset, copy.imageExtent))
		return false;
	bool compressed = s->format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && s->format <= VK_FORMAT_BC7_SRGB_BLOCK;
	UINT block = compressed ? 4 : 1;
	UINT width = (copy.imageExtent.width + block - 1) / block, rows = (copy.imageExtent.height + block - 1) / block;
	UINT element = VkShimTexelBytes(r->desc.Format);
	UINT row = width * element;
	if (!pitch) pitch = row;
	if (!slice) slice = pitch * rows;
	if (!row || pitch < row || !VkShimAccessible(r, true))
		return false;
	for (UINT plane = 0; plane < r->plane_count; ++plane) {
		UINT stride = r->plane_count == 2 ? (plane ? 1 : 4) : element;
		if (r->plane_count == 2)
			copy.imageSubresource.aspectMask = plane ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
		VkBuffer upload;
		BYTE *dst = VkShimUpload((VkDeviceSize)width * stride * rows * copy.imageExtent.depth,
			max(4u, stride), &upload, &copy.bufferOffset);
		if (!dst)
			return false;
		for (UINT z = 0; z < copy.imageExtent.depth; ++z) {
			for (UINT y = 0; y < rows; ++y) {
				const BYTE *src = (const BYTE*)data + (size_t)z * slice + (size_t)y * pitch;
				if (r->plane_count == 1) {
					memcpy(dst, src, row);
				} else {
					const UINT first = plane ? (s->format == VK_FORMAT_D24_UNORM_S8_UINT ? 3 : 4) : 0;
					for (UINT x = 0; x < width; ++x)
						memcpy(dst + x * stride, src + x * element + first, stride);
				}
				dst += width * stride;
			}
		}
		if (!VkShimRecord([s, upload, copy](VkCommandBuffer cmd) {
			VkShimAccess(cmd, s, true, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			vkshim->api.CmdCopyBufferToImage(cmd, upload, s->image, s->layout, 1, &copy);
		}))
			return false;
	}
	return true;
}

bool VkShimRetainBuffer(ShimResource *dst, VkBuffer src, VkDeviceSize offset)
{
	auto *to = dst->vk;
	if (!to->mapped || !VkShimAccessible(dst, true, true))
		return false;
	VkBufferCopy copy = {offset, 0, dst->byte_width};
	if (!VkShimRecord([src, to, copy](VkCommandBuffer cmd) {
		VkShimCopyAccess(cmd, nullptr, to);
		vkshim->api.CmdCopyBuffer(cmd, src, to->buffer, 1, &copy);
	}))
		return false;
	dst->readback_fence = VkShimPendingValue();
	dst->readback_pending = true;
	return true;
}

struct BufferCopy {
	VkShimResourceState *from, *to;
	VkBufferCopy region;

	void operator()(VkCommandBuffer cmd) const
	{
		VkShimCopyAccess(cmd, from, to);
		vkshim->api.CmdCopyBuffer(cmd, from->buffer, to->buffer, 1, &region);
	}
};

bool VkShimCopyBuffer(ShimResource *dst, UINT64 offset, ShimResource *src, UINT64 first, UINT64 bytes)
{
	if (src == dst || !bytes || !VkShimAccessible(src, false))
		return false;
	if (dst->cpu_only && !VkShimReadbackBuffer(dst))
		return false;
	if (!VkShimAccessible(dst, true, !offset && bytes == dst->byte_width))
		return false;
	VkBufferCopy copy = {first, offset, bytes};
	bool recorded = VkShimRecord(BufferCopy{src->vk, dst->vk, copy});
	if (recorded && dst->cpu_only) {
		auto &regions = dst->vk->readback_regions;
		if (!dst->readback_pending || bytes == dst->byte_width)
			regions.clear();
		regions.push_back(copy);
	}
	return recorded;
}

HRESULT VkShimFetchReadback(ShimResource *r, UINT bytes, bool wait)
{
	if (FAILED(VkShimDeviceStatus()))
		return DXGI_ERROR_DEVICE_REMOVED;
	auto *s = r->vk;
	if (!s || s->owner != vkshim || !s->mapped)
		return E_FAIL;
	if (!r->cpu_only && r->readback_fence > vkshim->submitted) {
		// Before submission the snapshot has no fence to wait on. The
		// published range is still the game's mapped input for this frame.
		VkBuffer buffer;
		VkDeviceSize offset, size;
		if (!VkModsGameBuffer(r, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &buffer, &offset, &size))
			return DXGI_ERROR_WAS_STILL_DRAWING;
		VkScopeFillShadow(r, 0, bytes);
		r->readback_pending = false;
		return S_OK;
	}
	if (!VkShimValueReached(r->readback_fence)) {
		if (!wait)
			return DXGI_ERROR_WAS_STILL_DRAWING;
		HRESULT hr = r->cpu_only ? VkShimSubmitAndWait() : VkShimWaitForValue(r->readback_fence);
		if (FAILED(hr))
			return hr;
		if (r->cpu_only && !VkShimValueReached(r->readback_fence))
			return E_FAIL;
	}
	if (!s->coherent) {
		VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
		range.memory = s->host_memory;
		range.size = VK_WHOLE_SIZE;
		if (vkshim->api.InvalidateMappedMemoryRanges(vkshim->device, 1, &range) != VK_SUCCESS)
			return E_FAIL;
	}
	if (!r->cpu_only)
		memcpy(r->shadow.data(), s->mapped, bytes);
	for (auto &copy : s->readback_regions) {
		if (copy.dstOffset + copy.size > bytes)
			return E_FAIL;
		memcpy(r->shadow.data() + copy.dstOffset, (BYTE*)s->mapped + copy.dstOffset, (size_t)copy.size);
	}
	s->readback_regions.clear();
	r->readback_pending = false;
	return S_OK;
}

void VkShimCopyImage(ShimResource *dst, UINT index, UINT x, UINT y, UINT z, ShimResource *src, UINT first, const D3D11_BOX *box)
{
	if (!dst->vk || !src->vk || dst->vk->aspects != src->vk->aspects)
		return;
	if ((src->vk->present_only && !(src->vk->swapchain_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) ||
			(dst->vk->present_only && !(dst->vk->swapchain_usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)))
		return;
	VkImageCopy copy{};
	copy.srcSubresource = layers(src, first);
	copy.dstSubresource = layers(dst, index);
	copy.dstOffset = {(int32_t)x, (int32_t)y, (int32_t)z};
	if (!region(mip_extent(src, copy.srcSubresource.mipLevel), box, copy.srcOffset, copy.extent))
		return;
	auto target = mip_extent(dst, copy.dstSubresource.mipLevel);
	if (x > target.width || y > target.height || z > target.depth || copy.extent.width > target.width - x ||
			copy.extent.height > target.height - y || copy.extent.depth > target.depth - z)
		return;
	if (!VkShimAccessible(src, false) || !VkShimAccessible(dst, true))
		return;
	VkShimRecord([from = src->vk, to = dst->vk, copy](VkCommandBuffer cmd) mutable {
		VkShimCopyAccess(cmd, from, to);
		for (UINT bit = 1; bit <= VK_IMAGE_ASPECT_STENCIL_BIT; bit <<= 1) {
			if (!(from->aspects & bit))
				continue;
			copy.srcSubresource.aspectMask = copy.dstSubresource.aspectMask = bit;
			vkshim->api.CmdCopyImage(cmd, from->image, from->layout, to->image, to->layout, 1, &copy);
		}
	});
}

bool VkShimCopyOut(ShimResource *src, UINT64 offset, UINT64 bytes, VkBuffer dst, VkDeviceSize at)
{
	if (!bytes || !src->vk || !src->vk->buffer || offset > src->desc.Width || bytes > src->desc.Width - offset
			|| !VkShimAccessible(src, false))
		return false;
	VkBufferCopy copy = {offset, at, bytes};
	auto *from = src->vk;
	// Adjacent copies can read the same source without a transfer-write to
	// transfer-read barrier. Keep the first copy for later uses of its target.
	if (!vkshim->pending.empty()) {
		auto *previous = vkshim->pending.back().target<BufferCopy>();
		if (previous && previous->to == from && offset >= previous->region.dstOffset &&
				offset + bytes <= previous->region.dstOffset + previous->region.size) {
			from = previous->from;
			copy.srcOffset = previous->region.srcOffset + (offset - previous->region.dstOffset);
		}
	}
	return VkShimRecord([from, dst, copy](VkCommandBuffer cmd) {
		VkShimAccess(cmd, from, false);
		vkshim->api.CmdCopyBuffer(cmd, from->buffer, dst, 1, &copy);
	});
}

bool VkShimCopyImageOut(ShimResource *src, VkImage dst, bool filled)
{
	if (!src->vk || !src->vk->image || src->vk->present_only || src->vk->aspects != VK_IMAGE_ASPECT_COLOR_BIT
			|| src->dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D || !VkShimAccessible(src, false))
		return false;
	std::vector<VkImageCopy> copies(src->desc.MipLevels);
	for (UINT mip = 0; mip < src->desc.MipLevels; ++mip) {
		auto &copy = copies[mip];
		copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, src->desc.DepthOrArraySize};
		copy.dstSubresource = copy.srcSubresource;
		copy.extent = mip_extent(src, mip);
	}
	VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, src->desc.MipLevels, 0, src->desc.DepthOrArraySize};
	return VkShimRecord([from = src->vk, dst, filled, range, copies = std::move(copies)](VkCommandBuffer cmd) {
		auto &api = vkshim->api;
		VkShimAccess(cmd, from, false, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		b.srcAccessMask = filled ? VK_ACCESS_SHADER_READ_BIT : 0;
		b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		b.oldLayout = filled ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
		b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = dst;
		b.subresourceRange = range;
		api.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
		api.CmdCopyImage(cmd, from->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			(uint32_t)copies.size(), copies.data());
		b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		api.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
	});
}

static bool integer_format(DXGI_FORMAT f)
{
	switch (f) {
	case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
	case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT:
	case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
	case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SINT:
	case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16G16_SINT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SINT:
	case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R10G10B10A2_UINT:
	case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R8G8_SINT: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SINT:
		return true;
	default: return false;
	}
}

static bool clear_image(ShimResource *resource, VkImageSubresourceRange range, VkClearColorValue color)
{
	if (!VkShimAccessible(resource, true) || (resource->vk->present_only && !(resource->vk->swapchain_usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)))
		return false;
	return VkShimRecord([s = resource->vk, range, color](VkCommandBuffer cmd) {
		VkShimAccess(cmd, s, true, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		vkshim->api.CmdClearColorImage(cmd, s->image, s->layout, &color, 1, &range);
	});
}

void VkShimClearColor(ShimView *v, const void *values, bool integer)
{
	static bool unsupported;
	if (!v || !v->vk || !v->resource->vk || v->vk->owner != vkshim)
		return;
	auto *s = v->resource->vk;
	auto format = v->format;
	VkClearColorValue color;
	memcpy(&color, values, sizeof(color));
	if (s->buffer) {
		if (!(format == DXGI_FORMAT_R32_FLOAT || (integer && (format == DXGI_FORMAT_R32_UINT || format == DXGI_FORMAT_R32_SINT ||
				format == DXGI_FORMAT_R32_TYPELESS || format == DXGI_FORMAT_UNKNOWN)))) {
			Dx12ShimNotImplemented("Native buffer clear for this view format", &unsupported);
			return;
		}
		if ((v->vk->offset | v->vk->bytes) & 3 || !VkShimAccessible(v->resource, true))
			return;
		VkShimRecord([s, offset = v->vk->offset, bytes = v->vk->bytes, word = color.uint32[0]](VkCommandBuffer cmd) {
			VkShimAccess(cmd, s, true);
			vkshim->api.CmdFillBuffer(cmd, s->buffer, offset, bytes, word);
		});
		return;
	}
	bool float32 = format == DXGI_FORMAT_R32_FLOAT || format == DXGI_FORMAT_R32G32_FLOAT ||
		format == DXGI_FORMAT_R32G32B32_FLOAT || format == DXGI_FORMAT_R32G32B32A32_FLOAT;
	bool integral = integer_format(format);
	if (v->kind == ShimView::UAV && (integer ? !integral && !float32 : integral)) {
		Dx12ShimNotImplemented("Native image clear for this view format", &unsupported);
		return;
	}
	if (v->kind == ShimView::RTV && integral) {
		for (UINT i = 0; i < 4; ++i)
			color.uint32[i] = (UINT)(INT64)color.float32[i];
	}
	auto *dst = v->resource;
	auto range = v->vk->range;
	auto size = mip_extent(dst, range.baseMipLevel);
	UINT first = 0, depth = size.depth;
	if (dst->dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
		first = v->kind == ShimView::UAV ? v->desc12.uav.Texture3D.FirstWSlice : v->desc12.rtv.Texture3D.FirstWSlice;
		if (first >= size.depth)
			return;
		depth = min(size.depth - first, v->kind == ShimView::UAV ? v->desc12.uav.Texture3D.WSize : v->desc12.rtv.Texture3D.WSize);
	}
	if (!depth)
		return;
	if (depth == size.depth && VkShimFormat(format) == s->format) {
		clear_image(dst, range, color);
		return;
	}

	// ClearColorImage takes the format of the image and addresses whole 3D mips.
	ShimResource temporary{};
	temporary.dimension = dst->dimension;
	auto desc = dst->desc;
	desc.Format = format;
	desc.Width = size.width;
	desc.Height = size.height;
	desc.DepthOrArraySize = (UINT16)(dst->dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D ? depth : range.layerCount);
	desc.MipLevels = 1;
	desc.Flags = D3D12_RESOURCE_FLAG_NONE;
	if (FAILED(VkShimCreateResource(&temporary, desc, 0)))
		return;
	if (clear_image(&temporary, temporary.vk->range, color)) {
		for (UINT i = 0; i < range.layerCount; ++i) {
			UINT index = (range.baseArrayLayer + i) * dst->desc.MipLevels + range.baseMipLevel;
			VkShimCopyImage(dst, index, 0, 0, first, &temporary, i, nullptr);
		}
	}
	VkShimDestroyResource(&temporary);
}

void VkShimClearDepth(ShimView *v, UINT flags, float depth, UINT8 stencil)
{
	if (!v || !v->vk)
		return;
	flags &= ~v->read_only_planes;
	if (!flags || !VkShimAccessible(v->resource, true))
		return;
	auto range = v->vk->range;
	range.aspectMask &= ((flags & D3D11_CLEAR_DEPTH) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
		((flags & D3D11_CLEAR_STENCIL) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
	if (!range.aspectMask)
		return;
	VkClearDepthStencilValue value = {depth, stencil};
	VkShimRecord([s = v->resource->vk, value, range](VkCommandBuffer cmd) {
		VkShimAccess(cmd, s, true, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		vkshim->api.CmdClearDepthStencilImage(cmd, s->image, s->layout, &value, 1, &range);
	});
}
