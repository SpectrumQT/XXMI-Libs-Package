#include "VkShimInternal.h"
#include "../VkPipelineCache.h"
#include "../../ShaderStats.h"
#include "../../dx12/ShimDevice.h"
#include "../../dx12/ShimPipeline.h"
#include "../VkDrawPath.h"
#include "../VkScope.h"
#include <algorithm>
#include <utility>

bool ShimSupportsShaderSpirv(const std::vector<uint32_t> &code)
{
	enum { OpTypeArray = 28, OpTypeRuntimeArray = 29, OpTypePointer = 32, OpVariable = 59, OpDecorateId = 332,
		HlslCounterBufferGOOGLE = 5634 };
	std::set<uint32_t> arrays, descriptor_arrays;
	for (size_t i = 5; i < code.size();) {
		const uint32_t *op = code.data() + i;
		uint32_t words = op[0] >> 16;
		if (!words || words > code.size() - i)
			return false;
		switch (op[0] & 0xffff) {
		case OpTypeArray:
		case OpTypeRuntimeArray:
			if (words >= 3)
				arrays.insert(op[1]);
			break;
		case OpTypePointer:
			if (words == 4 && (op[2] == 0 || op[2] == 2 || op[2] == 12) && arrays.count(op[3]))
				descriptor_arrays.insert(op[1]);
			break;
		case OpVariable:
			if (words >= 4 && descriptor_arrays.count(op[1])) {
				static bool reported;
				Dx12ShimNotImplemented("Shader descriptor arrays", &reported);
				return false;
			}
			break;
		case OpDecorateId:
			if (words == 4 && op[2] == HlslCounterBufferGOOGLE) {
				static bool reported;
				Dx12ShimNotImplemented("Shader UAV counters", &reported);
				return false;
			}
			break;
		}
		i += words;
	}
	return true;
}

static VkDescriptorType descriptor_type(const VkShimResource &r)
{
	switch (r.cls) {
	case VK_SHIM_CB:
		if (r.kind == SPIRV_UBO)
			return VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
		break;
	case VK_SHIM_SAMPLER:
		if (r.kind == SPIRV_SAMPLER)
			return VK_DESCRIPTOR_TYPE_SAMPLER;
		break;
	case VK_SHIM_SRV:
		if (r.kind == SPIRV_TEXTURE)
			return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
		if (r.kind == SPIRV_TEXEL_BUFFER)
			return VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
		if (r.kind == SPIRV_SSBO && r.read_only)
			return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		break;
	case VK_SHIM_UAV:
		if (r.kind == SPIRV_STORAGE_IMAGE)
			return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		if (r.kind == SPIRV_STORAGE_TEXEL_BUFFER)
			return VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
		if (r.kind == SPIRV_SSBO)
			return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		break;
	}
	return VK_DESCRIPTOR_TYPE_MAX_ENUM;
}

VkShaderStageFlagBits VkShimStage(Dx12ShaderStage stage)
{
	switch (stage) {
	case DX12_STAGE_VS: return VK_SHADER_STAGE_VERTEX_BIT;
	case DX12_STAGE_GS: return VK_SHADER_STAGE_GEOMETRY_BIT;
	case DX12_STAGE_PS: return VK_SHADER_STAGE_FRAGMENT_BIT;
	default: return VK_SHADER_STAGE_COMPUTE_BIT;
	}
}

bool VkShimPipelineLayout::create()
{
	auto &r = *vkshim;
	std::vector<VkDescriptorSetLayoutBinding> entries;
	descriptors.resize(bindings.size());
	writes.reserve(bindings.size());
	for (const auto &b : bindings) {
		entries.push_back({b.binding, b.type, 1, (VkShaderStageFlags)VkShimStage(b.stage), nullptr});
		++counts[b.type];
		VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
		w.dstBinding = b.binding;
		w.descriptorCount = 1;
		w.descriptorType = b.type;
		writes.push_back(w);
	}
	VkDescriptorSetLayoutCreateInfo set = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
	set.bindingCount = (uint32_t)entries.size();
	set.pBindings = entries.data();
	VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	pl.setLayoutCount = 1;
	pl.pSetLayouts = &set_layout;
	return r.api.CreateDescriptorSetLayout(r.device, &set, nullptr, &set_layout) == VK_SUCCESS &&
		r.api.CreatePipelineLayout(r.device, &pl, nullptr, &layout) == VK_SUCCESS;
}

