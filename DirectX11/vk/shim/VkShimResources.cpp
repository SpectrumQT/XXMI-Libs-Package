#include "VkShimInternal.h"
#include "util.h"
#include <algorithm>
#include <memory>

uint32_t VkShimMemoryType(uint32_t bits, VkMemoryPropertyFlags require, VkMemoryPropertyFlags prefer)
{
	const auto &m = vkshim->memory;
	uint32_t fallback = UINT_MAX;
	for (uint32_t i = 0; i < m.memoryTypeCount; ++i) {
		auto flags = m.memoryTypes[i].propertyFlags;
		if (!(bits & (1u << i)) || (flags & require) != require)
			continue;
		if ((flags & prefer) == prefer)
			return i;
		if (fallback == UINT_MAX)
			fallback = i;
	}
	return fallback;
}

template<class Info>
static void sharing(Info &ci)
{
	if (vkshim->families.size() > 1) {
		ci.sharingMode = VK_SHARING_MODE_CONCURRENT;
		ci.pQueueFamilyIndices = vkshim->families.data();
		ci.queueFamilyIndexCount = (uint32_t)vkshim->families.size();
	}
}

bool VkShimHostBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage, VkMemoryPropertyFlags require, VkMemoryPropertyFlags prefer,
		VkBuffer *buffer, VkDeviceMemory *memory, void **mapped, bool *coherent)
{
	auto &r = *vkshim;
	VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	ci.size = bytes;
	ci.usage = usage;
	sharing(ci);
	if (r.api.CreateBuffer(r.device, &ci, nullptr, buffer) != VK_SUCCESS)
		return false;
	VkMemoryRequirements req;
	r.api.GetBufferMemoryRequirements(r.device, *buffer, &req);
	VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	ai.memoryTypeIndex = VkShimMemoryType(req.memoryTypeBits, require, prefer);
	ai.allocationSize = req.size;
	if (ai.memoryTypeIndex != UINT_MAX && r.api.AllocateMemory(r.device, &ai, nullptr, memory) == VK_SUCCESS &&
			r.api.BindBufferMemory(r.device, *buffer, *memory, 0) == VK_SUCCESS &&
			r.api.MapMemory(r.device, *memory, 0, VK_WHOLE_SIZE, 0, mapped) == VK_SUCCESS) {
		*coherent = !!(r.memory.memoryTypes[ai.memoryTypeIndex].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
		return true;
	}
	r.api.DestroyBuffer(r.device, *buffer, nullptr);
	r.api.FreeMemory(r.device, *memory, nullptr);
	*buffer = VK_NULL_HANDLE;
	*memory = VK_NULL_HANDLE;
	return false;
}

BYTE *VkShimUpload(VkDeviceSize bytes, VkDeviceSize align, VkBuffer *buffer, VkDeviceSize *offset)
{
	const VkDeviceSize page_size = 4u << 20;
	if (!bytes)
		return nullptr;
	auto &r = *vkshim;
	VkShimPage *page = nullptr;
	for (auto &p : r.pages) {
		if (p.capacity != page_size || (p.value != VkShimPendingValue() && p.value > r.completed))
			continue;
		auto first = p.value <= r.completed ? 0 : (p.used + align - 1) / align * align;
		if (bytes <= p.capacity - min(first, p.capacity)) {
			p.used = first;
			page = &p;
			break;
		}
	}
	if (!page) {
		VkShimPage fresh;
		bool coherent;
		fresh.capacity = max(bytes, page_size);
		void *data = nullptr;
		if (!VkShimHostBuffer(fresh.capacity, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
				VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
				VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				0, &fresh.buffer, &fresh.memory, &data, &coherent))
			return nullptr;
		fresh.data = static_cast<BYTE*>(data);
		r.pages.push_back(fresh);
		page = &r.pages.back();
	}
	page->value = VkShimPendingValue();
	*buffer = page->buffer;
	*offset = page->used;
	page->used += bytes;
	return page->data + *offset;
}

static bool bind_memory(VkShimResourceState *s)
{
	auto &r = *vkshim;
	VkMemoryRequirements req;
	if (s->image)
		r.api.GetImageMemoryRequirements(r.device, s->image, &req);
	else
		r.api.GetBufferMemoryRequirements(r.device, s->buffer, &req);
	uint32_t type = VkShimMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
	if (type == UINT_MAX)
		return false;
	s->size = req.size;
	const bool dedicated = req.size >= (32u << 20);
	if (!dedicated) {
		for (auto &b : r.blocks) {
			if (b.type == type && b.image == !!s->image && !b.dedicated && b.space.take(req.size, req.alignment, &s->offset)) {
				s->block = &b;
				break;
			}
		}
	}
	if (!s->block) {
		VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		ai.allocationSize = dedicated ? req.size : (64u << 20);
		ai.memoryTypeIndex = type;
		VkDeviceMemory memory{};
		if (r.api.AllocateMemory(r.device, &ai, nullptr, &memory) != VK_SUCCESS)
			return false;
		r.blocks.emplace_back();
		s->block = &r.blocks.back();
		s->block->memory = memory;
		s->block->type = type;
		s->block->image = !!s->image;
		s->block->dedicated = dedicated;
		s->block->space.init(ai.allocationSize);
		s->block->space.take(req.size, req.alignment, &s->offset);
	}
	return (s->image ? r.api.BindImageMemory(r.device, s->image, s->block->memory, s->offset)
		: r.api.BindBufferMemory(r.device, s->buffer, s->block->memory, s->offset)) == VK_SUCCESS;
}

void VkShimResourceState::destroy()
{
	auto &r = *owner;
	if (mapped)
		r.api.UnmapMemory(r.device, host_memory);
	if (!present_only)
		r.api.DestroyImage(r.device, image, nullptr);
	r.api.DestroyBuffer(r.device, buffer, nullptr);
	if (host_memory)
		r.api.FreeMemory(r.device, host_memory, nullptr);
	if (block) {
		block->space.give_back(offset, size);
		if (!block->space.taken)
			block->empty_since = GetTickCount64();
	}
}

VkFormat VkShimFormat(DXGI_FORMAT format, bool depth)
{
	if (depth) {
		if (format == DXGI_FORMAT_R32_TYPELESS) return VK_FORMAT_D32_SFLOAT;
		if (format == DXGI_FORMAT_R16_TYPELESS) return VK_FORMAT_D16_UNORM;
	}
	switch (format) {
	case DXGI_FORMAT_A8_UNORM: return VK_FORMAT_R8_UNORM;
	case DXGI_FORMAT_B4G4R4A4_UNORM: return VK_FORMAT_B4G4R4A4_UNORM_PACK16;
	case DXGI_FORMAT_B5G5R5A1_UNORM: return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
	case DXGI_FORMAT_B5G6R5_UNORM: return VK_FORMAT_R5G6B5_UNORM_PACK16;
	case DXGI_FORMAT_B8G8R8A8_TYPELESS: return VK_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
	case DXGI_FORMAT_B8G8R8X8_TYPELESS: return VK_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_B8G8R8X8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
	case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
	case DXGI_FORMAT_BC1_TYPELESS: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
	case DXGI_FORMAT_BC1_UNORM: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
	case DXGI_FORMAT_BC1_UNORM_SRGB: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
	case DXGI_FORMAT_BC2_TYPELESS: return VK_FORMAT_BC2_UNORM_BLOCK;
	case DXGI_FORMAT_BC2_UNORM: return VK_FORMAT_BC2_UNORM_BLOCK;
	case DXGI_FORMAT_BC2_UNORM_SRGB: return VK_FORMAT_BC2_SRGB_BLOCK;
	case DXGI_FORMAT_BC3_TYPELESS: return VK_FORMAT_BC3_UNORM_BLOCK;
	case DXGI_FORMAT_BC3_UNORM: return VK_FORMAT_BC3_UNORM_BLOCK;
	case DXGI_FORMAT_BC3_UNORM_SRGB: return VK_FORMAT_BC3_SRGB_BLOCK;
	case DXGI_FORMAT_BC4_SNORM: return VK_FORMAT_BC4_SNORM_BLOCK;
	case DXGI_FORMAT_BC4_TYPELESS: return VK_FORMAT_BC4_UNORM_BLOCK;
	case DXGI_FORMAT_BC4_UNORM: return VK_FORMAT_BC4_UNORM_BLOCK;
	case DXGI_FORMAT_BC5_SNORM: return VK_FORMAT_BC5_SNORM_BLOCK;
	case DXGI_FORMAT_BC5_TYPELESS: return VK_FORMAT_BC5_UNORM_BLOCK;
	case DXGI_FORMAT_BC5_UNORM: return VK_FORMAT_BC5_UNORM_BLOCK;
	case DXGI_FORMAT_BC6H_SF16: return VK_FORMAT_BC6H_SFLOAT_BLOCK;
	case DXGI_FORMAT_BC6H_TYPELESS: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
	case DXGI_FORMAT_BC6H_UF16: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
	case DXGI_FORMAT_BC7_TYPELESS: return VK_FORMAT_BC7_UNORM_BLOCK;
	case DXGI_FORMAT_BC7_UNORM: return VK_FORMAT_BC7_UNORM_BLOCK;
	case DXGI_FORMAT_BC7_UNORM_SRGB: return VK_FORMAT_BC7_SRGB_BLOCK;
	case DXGI_FORMAT_D16_UNORM: return VK_FORMAT_D16_UNORM;
	case DXGI_FORMAT_D24_UNORM_S8_UINT: return VK_FORMAT_D24_UNORM_S8_UINT;
	case DXGI_FORMAT_D32_FLOAT: return VK_FORMAT_D32_SFLOAT;
	case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return VK_FORMAT_D32_SFLOAT_S8_UINT;
	case DXGI_FORMAT_R10G10B10A2_TYPELESS: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
	case DXGI_FORMAT_R10G10B10A2_UINT: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
	case DXGI_FORMAT_R10G10B10A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
	case DXGI_FORMAT_R11G11B10_FLOAT: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
	case DXGI_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
	case DXGI_FORMAT_R16G16B16A16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
	case DXGI_FORMAT_R16G16B16A16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
	case DXGI_FORMAT_R16G16B16A16_TYPELESS: return VK_FORMAT_R16G16B16A16_UNORM;
	case DXGI_FORMAT_R16G16B16A16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
	case DXGI_FORMAT_R16G16B16A16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
	case DXGI_FORMAT_R16G16_FLOAT: return VK_FORMAT_R16G16_SFLOAT;
	case DXGI_FORMAT_R16G16_SINT: return VK_FORMAT_R16G16_SINT;
	case DXGI_FORMAT_R16G16_SNORM: return VK_FORMAT_R16G16_SNORM;
	case DXGI_FORMAT_R16G16_TYPELESS: return VK_FORMAT_R16G16_UNORM;
	case DXGI_FORMAT_R16G16_UINT: return VK_FORMAT_R16G16_UINT;
	case DXGI_FORMAT_R16G16_UNORM: return VK_FORMAT_R16G16_UNORM;
	case DXGI_FORMAT_R16_FLOAT: return VK_FORMAT_R16_SFLOAT;
	case DXGI_FORMAT_R16_SINT: return VK_FORMAT_R16_SINT;
	case DXGI_FORMAT_R16_SNORM: return VK_FORMAT_R16_SNORM;
	case DXGI_FORMAT_R16_TYPELESS: return VK_FORMAT_R16_UNORM;
	case DXGI_FORMAT_R16_UINT: return VK_FORMAT_R16_UINT;
	case DXGI_FORMAT_R16_UNORM: return VK_FORMAT_R16_UNORM;
	case DXGI_FORMAT_R24G8_TYPELESS: return VK_FORMAT_D24_UNORM_S8_UINT;
	case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return VK_FORMAT_D24_UNORM_S8_UINT;
	case DXGI_FORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
	case DXGI_FORMAT_R32G32B32A32_SINT: return VK_FORMAT_R32G32B32A32_SINT;
	case DXGI_FORMAT_R32G32B32A32_TYPELESS: return VK_FORMAT_R32G32B32A32_SFLOAT;
	case DXGI_FORMAT_R32G32B32A32_UINT: return VK_FORMAT_R32G32B32A32_UINT;
	case DXGI_FORMAT_R32G32B32_FLOAT: return VK_FORMAT_R32G32B32_SFLOAT;
	case DXGI_FORMAT_R32G32B32_SINT: return VK_FORMAT_R32G32B32_SINT;
	case DXGI_FORMAT_R32G32B32_TYPELESS: return VK_FORMAT_R32G32B32_SFLOAT;
	case DXGI_FORMAT_R32G32B32_UINT: return VK_FORMAT_R32G32B32_UINT;
	case DXGI_FORMAT_R32G32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
	case DXGI_FORMAT_R32G32_SINT: return VK_FORMAT_R32G32_SINT;
	case DXGI_FORMAT_R32G32_TYPELESS: return VK_FORMAT_R32G32_SFLOAT;
	case DXGI_FORMAT_R32G32_UINT: return VK_FORMAT_R32G32_UINT;
	case DXGI_FORMAT_R32G8X24_TYPELESS: return VK_FORMAT_D32_SFLOAT_S8_UINT;
	case DXGI_FORMAT_R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
	case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return VK_FORMAT_D32_SFLOAT_S8_UINT;
	case DXGI_FORMAT_R32_SINT: return VK_FORMAT_R32_SINT;
	case DXGI_FORMAT_R32_TYPELESS: return VK_FORMAT_R32_SFLOAT;
	case DXGI_FORMAT_R32_UINT: return VK_FORMAT_R32_UINT;
	case DXGI_FORMAT_R8G8B8A8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
	case DXGI_FORMAT_R8G8B8A8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
	case DXGI_FORMAT_R8G8B8A8_TYPELESS: return VK_FORMAT_R8G8B8A8_UNORM;
	case DXGI_FORMAT_R8G8B8A8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
	case DXGI_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
	case DXGI_FORMAT_R8G8_SINT: return VK_FORMAT_R8G8_SINT;
	case DXGI_FORMAT_R8G8_SNORM: return VK_FORMAT_R8G8_SNORM;
	case DXGI_FORMAT_R8G8_TYPELESS: return VK_FORMAT_R8G8_UNORM;
	case DXGI_FORMAT_R8G8_UINT: return VK_FORMAT_R8G8_UINT;
	case DXGI_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_UNORM;
	case DXGI_FORMAT_R8_SINT: return VK_FORMAT_R8_SINT;
	case DXGI_FORMAT_R8_SNORM: return VK_FORMAT_R8_SNORM;
	case DXGI_FORMAT_R8_TYPELESS: return VK_FORMAT_R8_UNORM;
	case DXGI_FORMAT_R8_UINT: return VK_FORMAT_R8_UINT;
	case DXGI_FORMAT_R8_UNORM: return VK_FORMAT_R8_UNORM;
	case DXGI_FORMAT_R9G9B9E5_SHAREDEXP: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
	case DXGI_FORMAT_X24_TYPELESS_G8_UINT: return VK_FORMAT_D24_UNORM_S8_UINT;
	case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT: return VK_FORMAT_D32_SFLOAT_S8_UINT;
	default: return VK_FORMAT_UNDEFINED;
	}
}

UINT VkShimTexelBytes(DXGI_FORMAT format)
{
	if ((format >= DXGI_FORMAT_BC1_TYPELESS && format <= DXGI_FORMAT_BC1_UNORM_SRGB) ||
			(format >= DXGI_FORMAT_BC4_TYPELESS && format <= DXGI_FORMAT_BC4_SNORM))
		return 8;
	if ((format >= DXGI_FORMAT_BC2_TYPELESS && format <= DXGI_FORMAT_BC5_SNORM) ||
			(format >= DXGI_FORMAT_BC6H_TYPELESS && format <= DXGI_FORMAT_BC7_UNORM_SRGB))
		return 16;
	return dxgi_format_size(format);
}

static VkImageAspectFlags aspects(VkFormat format)
{
	switch (format) {
	case VK_FORMAT_D32_SFLOAT_S8_UINT:
	case VK_FORMAT_D24_UNORM_S8_UINT:
		return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	case VK_FORMAT_D32_SFLOAT:
	case VK_FORMAT_D16_UNORM:
		return VK_IMAGE_ASPECT_DEPTH_BIT;
	default:
		return VK_IMAGE_ASPECT_COLOR_BIT;
	}
}

HRESULT VkShimCreateResource(ShimResource *r, const D3D12_RESOURCE_DESC &desc, UINT misc, bool prefer_mapped)
{
	auto &d = *vkshim;
	std::unique_ptr<VkShimResourceState, decltype(&VkShimRetire)> state(new VkShimResourceState(), VkShimRetire);
	auto *s = state.get();
	auto resolved = desc;
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
		VkBufferCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		ci.size = desc.Width;
		ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
			VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
			VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
		if (prefer_mapped)
			VkShimHostBuffer(ci.size, ci.usage, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &s->buffer, &s->host_memory, &s->mapped, &s->coherent);
		if (!s->mapped) {
			sharing(ci);
			if (d.api.CreateBuffer(d.device, &ci, nullptr, &s->buffer) != VK_SUCCESS)
				return E_FAIL;
		}
	} else {
		VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
		ci.imageType = (VkImageType)(desc.Dimension - D3D12_RESOURCE_DIMENSION_TEXTURE1D);
		ci.format = VkShimFormat(desc.Format, !!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL));
		if (ci.format == VK_FORMAT_UNDEFINED || !desc.Width || !desc.Height || !desc.DepthOrArraySize)
			return E_INVALIDARG;
		ci.extent = {(uint32_t)desc.Width, desc.Height, ci.imageType == VK_IMAGE_TYPE_3D ? desc.DepthOrArraySize : 1u};
		ci.mipLevels = desc.MipLevels;
		if (!ci.mipLevels) {
			for (uint32_t n = max(ci.extent.width, max(ci.extent.height, ci.extent.depth)); n; n >>= 1)
				++ci.mipLevels;
			resolved.MipLevels = (UINT16)ci.mipLevels;
		}
		ci.arrayLayers = ShimTextureArraySize(desc);
		ci.samples = (VkSampleCountFlagBits)desc.SampleDesc.Count;
		ci.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
		if (ci.imageType == VK_IMAGE_TYPE_3D && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && d.features.api_version >= VK_API_VERSION_1_1)
			ci.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
		if (misc & D3D11_RESOURCE_MISC_TEXTURECUBE)
			ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
		ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
		if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
		if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
		if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ci.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
		sharing(ci);
		if (d.api.CreateImage(d.device, &ci, nullptr, &s->image) != VK_SUCCESS)
			return E_FAIL;
		s->format = ci.format;
		s->aspects = aspects(ci.format);
		s->range = {s->aspects, 0, ci.mipLevels, 0, ci.arrayLayers};
		s->rest = desc.Flags ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		r->plane_count = (s->aspects & VK_IMAGE_ASPECT_STENCIL_BIT) ? 2 : 1;
	}
	if (!s->mapped && !bind_memory(s))
		return E_OUTOFMEMORY;
	if (s->image && !VkShimEnqueue({{s, true, s->rest}}, std::monostate{}))
		return E_FAIL;
	r->vk = state.release();
	r->desc = resolved;
	return S_OK;
}