void VkShimPipelineLayout::destroy_layout(VkShimRuntime &r)
{
	r.api.DestroyPipelineLayout(r.device, layout, nullptr);
	r.api.DestroyDescriptorSetLayout(r.device, set_layout, nullptr);
}

bool VkShimAttachShader(ShimShader *shader, const std::vector<uint32_t> &code, const VkShimShaderInfo &info)
{
	if (!vkshim || !shader || shader->stage != info.stage)
		return false;
	auto &r = *vkshim;
	if (r.features.api_version < VK_API_VERSION_1_1) {
		static bool reported;
		Dx12ShimNotImplemented("Shader attachment on Vulkan 1.0", &reported);
		return false;
	}
	if (shader->stage == DX12_STAGE_GS && !r.features.geometry) {
		static bool reported;
		Dx12ShimNotImplemented("Geometry shader without geometryShader", &reported);
		return false;
	}
	if ((info.read_without_format && !r.features.storage_read) || (info.write_without_format && !r.features.storage_write)) {
		static bool reported;
		Dx12ShimNotImplemented("Shader requiring unsupported formatless storage image access", &reported);
		return false;
	}
	if (!r.features.draw_parameters && shader->stage != DX12_STAGE_CS) {
		for (size_t i = 5; i < code.size(); i += code[i] >> 16) {
			if (code[i] == (2u << 16 | 17u) && code[i + 1] == 4427) { // OpCapability DrawParameters
				static bool reported;
				Dx12ShimNotImplemented("Shader requiring shaderDrawParameters", &reported);
				return false;
			}
		}
	}
	std::vector<VkShimDescriptorBinding> bindings;
	std::set<uint32_t> seen;
	for (const auto &resource : info.resources) {
		VkDescriptorType type = descriptor_type(resource);
		if (type == VK_DESCRIPTOR_TYPE_MAX_ENUM || !seen.insert(resource.binding).second) {
			static bool reported;
			Dx12ShimNotImplemented("Unsupported or aliased shader resource", &reported);
			return false;
		}
		bindings.push_back({shader->stage, type, resource.binding, resource.reg, resource.cls});
	}
	auto *s = new VkShimShaderState();
	s->id = shader->id;
	s->bindings = std::move(bindings);
	VkShaderModuleCreateInfo module = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	module.codeSize = code.size() * sizeof(uint32_t);
	module.pCode = code.data();
	bool ready = r.api.CreateShaderModule(r.device, &module, nullptr, &s->module) == VK_SUCCESS;
	if (ready && shader->stage == DX12_STAGE_CS) {
		// Vulkan consumes dynamic offsets in binding order, independent of reflection order.
		std::sort(s->bindings.begin(), s->bindings.end(), [](const auto &a, const auto &b) { return a.binding < b.binding; });
		uint32_t remaining = min(SHIM_CBV_SLOTS, r.props.limits.maxDescriptorSetUniformBuffersDynamic);
		for (auto &b : s->bindings) {
			if (b.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && remaining) {
				b.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
				--remaining;
			}
		}
		VkComputePipelineCreateInfo pipeline = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
		pipeline.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
		pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
		pipeline.stage.pName = "main";
		pipeline.stage.module = s->module;
		ready = s->create();
		if (ready) {
			pipeline.layout = s->layout;
			ShaderStats::Timer timer(ShaderStats::driver);
			ready = vk_mod_pipeline_cache.create(r.api.CreateComputePipelines, r.device, pipeline, &s->pipeline) == VK_SUCCESS;
		}
	} else if (ready) {
		s->info = info;
		s->code = code;
	}
	if (!ready) {
		VkShimRetire(s);
		return false;
	}
	VkShimDestroyShader(shader);
	shader->vk = s;
	return true;
}

static VkSampler default_sampler()
{
	auto &r = *vkshim;
	if (!r.default_sampler) {
		VkSamplerCreateInfo ci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
		ci.magFilter = ci.minFilter = VK_FILTER_LINEAR;
		ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
		ci.addressModeU = ci.addressModeV = ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		ci.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
		ci.maxLod = VK_LOD_CLAMP_NONE;
		if (r.api.CreateSampler(r.device, &ci, nullptr, &r.default_sampler) != VK_SUCCESS)
			return VK_NULL_HANDLE;
	}
	return r.default_sampler;
}

static VkDescriptorSet allocate_set(const VkShimPipelineLayout &s)
{
	auto &r = *vkshim;
	const VkDescriptorPoolSize sizes[] = {
		{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1024}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1024},
		{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024},
		{VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1024}, {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1024},
		{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1024}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1024}
	};
	for (size_t i = 0; i <= r.descriptor_pools.size(); ++i) {
		bool fresh = i == r.descriptor_pools.size();
		if (fresh) {
			VkDescriptorPoolCreateInfo ci = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
			ci.maxSets = 64;
			ci.poolSizeCount = _countof(sizes);
			ci.pPoolSizes = sizes;
			VkShimDescriptorPool pool{};
			if (r.api.CreateDescriptorPool(r.device, &ci, nullptr, &pool.pool) != VK_SUCCESS)
				break;
			r.descriptor_pools.push_back(pool);
		}
		auto &p = r.descriptor_pools[i];
		if (p.sets && p.value <= r.completed) {
			if (r.api.ResetDescriptorPool(r.device, p.pool, 0) != VK_SUCCESS)
				break;
			p.sets = 0;
			memset(p.used, 0, sizeof(p.used));
		}
		if (p.sets >= 64)
			continue;
		bool fits = true;
		for (auto &size : sizes)
			fits &= p.used[size.type] + s.counts[size.type] <= size.descriptorCount;
		if (!fits)
			continue;
		VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
		ai.descriptorPool = p.pool;
		ai.descriptorSetCount = 1;
		ai.pSetLayouts = &s.set_layout;
		VkDescriptorSet set{};
		VkResult result = r.api.AllocateDescriptorSets(r.device, &ai, &set);
		if (result == VK_SUCCESS) {
			p.value = VkShimPendingValue();
			++p.sets;
			for (auto &size : sizes)
				p.used[size.type] += s.counts[size.type];
			return set;
		}
		if (fresh || (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL))
			break;
		p.sets = 64;
	}
	VkLogInfo("*** Could not allocate a native shader descriptor set\n");
	return VK_NULL_HANDLE;
}

static ShimResource *bound_constant(const ShimState &state, const VkShimDescriptorBinding &binding)
{
	if (binding.reg >= SHIM_CBV_SLOTS)
		return nullptr;
	auto *buffer = state.stages[binding.stage].cbs[binding.reg];
	if (!buffer && binding.stage == DX12_STAGE_CS && VkInDrawScope())
		buffer = VkScopeConstantBuffer(binding.stage, binding.reg);
	return ShimResourceOf(buffer);
}