bool VkShimReadbackBuffer(ShimResource *r)
{
	if (r->vk)
		return r->vk->owner == vkshim && r->vk->mapped;
	auto *s = new VkShimResourceState();
	if (!VkShimHostBuffer(r->shadow.size(), VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
			VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &s->buffer, &s->host_memory, &s->mapped, &s->coherent)) {
		VkShimRetire(s);
		return false;
	}
	r->vk = s;
	return true;
}

void VkShimFootprint(ShimResource *r, UINT index, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *layout,
		UINT *rows, UINT64 *row_bytes, UINT64 *bytes)
{
	auto &d = r->desc;
	UINT mip = index % d.MipLevels;
	UINT width = max(1u, (UINT)d.Width >> mip), height = max(1u, d.Height >> mip);
	UINT depth = d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? max(1u, (UINT)d.DepthOrArraySize >> mip) : 1;
	bool bc = r->vk->format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && r->vk->format <= VK_FORMAT_BC7_SRGB_BLOCK;
	UINT block = bc ? 4 : 1;
	UINT pitch = ((width + block - 1) / block) * VkShimTexelBytes(d.Format);
	UINT lines = (height + block - 1) / block;
	if (layout) {
		layout->Offset = 0;
		layout->Footprint = {d.Format, width, height, depth, pitch};
	}
	if (rows) *rows = lines;
	if (row_bytes) *row_bytes = pitch;
	if (bytes) *bytes = (UINT64)pitch * lines * depth;
}

HRESULT VkShimFormatSupport(DXGI_FORMAT format, UINT *support)
{
	VkFormat f = VkShimFormat(format);
	if (support) *support = 0;
	if (f == VK_FORMAT_UNDEFINED)
		return E_INVALIDARG;
	VkFormatProperties p;
	vkshim->api.GetPhysicalDeviceFormatProperties(vkshim->physical, f, &p);
	UINT flags = 0;
	if (p.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT) flags |= D3D11_FORMAT_SUPPORT_BUFFER;
	if (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) flags |= D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER;
	if (p.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)
		flags |= D3D11_FORMAT_SUPPORT_SHADER_SAMPLE | D3D11_FORMAT_SUPPORT_SHADER_LOAD | D3D11_FORMAT_SUPPORT_TEXTURE1D |
			D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_TEXTURE3D | D3D11_FORMAT_SUPPORT_TEXTURECUBE | D3D11_FORMAT_SUPPORT_MIP;
	if (p.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) {
		flags |= D3D11_FORMAT_SUPPORT_RENDER_TARGET;
		VkImageFormatProperties image;
		if (vkshim->api.GetPhysicalDeviceImageFormatProperties(vkshim->physical, f, VK_IMAGE_TYPE_2D,
				VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
				0, &image) == VK_SUCCESS && (image.sampleCounts & ~VK_SAMPLE_COUNT_1_BIT))
			flags |= D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE;
	}
	if (p.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) flags |= D3D11_FORMAT_SUPPORT_DEPTH_STENCIL;
	if (p.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) flags |= D3D11_FORMAT_SUPPORT_BLENDABLE;
	if (p.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) flags |= D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
	if (support) *support = flags;
	return S_OK;
}