static VkShimResourceState *constant_buffer(const ShimState &state, const VkShimDescriptorBinding &binding,
		VkShimPipelineLayout::Descriptor &d)
{
	auto &info = d.buffer;
	const auto &cs = state.stages[binding.stage];
	UINT slot = binding.reg;
	auto *res = bound_constant(state, binding);
	if (!res || !ShimPrepareAccess(res, false, false))
		return nullptr;
	VkDeviceSize offset = (VkDeviceSize)cs.cb_first[slot] * 16;
	if (offset >= res->byte_width)
		return nullptr;
	VkDeviceSize bytes = res->byte_width - offset;
	if (cs.cb_count[slot])
		bytes = min(bytes, ShimAlign((VkDeviceSize)cs.cb_count[slot] * 16, 256));
	bytes = min(bytes, (VkDeviceSize)D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16);
	const auto alignment = vkshim->props.limits.minUniformBufferOffsetAlignment;
	VkBuffer game_buffer;
	VkDeviceSize game_offset, game_bytes;
	const UINT64 serial = VkModsGameBuffer(res, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &game_buffer, &game_offset, &game_bytes);
	if (serial && offset < game_bytes && (game_offset + offset) % alignment == 0) {
		info = {game_buffer, game_offset + offset, min(bytes, game_bytes - offset)};
		d.game_serial = serial;
		return nullptr;
	}
	if (res->cpu_only) {
		ShimReadShadow(res, offset, bytes);
		if (res->readback_pending || offset + bytes > res->shadow.size())
			return nullptr;
		VkDescriptorBufferInfo upload{};
		BYTE *dst = VkShimUpload(bytes, alignment, &upload.buffer, &upload.offset);
		if (dst) {
			memcpy(dst, res->shadow.data() + offset, (size_t)bytes);
			upload.range = bytes;
			info = upload;
		}
		return nullptr;
	}
	if (!res->vk || res->vk->owner != vkshim || !res->vk->buffer || offset % alignment || !ShimUploadShadow(res, offset, bytes))
		return nullptr;
	info = {res->vk->buffer, offset, bytes};
	return res->vk;
}

static VkShimResourceState *view_descriptor(ShimView *view, VkDescriptorType type, bool write,
		VkShimPipelineLayout::Descriptor &d, VkWriteDescriptorSet &w)
{
	auto *v = view ? view->vk : nullptr;
	if (v && v->owner != vkshim)
		v = nullptr;
	if (v && type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && !write && !v->image && v->bytes) {
		VkBuffer game_buffer;
		VkDeviceSize offset, bytes;
		const UINT64 serial = VkModsGameBuffer(view->resource, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &game_buffer, &offset, &bytes);
		if (serial && v->offset < bytes && (offset + v->offset) % vkshim->props.limits.minStorageBufferOffsetAlignment == 0) {
			w.pBufferInfo = &d.buffer;
			d.buffer = {game_buffer, offset + v->offset, min(v->bytes, bytes - v->offset)};
			d.game_serial = serial;
			return nullptr;
		}
	}
	// A buffer of the game shown to the engine gets its contents when a shader reads it
	if (v && !v->image && view->resource->upload_pending
			&& !ShimUploadShadow(view->resource, v->offset, v->bytes ? v->bytes : view->resource->desc.Width))
		v = nullptr;
	switch (type) {
	case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
	case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
		w.pImageInfo = &d.image;
		d.image.imageLayout = write ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		if (!v || !v->image || !VkShimAccessible(view->resource, write))
			return nullptr;
		d.image.imageView = v->image;
		d.image.imageLayout = write || view->resource->vk->rest == VK_IMAGE_LAYOUT_GENERAL ?
			VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		break;
	case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
		w.pBufferInfo = &d.buffer;
		// A typed view also has a VkBufferView. Structured shaders use its
		// byte range on the underlying buffer, without texel conversion.
		if (!v || v->image || !v->bytes)
			return nullptr;
		if (v->offset % vkshim->props.limits.minStorageBufferOffsetAlignment) {
			static bool reported;
			Dx12ShimNotImplemented("Unaligned compute storage buffer view offset", &reported);
			return nullptr;
		}
		if (!VkShimAccessible(view->resource, write))
			return nullptr;
		d.buffer = {view->resource->vk->buffer, v->offset, v->bytes};
		break;
	default:
		w.pTexelBufferView = &d.texel;
		if (!v || !v->buffer || !VkShimAccessible(view->resource, write))
			return nullptr;
		d.texel = v->buffer;
	}
	return view->resource->vk;
}