// The game and the shim retire commands on separate timelines. A draw
// using the original allocation keeps it until both are finished.
void VkShimReleaseResource(VkShimResourceState *state)
{
	if (state && !--state->owners)
		VkShimRetire(state);
}

void VkShimDestroyResource(ShimResource *r) { VkShimReleaseResource(r->vk); }

static bool shareable(VkDevice device, ShimResource *r)
{
	return r->read_only_file && !r->cpu_only && !r->foreign && !r->write_pending && !r->upload_pending
		&& vkshim && vkshim->device == device && VkShimAccessible(r, false);
}

VkShimResourceState *VkShimAcquireFileBuffer(VkDevice device, ShimResource *r, VkBuffer *buffer)
{
	if (!shareable(device, r) || !r->vk->buffer || r->vk->mapped)
		return nullptr;
	*buffer = r->vk->buffer;
	++r->vk->owners;
	return r->vk;
}

VkShimResourceState *VkShimAcquireFileImage(VkDevice device, ShimResource *r, VkFormat format, VkImageView *view)
{
	if (!shareable(device, r) || !r->vk->image || r->vk->format != format
			|| r->vk->rest != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL || r->vk->aspects != VK_IMAGE_ASPECT_COLOR_BIT)
		return nullptr;
	VkImageViewCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	info.image = r->vk->image;
	info.format = format;
	info.viewType = VK_IMAGE_VIEW_TYPE_2D;
	info.subresourceRange = r->vk->range;
	VkImageView created;
	if (vkshim->api.CreateImageView(device, &info, nullptr, &created) != VK_SUCCESS)
		return nullptr;
	*view = created;
	++r->vk->owners;
	return r->vk;
}
void VkShimDestroyView(ShimView *v)
{
	VkShimForgetFramebuffers(v->vk);
	VkShimRetire(v->vk);
	v->vk = nullptr;
}
void VkShimDestroySampler(ShimSamplerState *s) { VkShimRetire(s->vk); }
void VkShimDestroyShader(ShimShader *s)
{
	VkShimForgetGraphicsShader(s->vk);
	VkShimRetire(s->vk);
	s->vk = nullptr;
}