VkDescriptorSet VkShimPrepareDescriptors(const ShimState &state, VkShimPipelineLayout &layout,
		std::vector<VkShimUse> &accesses, std::span<uint32_t> offsets)
{
	// A readback wait can submit the current batch. Resolve it before reserving its descriptors or uploads.
	for (const auto &b : layout.bindings) {
		if (b.cls == VK_SHIM_CB) {
			auto *res = bound_constant(state, b);
			if (res && res->cpu_only && res->readback_pending)
				VkShimFetchReadback(res, res->byte_width, true);
		}
	}
	size_t dynamic = 0;
	accesses.reserve(accesses.size() + layout.bindings.size());
	for (size_t i = 0; i < layout.bindings.size(); ++i) {
		auto &b = layout.bindings[i];
		auto &d = layout.descriptors[i];
		d = {};
		const auto &stage = state.stages[b.stage];
		auto &w = layout.writes[i];
		VkShimResourceState *res = nullptr;
		bool write = b.cls == VK_SHIM_UAV;
		if (b.cls == VK_SHIM_CB) {
			w.pBufferInfo = &d.buffer;
			res = constant_buffer(state, b, d);
			if (b.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
				// Keep large offsets in the 64-bit descriptor. Null descriptors use zero.
				auto &offset = d.buffer.offset;
				offsets[dynamic++] = offset <= UINT32_MAX ? (uint32_t)std::exchange(offset, 0) : 0;
			}
		} else if (b.cls == VK_SHIM_SAMPLER) {
			auto *sampler = static_cast<ShimSamplerState*>(stage.samplers[b.reg]);
			d.image.sampler = sampler && sampler->vk && sampler->vk->owner == vkshim ? sampler->vk->sampler : default_sampler();
			if (!d.image.sampler)
				return VK_NULL_HANDLE;
			w.pImageInfo = &d.image;
		} else {
			auto *view = write ? ShimViewOf((b.stage == DX12_STAGE_CS ? state.cs_uavs[b.reg] : state.om_uavs[b.reg])) : ShimViewOf(stage.srvs[b.reg]);
			res = view_descriptor(view, b.type, write, d, w);
			if (res && res->image) {
				for (const auto &a : accesses) {
					if (a.resource != res || a.layout == d.image.imageLayout)
						continue;
					if (b.type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || a.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
							a.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) {
						static bool reported;
						Dx12ShimNotImplemented("Simultaneous attachment and descriptor requiring incompatible whole-image layouts", &reported);
						return VK_NULL_HANDLE;
					}
					d.image.imageLayout = a.layout;
				}
			}
		}
		if (res || d.game_serial)
			accesses.push_back({res, write, d.image.imageLayout});
	}
	// The pool and all shim views stay live for this submission. Resolve
	// accesses even on a hit: writes and image transitions still take effect.
	if (layout.descriptor_value == VkShimPendingValue() && layout.descriptors == layout.previous)
		return layout.last_set;
	VkDescriptorSet set = allocate_set(layout);
	if (!set)
		return VK_NULL_HANDLE;
	for (auto &w : layout.writes)
		w.dstSet = set;
	layout.last_set = set;
	layout.descriptor_value = VkShimPendingValue();
	layout.previous = layout.descriptors;
	vkshim->api.UpdateDescriptorSets(vkshim->device, (uint32_t)layout.writes.size(), layout.writes.data(), 0, nullptr);
	return set;
}

bool VkShimDispatch(const ShimState &state, ShimShader *shader, UINT x, UINT y, UINT z)
{
	auto *s = shader ? shader->vk : nullptr;
	if (!vkshim || !s || s->owner != vkshim) {
		static bool reported;
		Dx12ShimNotImplemented("Dispatch of a compute shader with no SPIR-V", &reported);
		return false;
	}
	auto &r = *vkshim;
	if (!r.features.null_descriptor) {
		static bool reported;
		Dx12ShimNotImplemented("Dispatch without nullDescriptor", &reported);
		return false;
	}
	const auto &limit = r.props.limits.maxComputeWorkGroupCount;
	if (x > limit[0] || y > limit[1] || z > limit[2]) {
		static bool reported;
		Dx12ShimNotImplemented("Dispatch exceeding maxComputeWorkGroupCount", &reported);
		return false;
	}

	s->accesses.clear();
	VkShimCompute dispatch{s->pipeline, s->layout, VK_NULL_HANDLE, x, y, z, s->counts[VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC]};
	dispatch.set = VkShimPrepareDescriptors(state, *s, s->accesses, dispatch.offsets);
	if (!dispatch.set)
		return false;
	return VkShimEnqueue(s->accesses, dispatch);
}