void VkShimViewState::destroy()
{
	owner->api.DestroyBufferView(owner->device, buffer, nullptr);
	owner->api.DestroyImageView(owner->device, image, nullptr);
}

void VkShimShaderState::destroy()
{
	owner->api.DestroyPipeline(owner->device, pipeline, nullptr);
	destroy_layout(*owner);
	owner->api.DestroyShaderModule(owner->device, module, nullptr);
}

void VkShimSampler::destroy()
{
	owner->api.DestroySampler(owner->device, sampler, nullptr);
}

HRESULT VkShimCreateView(ShimView *v)
{
	auto *resource = v->resource->vk;
	if (!resource || resource->owner != vkshim)
		return E_INVALIDARG;
	auto *s = v->vk = new VkShimViewState();
	s->present_only = resource->present_only;
	if (resource->present_only) {
		if (v->format != v->resource->desc.Format) {
			static bool reported;
			Dx12ShimNotImplemented("Reinterpreting a Vulkan swapchain image format", &reported);
			return E_INVALIDARG;
		}
		const auto required = v->kind == ShimView::SRV ? VK_IMAGE_USAGE_SAMPLED_BIT :
			v->kind == ShimView::RTV ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_STORAGE_BIT;
		if (!resource->image || !(resource->swapchain_usage & required))
			return E_INVALIDARG;
	}
	auto &d = *vkshim;
	if (resource->buffer) {
		UINT stride = 0, count = 0;
		UINT64 first = 0;
		bool raw = false;
		switch (v->kind) {
		case ShimView::SRV:
			first = v->desc12.srv.Buffer.FirstElement;
			count = v->desc12.srv.Buffer.NumElements;
			stride = v->desc12.srv.Buffer.StructureByteStride;
			raw = !!v->desc12.srv.Buffer.Flags;
			break;
		case ShimView::UAV:
			first = v->desc12.uav.Buffer.FirstElement;
			count = v->desc12.uav.Buffer.NumElements;
			stride = v->desc12.uav.Buffer.StructureByteStride;
			raw = !!v->desc12.uav.Buffer.Flags;
			break;
		case ShimView::RTV:
			first = v->desc12.rtv.Buffer.FirstElement;
			count = v->desc12.rtv.Buffer.NumElements;
			break;
		default: return E_INVALIDARG;
		}
		UINT element = raw ? 4 : stride ? stride : VkShimTexelBytes(v->format);
		if (!element || !count || first + count > v->resource->byte_width / element)
			return E_INVALIDARG;
		s->offset = first * element;
		s->bytes = (VkDeviceSize)count * element;
		if (raw || stride)
			return S_OK;
		VkBufferViewCreateInfo ci = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
		ci.buffer = resource->buffer;
		ci.offset = s->offset;
		ci.range = s->bytes;
		ci.format = VkShimFormat(v->format);
		if (ci.format == VK_FORMAT_UNDEFINED || ci.offset % d.props.limits.minTexelBufferOffsetAlignment)
			return E_INVALIDARG;
		return d.api.CreateBufferView(d.device, &ci, nullptr, &s->buffer) == VK_SUCCESS ? S_OK : E_FAIL;
	}
	VkImageViewCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	ci.image = resource->image;
	ci.format = resource->aspects & VK_IMAGE_ASPECT_DEPTH_BIT ? resource->format : VkShimFormat(v->format);
	ci.subresourceRange = {resource->aspects, v->range.mip, v->range.mips, v->range.slice, v->range.slices};
	if (v->kind == ShimView::SRV && (resource->aspects & VK_IMAGE_ASPECT_DEPTH_BIT))
		ci.subresourceRange.aspectMask = v->range.planes == 2 ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
	if (!ci.subresourceRange.levelCount || !ci.subresourceRange.layerCount || ci.format == VK_FORMAT_UNDEFINED)
		return E_INVALIDARG;
	s->range = ci.subresourceRange;
	UINT dim = v->kind == ShimView::SRV ? (UINT)v->desc12.srv.ViewDimension :
		v->kind == ShimView::UAV ? (UINT)v->desc12.uav.ViewDimension :
		v->kind == ShimView::RTV ? (UINT)v->desc12.rtv.ViewDimension : (UINT)v->desc12.dsv.ViewDimension + 1;
	switch (dim) {
	case D3D12_SRV_DIMENSION_TEXTURE1D: ci.viewType = VK_IMAGE_VIEW_TYPE_1D; break;
	case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: ci.viewType = VK_IMAGE_VIEW_TYPE_1D_ARRAY; break;
	case D3D12_SRV_DIMENSION_TEXTURE2D:
	case D3D12_SRV_DIMENSION_TEXTURE2DMS: ci.viewType = VK_IMAGE_VIEW_TYPE_2D; break;
	case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
	case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: ci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY; break;
	case D3D12_SRV_DIMENSION_TEXTURE3D: ci.viewType = VK_IMAGE_VIEW_TYPE_3D; break;
	case D3D12_SRV_DIMENSION_TEXTURECUBE: ci.viewType = VK_IMAGE_VIEW_TYPE_CUBE; break;
	case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
		if (!d.features.cube_array)
			return E_NOTIMPL;
		ci.viewType = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
		break;
	default: return E_INVALIDARG;
	}
	if (ci.viewType == VK_IMAGE_VIEW_TYPE_3D && v->kind == ShimView::RTV && d.features.api_version >= VK_API_VERSION_1_1) {
		const auto &slice = v->desc12.rtv.Texture3D;
		UINT depth = max(1u, UINT(v->resource->desc.DepthOrArraySize) >> slice.MipSlice);
		if (slice.FirstWSlice >= depth)
			return E_INVALIDARG;
		ci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
		ci.subresourceRange.baseArrayLayer = slice.FirstWSlice;
		ci.subresourceRange.layerCount = min(slice.WSize, depth - slice.FirstWSlice);
	}
	s->view_format = ci.format;
	s->layers = ci.subresourceRange.layerCount;
	return d.api.CreateImageView(d.device, &ci, nullptr, &s->image) == VK_SUCCESS ? S_OK : E_FAIL;
}

static VkSamplerAddressMode address(D3D11_TEXTURE_ADDRESS_MODE mode)
{
	switch (mode) {
	case D3D11_TEXTURE_ADDRESS_WRAP: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
	case D3D11_TEXTURE_ADDRESS_MIRROR: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
	case D3D11_TEXTURE_ADDRESS_BORDER: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
	case D3D11_TEXTURE_ADDRESS_MIRROR_ONCE: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
	default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	}
}

HRESULT VkShimCreateSampler(ShimSamplerState *sampler)
{
	const auto &d = sampler->mDesc;
	const auto &limits = vkshim->props.limits;
	VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
	if (!vkshim->features.mirror_clamp && (d.AddressU == D3D11_TEXTURE_ADDRESS_MIRROR_ONCE ||
			d.AddressV == D3D11_TEXTURE_ADDRESS_MIRROR_ONCE || d.AddressW == D3D11_TEXTURE_ADDRESS_MIRROR_ONCE))
		return E_NOTIMPL;
	ci.magFilter = D3D11_DECODE_MAG_FILTER(d.Filter) == D3D11_FILTER_TYPE_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	ci.minFilter = D3D11_DECODE_MIN_FILTER(d.Filter) == D3D11_FILTER_TYPE_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	ci.mipmapMode = D3D11_DECODE_MIP_FILTER(d.Filter) == D3D11_FILTER_TYPE_LINEAR ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
	ci.anisotropyEnable = D3D11_DECODE_IS_ANISOTROPIC_FILTER(d.Filter) && vkshim->features.anisotropy;
	ci.maxAnisotropy = max(1.f, min((float)d.MaxAnisotropy, limits.maxSamplerAnisotropy));
	ci.addressModeU = address(d.AddressU);
	ci.addressModeV = address(d.AddressV);
	ci.addressModeW = address(d.AddressW);
	ci.compareEnable = D3D11_DECODE_IS_COMPARISON_FILTER(d.Filter);
	ci.compareOp = (VkCompareOp)(d.ComparisonFunc ? d.ComparisonFunc - 1 : 0);
	ci.mipLodBias = max(-limits.maxSamplerLodBias, min(d.MipLODBias, limits.maxSamplerLodBias));
	ci.minLod = d.MinLOD;
	ci.maxLod = d.MaxLOD;
	float best = FLT_MAX;
	for (UINT i = 0; i < 3; ++i) {
		float distance = 0;
		for (UINT j = 0; j < 4; ++j) {
			float delta = d.BorderColor[j] - (i == 2 || (i == 1 && j == 3) ? 1.f : 0.f);
			distance += delta * delta;
		}
		if (distance < best) {
			best = distance;
			ci.borderColor = (VkBorderColor)(i * 2);
		}
	}
	auto *s = sampler->vk = new VkShimSampler();
	return vkshim->api.CreateSampler(vkshim->device, &ci, nullptr, &s->sampler) == VK_SUCCESS ? S_OK : E_FAIL;
}
