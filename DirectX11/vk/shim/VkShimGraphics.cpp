#include "VkShimInternal.h"
#include "../VkPipelineCache.h"
#include "../../ShaderStats.h"
#include "util.h"
#include "../../dx12/ShimPipeline.h"
#include <array>
#include <algorithm>

namespace {
constexpr UINT rt_count = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
using ShaderIds = std::array<UINT64, 3>;
using Shaders = std::array<VkShimShaderState*, 3>;

struct PassKey {
	std::array<VkFormat, rt_count> colors{};
	VkFormat depth{};
	VkImageLayout depth_layout{};
	UINT count{};
	VkSampleCountFlagBits samples{};
	auto operator<=>(const PassKey &) const = default;
};

struct FrameKey {
	VkRenderPass pass{};
	std::vector<VkImageView> views;
	UINT width{}, height{}, layers{};
	auto operator<=>(const FrameKey &) const = default;
};

struct PipelineKey {
	ShaderIds ids;
	UINT64 input_layout;
	std::array<UINT, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> strides;
	VkRenderPass pass;
	VkPrimitiveTopology topology;
	UINT viewport_count, sample_mask;
	VkBool32 coverage;
	bool dual_source;
	std::array<VkPipelineColorBlendAttachmentState, rt_count> blend;
	VkPipelineDepthStencilStateCreateInfo depth;
	VkPipelineRasterizationStateCreateInfo raster;

	bool operator<(const PipelineKey &other) const
	{
		return memcmp(this, &other, sizeof(*this)) < 0;
	}
};

struct GraphicsLayout final : VkShimObject, VkShimPipelineLayout {
	void destroy() override { destroy_layout(*owner); }
};

struct GraphicsPipeline final : VkShimObject {
	VkPipeline pipeline{};
	void destroy() override { owner->api.DestroyPipeline(owner->device, pipeline, nullptr); }
};

struct Framebuffer final : VkShimObject {
	VkFramebuffer framebuffer{};
	void destroy() override { owner->api.DestroyFramebuffer(owner->device, framebuffer, nullptr); }
};

struct Pass final : VkShimObject {
	VkRenderPass pass{};
	void destroy() override { owner->api.DestroyRenderPass(owner->device, pass, nullptr); }
};

struct VertexInput {
	std::vector<VkVertexInputBindingDescription> bindings;
	std::vector<VkVertexInputAttributeDescription> attributes;
	// For each binding, where in a vertex its attributes end
	std::vector<UINT> extents;
};

struct Targets {
	bool present_only{};
	PassKey pass;
	FrameKey frame;
	std::vector<VkShimUse> accesses;
};
}

struct VkShimGraphicsCache {
	std::map<PassKey, Pass*> passes;
	std::map<FrameKey, Framebuffer*> frames;
	std::map<ShaderIds, GraphicsLayout*> layouts;
	std::map<PipelineKey, GraphicsPipeline*> pipelines;
};

void VkShimForgetGraphicsShader(VkShimShaderState *shader)
{
	if (!shader || !shader->owner || !shader->owner->graphics)
		return;
	auto &cache = *shader->owner->graphics;
	auto uses = [&](const ShaderIds &ids) { return std::find(ids.begin(), ids.end(), shader->id) != ids.end(); };
	std::erase_if(cache.pipelines, [&](const auto &entry) {
		if (!uses(entry.first.ids))
			return false;
		VkShimRetire(entry.second);
		return true;
	});
	std::erase_if(cache.layouts, [&](const auto &entry) {
		if (!uses(entry.first))
			return false;
		VkShimRetire(entry.second);
		return true;
	});
}

void VkShimForgetInputLayout(UINT64 id)
{
	if (!vkshim || !vkshim->graphics)
		return;
	std::erase_if(vkshim->graphics->pipelines, [&](const auto &entry) {
		if (entry.first.input_layout != id)
			return false;
		VkShimRetire(entry.second);
		return true;
	});
}

void VkShimForgetFramebuffers(VkShimViewState *view)
{
	if (!view || !view->image || !view->owner || !view->owner->graphics)
		return;
	std::erase_if(view->owner->graphics->frames, [&](const auto &entry) {
		auto &views = entry.first.views;
		if (std::find(views.begin(), views.end(), view->image) == views.end())
			return false;
		VkShimRetire(entry.second);
		return true;
	});
}

void VkShimForgetGraphics(VkShimRuntime &r)
{
	auto *c = r.graphics;
	if (!c)
		return;
	for (auto &item : c->frames) VkShimRetire(item.second);
	for (auto &item : c->pipelines) VkShimRetire(item.second);
	for (auto &item : c->layouts) VkShimRetire(item.second);
	for (auto &item : c->passes) VkShimRetire(item.second);
	delete c;
	r.graphics = nullptr;
}

namespace {
VkImageLayout depth_layout(ShimView *v)
{
	UINT flags = v->read_only_planes;
	if (!flags)
		return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
	if (!(v->vk->range.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) || flags == (D3D11_DSV_READ_ONLY_DEPTH | D3D11_DSV_READ_ONLY_STENCIL))
		return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
	return flags & D3D11_DSV_READ_ONLY_DEPTH ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL :
		VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL;
}

bool attachment(Targets &t, ShimView *v, VkImageLayout layout)
{
	auto *s = v->vk;
	bool write = layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
	if (!s || !s->image || s->owner != vkshim || !VkShimAccessible(v->resource, write))
		return false;
	auto &d = v->resource->desc;
	UINT mip = v->range.mip;
	UINT width = max(1u, UINT(d.Width) >> mip), height = max(1u, d.Height >> mip);
	auto samples = (VkSampleCountFlagBits)d.SampleDesc.Count;
	if (!t.frame.views.empty() && (t.frame.width != width || t.frame.height != height ||
			t.frame.layers != s->layers || t.pass.samples != samples))
		return false;
	t.frame.width = width;
	t.frame.height = height;
	t.frame.layers = s->layers;
	t.pass.samples = samples;
	t.present_only |= s->present_only;
	t.frame.views.push_back(s->image);
	t.accesses.push_back({v->resource->vk, write, layout});
	return true;
}

bool draw_targets(const ShimState &state, Targets &t)
{
	for (UINT i = 0; i < rt_count; ++i) {
		auto *v = ShimViewOf(state.rtvs[i]);
		if (!v)
			continue;
		if (!attachment(t, v, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL))
			return false;
		t.pass.colors[i] = v->vk->view_format;
		t.pass.count = i + 1;
	}
	if (auto *v = ShimViewOf(state.dsv)) {
		if (!v->vk || !attachment(t, v, depth_layout(v)))
			return false;
		t.pass.depth = v->vk->view_format;
		t.pass.depth_layout = depth_layout(v);
	}
	if (t.frame.views.empty()) {
		// A pixel shader can write only UAVs. Its viewport still bounds rasterization.
		for (UINT i = 0; i < state.viewport_count; ++i) {
			auto &v = state.viewports[i];
			t.frame.width = max(t.frame.width, UINT(max(0.f, ceilf(v.TopLeftX + v.Width))));
			t.frame.height = max(t.frame.height, UINT(max(0.f, ceilf(v.TopLeftY + v.Height))));
		}
		t.frame.layers = 1;
		t.pass.samples = VK_SAMPLE_COUNT_1_BIT;
	}
	return t.frame.width && t.frame.height;
}

VkRenderPass render_pass(const PassKey &key)
{
	auto &r = *vkshim;
	auto &passes = r.graphics->passes;
	auto it = passes.find(key);
	if (it != passes.end())
		return it->second->pass;
	std::vector<VkAttachmentDescription> descriptions;
	auto describe = [&](VkFormat format, VkImageLayout layout) -> VkAttachmentReference {
		if (format == VK_FORMAT_UNDEFINED)
			return {VK_ATTACHMENT_UNUSED, layout};
		uint32_t index = (uint32_t)descriptions.size();
		descriptions.push_back({0, format, key.samples, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE,
			VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE, layout, layout});
		return {index, layout};
	};
	VkAttachmentReference colors[rt_count];
	for (UINT i = 0; i < key.count; ++i)
		colors[i] = describe(key.colors[i], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	auto depth = describe(key.depth, key.depth_layout);
	VkSubpassDescription subpass{};
	subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
	subpass.colorAttachmentCount = key.count;
	subpass.pColorAttachments = colors;
	subpass.pDepthStencilAttachment = key.depth ? &depth : nullptr;
	VkRenderPassCreateInfo ci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
	ci.attachmentCount = (uint32_t)descriptions.size();
	ci.pAttachments = descriptions.data();
	ci.subpassCount = 1;
	ci.pSubpasses = &subpass;
	auto *p = new Pass();
	if (r.api.CreateRenderPass(r.device, &ci, nullptr, &p->pass) != VK_SUCCESS) {
		VkShimRetire(p);
		return VK_NULL_HANDLE;
	}
	passes.emplace(key, p);
	return p->pass;
}

VkFramebuffer framebuffer(const FrameKey &key, bool present_only)
{
	auto &r = *vkshim;
	auto &frames = r.graphics->frames;
	auto it = frames.find(key);
	if (it != frames.end())
		return it->second->framebuffer;
	VkFramebufferCreateInfo ci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
	ci.renderPass = key.pass;
	ci.attachmentCount = (uint32_t)key.views.size();
	ci.pAttachments = key.views.data();
	ci.width = key.width;
	ci.height = key.height;
	ci.layers = key.layers;
	auto *f = new Framebuffer();
	f->present_only = present_only;
	if (r.api.CreateFramebuffer(r.device, &ci, nullptr, &f->framebuffer) != VK_SUCCESS) {
		VkShimRetire(f);
		return VK_NULL_HANDLE;
	}
	frames.emplace(key, f);
	return f->framebuffer;
}

GraphicsLayout *pipeline_layout(const ShaderIds &ids, const Shaders &shaders)
{
	auto &layouts = vkshim->graphics->layouts;
	auto it = layouts.find(ids);
	if (it != layouts.end())
		return it->second;
	auto *layout = new GraphicsLayout();
	for (auto *s : shaders)
		if (s)
			layout->bindings.insert(layout->bindings.end(), s->bindings.begin(), s->bindings.end());
	if (!layout->create()) {
		VkShimRetire(layout);
		return nullptr;
	}
	layouts.emplace(ids, layout);
	return layout;
}

VkPrimitiveTopology topology(D3D11_PRIMITIVE_TOPOLOGY t)
{
	switch (t) {
	case D3D11_PRIMITIVE_TOPOLOGY_POINTLIST: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
	case D3D11_PRIMITIVE_TOPOLOGY_LINELIST: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
	case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
	case D3D11_PRIMITIVE_TOPOLOGY_LINELIST_ADJ: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
	case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY;
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY;
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
	default: return VK_PRIMITIVE_TOPOLOGY_MAX_ENUM;
	}
}

VkBlendFactor blend_factor(D3D11_BLEND f, bool alpha)
{
	switch (f) {
	case D3D11_BLEND_ZERO: return VK_BLEND_FACTOR_ZERO;
	case D3D11_BLEND_ONE: return VK_BLEND_FACTOR_ONE;
	case D3D11_BLEND_SRC_COLOR: return VK_BLEND_FACTOR_SRC_COLOR;
	case D3D11_BLEND_INV_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
	case D3D11_BLEND_SRC_ALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
	case D3D11_BLEND_INV_SRC_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	case D3D11_BLEND_DEST_ALPHA: return VK_BLEND_FACTOR_DST_ALPHA;
	case D3D11_BLEND_INV_DEST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
	case D3D11_BLEND_DEST_COLOR: return VK_BLEND_FACTOR_DST_COLOR;
	case D3D11_BLEND_INV_DEST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
	case D3D11_BLEND_SRC_ALPHA_SAT: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
	case D3D11_BLEND_BLEND_FACTOR: return alpha ? VK_BLEND_FACTOR_CONSTANT_ALPHA : VK_BLEND_FACTOR_CONSTANT_COLOR;
	case D3D11_BLEND_INV_BLEND_FACTOR: return alpha ? VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
	case D3D11_BLEND_SRC1_COLOR: return VK_BLEND_FACTOR_SRC1_COLOR;
	case D3D11_BLEND_INV_SRC1_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
	case D3D11_BLEND_SRC1_ALPHA: return VK_BLEND_FACTOR_SRC1_ALPHA;
	case D3D11_BLEND_INV_SRC1_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
	default: return VK_BLEND_FACTOR_ZERO;
	}
}

}

VkPipelineColorBlendAttachmentState VkShimBlendAttachment(const D3D11_RENDER_TARGET_BLEND_DESC &desc)
{
	VkPipelineColorBlendAttachmentState attachment{};
	attachment.colorWriteMask = desc.RenderTargetWriteMask;
	attachment.blendEnable = desc.BlendEnable;
	if (desc.BlendEnable) {
		attachment.srcColorBlendFactor = blend_factor(desc.SrcBlend, false);
		attachment.dstColorBlendFactor = blend_factor(desc.DestBlend, false);
		attachment.colorBlendOp = (VkBlendOp)(desc.BlendOp - D3D11_BLEND_OP_ADD);
		attachment.srcAlphaBlendFactor = blend_factor(desc.SrcBlendAlpha, true);
		attachment.dstAlphaBlendFactor = blend_factor(desc.DestBlendAlpha, true);
		attachment.alphaBlendOp = (VkBlendOp)(desc.BlendOpAlpha - D3D11_BLEND_OP_ADD);
	}
	return attachment;
}

namespace {
bool blend_state(PipelineKey &k, const ShimState &state, UINT count)
{
	auto *blend = static_cast<ShimBlendState*>(state.blend);
	k.sample_mask = state.sample_mask;
	k.coverage = blend && blend->mDesc.AlphaToCoverageEnable;
	bool independent = blend && blend->mDesc.IndependentBlendEnable;
	if (independent && !vkshim->features.independent_blend) {
		static bool reported;
		Dx12ShimNotImplemented("Independent blend without independentBlend; using render target 0", &reported);
		independent = false;
	}
	for (UINT i = 0; i < count; ++i) {
		auto &a = k.blend[i];
		if (!state.stages[DX12_STAGE_PS].shader)
			continue;
		a.colorWriteMask = 15;
		if (!blend)
			continue;
		auto &d = blend->mDesc.RenderTarget[independent ? i : 0];
		a = VkShimBlendAttachment(d);
		if (!a.blendEnable)
			continue;
		if (d.SrcBlend >= D3D11_BLEND_SRC1_COLOR || d.DestBlend >= D3D11_BLEND_SRC1_COLOR ||
				d.SrcBlendAlpha >= D3D11_BLEND_SRC1_COLOR || d.DestBlendAlpha >= D3D11_BLEND_SRC1_COLOR) {
			if (!vkshim->features.dual_source || count != 1) {
				static bool reported;
				Dx12ShimNotImplemented("Dual-source blending requires dualSrcBlend and one color target", &reported);
				return false;
			}
			k.dual_source = true;
		}
	}
	return true;
}

VkStencilOp stencil_op(D3D11_STENCIL_OP op)
{
	switch (op) {
	case D3D11_STENCIL_OP_ZERO: return VK_STENCIL_OP_ZERO;
	case D3D11_STENCIL_OP_REPLACE: return VK_STENCIL_OP_REPLACE;
	case D3D11_STENCIL_OP_INCR_SAT: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
	case D3D11_STENCIL_OP_DECR_SAT: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
	case D3D11_STENCIL_OP_INVERT: return VK_STENCIL_OP_INVERT;
	case D3D11_STENCIL_OP_INCR: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
	case D3D11_STENCIL_OP_DECR: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
	default: return VK_STENCIL_OP_KEEP;
	}
}

void depth_state(PipelineKey &k, const ShimState &state)
{
	auto &ds = k.depth;
	ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
	auto *view = ShimViewOf(state.dsv);
	if (!view)
		return;
	auto *s = static_cast<ShimDepthStencilState*>(state.depth_stencil);
	ds.depthTestEnable = !s || s->mDesc.DepthEnable;
	ds.depthWriteEnable = ds.depthTestEnable && !(view->read_only_planes & D3D11_DSV_READ_ONLY_DEPTH) &&
		(!s || s->mDesc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL);
	ds.depthCompareOp = s && ds.depthTestEnable ? (VkCompareOp)(s->mDesc.DepthFunc - 1) : VK_COMPARE_OP_LESS;
	ds.stencilTestEnable = s && s->mDesc.StencilEnable && (view->vk->range.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT);
	if (ds.stencilTestEnable) {
		auto face = [&](const D3D11_DEPTH_STENCILOP_DESC &d) -> VkStencilOpState {
			return {stencil_op(d.StencilFailOp), stencil_op(d.StencilPassOp), stencil_op(d.StencilDepthFailOp),
				(VkCompareOp)(d.StencilFunc - 1), s->mDesc.StencilReadMask,
				(view->read_only_planes & D3D11_DSV_READ_ONLY_STENCIL) ? 0u : (UINT)s->mDesc.StencilWriteMask, 0};
		};
		ds.front = face(s->mDesc.FrontFace);
		ds.back = face(s->mDesc.BackFace);
	}
}

bool raster_state(PipelineKey &k, const ShimState &state)
{
	auto *s = static_cast<ShimRasterizerState*>(state.rasterizer);
	auto &rs = k.raster;
	rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rs.lineWidth = 1;
	rs.cullMode = !s || s->mDesc.CullMode == D3D11_CULL_BACK ? VK_CULL_MODE_BACK_BIT :
		s->mDesc.CullMode == D3D11_CULL_FRONT ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE;
	rs.frontFace = s && s->mDesc.FrontCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
	if (!s)
		return true;
	auto &d = s->mDesc;
	if (d.FillMode == D3D11_FILL_WIREFRAME) {
		if (!vkshim->features.non_solid) {
			static bool reported;
			Dx12ShimNotImplemented("Wireframe draw without fillModeNonSolid", &reported);
			return false;
		}
		rs.polygonMode = VK_POLYGON_MODE_LINE;
	}
	if (!d.DepthClipEnable && !vkshim->features.depth_clamp) {
		static bool reported;
		Dx12ShimNotImplemented("Disabled depth clipping without depthClamp", &reported);
	}
	rs.depthClampEnable = !d.DepthClipEnable && vkshim->features.depth_clamp;
	rs.depthBiasEnable = d.DepthBias || d.SlopeScaledDepthBias || d.DepthBiasClamp;
	rs.depthBiasConstantFactor = (float)d.DepthBias;
	rs.depthBiasSlopeFactor = d.SlopeScaledDepthBias;
	if (d.DepthBiasClamp && !vkshim->features.bias_clamp) {
		static bool reported;
		Dx12ShimNotImplemented("Depth bias clamp without depthBiasClamp", &reported);
	} else
		rs.depthBiasClamp = d.DepthBiasClamp;
	return true;
}

// D3D uses SV_Target1 as the second source for RT0. The same shader uses
// Location 1 as an MRT output in pipelines with ordinary blend factors.
bool link_blend_source(std::vector<uint32_t> &code, const VkShimShaderInfo &info)
{
	auto out = std::find_if(info.outputs.begin(), info.outputs.end(), [](const VkShimVarying &v) {
		return v.semantic == "SV_TARGET" && v.index == 1;
	});
	if (out == info.outputs.end())
		return false;
	enum { OpVariable = 59, OpDecorate = 71, StorageOutput = 3, Location = 30, Index = 32 };
	std::set<uint32_t> outputs;
	for (size_t i = 5; i < code.size(); i += code[i] >> 16)
		if ((code[i] & 0xffff) == OpVariable && code[i + 3] == StorageOutput)
			outputs.insert(code[i + 2]);
	for (size_t i = 5; i < code.size(); i += code[i] >> 16) {
		if (code[i] != (4u << 16 | OpDecorate) || code[i + 2] != Location || code[i + 3] != out->location ||
				!outputs.count(code[i + 1]))
			continue;
		uint32_t id = code[i + 1];
		code[i + 3] = 0;
		for (size_t j = 5; j < code.size(); j += code[j] >> 16) {
			if (code[j] == (4u << 16 | OpDecorate) && code[j + 1] == id && code[j + 2] == Index) {
				code[j + 3] = 1;
				return true;
			}
		}
		code.insert(code.begin() + i + 4, {4u << 16 | OpDecorate, id, Index, 1});
		return true;
	}
	return false;
}

VkPipeline pipeline(const PipelineKey &key, const Shaders &shaders, GraphicsLayout &layout, const PassKey &pass,
		const VertexInput &input)
{
	auto &r = *vkshim;
	auto &pipelines = r.graphics->pipelines;
	auto it = pipelines.find(key);
	if (it != pipelines.end())
		return it->second->pipeline;

	VkPipelineShaderStageCreateInfo stages[3]{};
	VkShaderModule linked[3]{};
	UINT stage_count = 0;
	VkShimShaderState *producer = nullptr;
	VkResult result = VK_SUCCESS;
	for (auto *s : shaders) {
		if (!s)
			continue;
		auto &stage = stages[stage_count];
		stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		stage.stage = VkShimStage((Dx12ShaderStage)s->info.stage);
		stage.module = s->module;
		stage.pName = "main";
		if (producer) {
			auto words = s->code;
			std::vector<std::string> missing;
			bool changed = VkShimLinkInputs(words, producer->info, s->info, missing);
			if (key.dual_source && s->info.stage == DX12_STAGE_PS)
				changed |= link_blend_source(words, s->info);
			if (changed) {
				VkShaderModuleCreateInfo ci = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
				ci.codeSize = words.size() * sizeof(uint32_t);
				ci.pCode = words.data();
				result = r.api.CreateShaderModule(r.device, &ci, nullptr, &linked[stage_count]);
				if (result != VK_SUCCESS)
					break;
				stage.module = linked[stage_count];
			}
			if (!missing.empty()) {
				static bool reported;
				std::string reason = "Unmatched graphics shader input " + missing.front();
				Dx12ShimNotImplemented(reason.c_str(), &reported);
			}
		}
		++stage_count;
		producer = s;
	}

	VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	vi.vertexBindingDescriptionCount = (uint32_t)input.bindings.size();
	vi.pVertexBindingDescriptions = input.bindings.data();
	vi.vertexAttributeDescriptionCount = (uint32_t)input.attributes.size();
	vi.pVertexAttributeDescriptions = input.attributes.data();
	VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
	ia.topology = key.topology;
	ia.primitiveRestartEnable = ia.topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP || ia.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP ||
		ia.topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY || ia.topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
	VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	vp.viewportCount = vp.scissorCount = key.viewport_count;
	VkSampleMask masks[] = {key.sample_mask, key.sample_mask};
	VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	ms.rasterizationSamples = pass.samples;
	ms.pSampleMask = masks;
	ms.alphaToCoverageEnable = key.coverage;
	VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
	cb.attachmentCount = pass.count;
	cb.pAttachments = key.blend.data();
	VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
	VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	ds.dynamicStateCount = _countof(dynamic);
	ds.pDynamicStates = dynamic;
	VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	ci.stageCount = stage_count;
	ci.pStages = stages;
	ci.pVertexInputState = &vi;
	ci.pInputAssemblyState = &ia;
	ci.pViewportState = &vp;
	ci.pRasterizationState = &key.raster;
	ci.pMultisampleState = &ms;
	ci.pDepthStencilState = &key.depth;
	ci.pColorBlendState = &cb;
	ci.pDynamicState = &ds;
	ci.layout = layout.layout;
	ci.renderPass = key.pass;
	auto *p = new GraphicsPipeline();
	if (result == VK_SUCCESS) {
		ShaderStats::Timer timer(ShaderStats::driver);
		result = vk_mod_pipeline_cache.create(r.api.CreateGraphicsPipelines, r.device, ci, &p->pipeline);
	}
	for (auto module : linked)
		if (module)
			r.api.DestroyShaderModule(r.device, module, nullptr);
	if (result != VK_SUCCESS) {
		VkLogInfo("*** Native shim graphics pipeline creation failed (%d)\n", result);
		VkShimRetire(p);
		return VK_NULL_HANDLE;
	}
	pipelines.emplace(key, p);
	return p->pipeline;
}

bool shader_stages(const ShimState &state, Shaders &shaders, ShaderIds &ids)
{
	if (state.stages[DX12_STAGE_HS].shader || state.stages[DX12_STAGE_DS].shader) {
		static bool reported;
		Dx12ShimNotImplemented("Draw with a hull or domain shader", &reported);
		return false;
	}
	const Dx12ShaderStage order[] = {DX12_STAGE_VS, DX12_STAGE_GS, DX12_STAGE_PS};
	for (UINT i = 0; i < _countof(order); ++i) {
		auto *shader = ShimShaderOf(state.stages[order[i]].shader);
		if (!shader && order[i] != DX12_STAGE_VS)
			continue;
		auto *s = shader ? shader->vk : nullptr;
		if (!s || s->owner != vkshim) {
			static bool reported;
			Dx12ShimNotImplemented("Draw without the bound graphics shader's SPIR-V", &reported);
			return false;
		}
		shaders[i] = s;
		ids[i] = s->id;
	}
	if (shaders[2] && !vkshim->features.fragment_stores) {
		for (auto &b : shaders[2]->bindings) {
			if (b.cls == VK_SHIM_UAV) {
				static bool reported;
				Dx12ShimNotImplemented("Pixel shader UAV without fragmentStoresAndAtomics", &reported);
				return false;
			}
		}
	}
	return true;
}

// Attributes for the vertex shader's inputs only, matched by semantic as the
// input layout's elements are in D3D11. Slots no input reads stay unbound.
bool vertex_input(const ShimState &state, const VkShimShaderState *vs, PipelineKey &k, VertexInput &out)
{
	auto &inputs = vs->info.inputs;
	if (inputs.empty())
		return true;
	auto *layout = static_cast<ShimInputLayout*>(state.input_layout);
	if (!layout) {
		static bool reported;
		Dx12ShimNotImplemented("Draw with vertex shader inputs and no input layout", &reported);
		return false;
	}
	k.input_layout = layout->mId;
	auto &elements = layout->mElements;
	std::array<UINT, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> next{};
	std::vector<UINT> offsets(elements.size());
	for (size_t i = 0; i < elements.size(); ++i) {
		auto &e = elements[i];
		if (e.InputSlot >= next.size())
			return false;
		offsets[i] = e.AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT ? next[e.InputSlot] : e.AlignedByteOffset;
		next[e.InputSlot] = offsets[i] + (UINT)dxgi_format_size(e.Format);
	}
	for (auto &in : inputs) {
		auto e = std::find_if(elements.begin(), elements.end(), [&](const D3D12_INPUT_ELEMENT_DESC &d) {
			return d.SemanticIndex == in.index && !_stricmp(d.SemanticName, in.semantic.c_str());
		});
		VkFormat format = e == elements.end() ? VK_FORMAT_UNDEFINED : VkShimFormat(e->Format);
		if (format == VK_FORMAT_UNDEFINED) {
			static bool reported;
			std::string reason = "Vertex shader input " + in.semantic + std::to_string(in.index) + " without a usable input layout element";
			Dx12ShimNotImplemented(reason.c_str(), &reported);
			return false;
		}
		const bool instanced = e->InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
		if (instanced && e->InstanceDataStepRate != 1) {
			static bool reported;
			Dx12ShimNotImplemented("Per-instance vertex data with a step rate other than 1", &reported);
			return false;
		}
		const UINT slot = e->InputSlot;
		const UINT offset = offsets[e - elements.begin()];
		out.attributes.push_back({in.location, slot, format, offset});
		auto bound = std::find_if(out.bindings.begin(), out.bindings.end(), [&](const auto &b) { return b.binding == slot; });
		if (bound == out.bindings.end()) {
			k.strides[slot] = state.vb_strides[slot];
			out.bindings.push_back({slot, state.vb_strides[slot],
				instanced ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
			out.extents.push_back(0);
			bound = out.bindings.end() - 1;
		}
		UINT &extent = out.extents[bound - out.bindings.begin()];
		extent = (std::max)(extent, offset + (UINT)dxgi_format_size(e->Format));
	}
	return true;
}

struct VertexBuffers {
	std::vector<uint32_t> slots;
	std::vector<VkBuffer> buffers;
	std::vector<VkDeviceSize> offsets;
};

// vertex_end and instance_end are where the draw stops reading, 0 when the
// indices decide that
bool vertex_buffers(const ShimState &state, const VertexInput &input, UINT vertex_end, UINT instance_end,
		VertexBuffers &out, std::vector<VkShimUse> &accesses)
{
	for (size_t i = 0; i < input.bindings.size(); ++i) {
		auto &b = input.bindings[i];
		const UINT slot = b.binding;
		VkBuffer buffer{};
		VkDeviceSize offset = 0;
		auto *vb = ShimResourceOf(state.vbs[slot]);
		if (vb && state.vb_offsets[slot] < vb->byte_width) {
			if (vb->cpu_only) {
				if (vb->readback_pending && FAILED(VkShimFetchReadback(vb, vb->byte_width, true)))
					return false;
				if (!ShimPrepareAccess(vb, false, false) || vb->shadow.size() < vb->byte_width)
					return false;
				VkDeviceSize bytes = vb->byte_width - state.vb_offsets[slot];
				const UINT end = b.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE ? instance_end : vertex_end;
				if (end)
					bytes = std::min<VkDeviceSize>(bytes, (VkDeviceSize)(end - 1) * b.stride + input.extents[i]);
				auto *upload = VkShimUpload(bytes, 16, &buffer, &offset);
				if (!upload)
					return false;
				memcpy(upload, vb->shadow.data() + state.vb_offsets[slot], (size_t)bytes);
			} else {
				if (!VkShimAccessible(vb, false))
					return false;
				buffer = vb->vk->buffer;
				offset = state.vb_offsets[slot];
				accesses.push_back({vb->vk, false, VK_IMAGE_LAYOUT_UNDEFINED});
			}
		}
		out.slots.push_back(slot);
		out.buffers.push_back(buffer);
		out.offsets.push_back(offset);
	}
	return true;
}

struct DynamicState {
	std::vector<VkViewport> viewports;
	std::vector<VkRect2D> scissors;
	std::array<float, 4> blend;
	UINT stencil{};
};

bool viewports(const ShimState &s, VkExtent2D extent, DynamicState &out)
{
	if (s.viewport_count > vkshim->props.limits.maxViewports || (s.viewport_count > 1 && !vkshim->features.multi_viewport)) {
		static bool reported;
		Dx12ShimNotImplemented("Draw exceeding native viewport count", &reported);
		return false;
	}
	bool enabled = s.rasterizer && static_cast<ShimRasterizerState*>(s.rasterizer)->mDesc.ScissorEnable;
	for (UINT i = 0; i < s.viewport_count; ++i) {
		auto &v = s.viewports[i];
		VkRect2D rect = {{0, 0}, extent};
		if (enabled && i < s.scissor_count) {
			auto &d = s.scissors[i];
			rect.offset.x = std::clamp<LONG>(d.left, 0, (LONG)extent.width);
			rect.offset.y = std::clamp<LONG>(d.top, 0, (LONG)extent.height);
			rect.extent.width = std::clamp<LONG>(d.right, rect.offset.x, (LONG)extent.width) - rect.offset.x;
			rect.extent.height = std::clamp<LONG>(d.bottom, rect.offset.y, (LONG)extent.height) - rect.offset.y;
		} else if (enabled)
			rect.extent = {};
		VkViewport vp = {v.TopLeftX, v.TopLeftY + v.Height, v.Width, -v.Height, v.MinDepth, v.MaxDepth};
		if (v.Width <= 0 || v.Height <= 0) {
			vp = {0, 0, 1, 1, 0, 1};
			rect.extent = {};
		}
		out.viewports.push_back(vp);
		out.scissors.push_back(rect);
	}
	std::copy_n(s.blend_factor, 4, out.blend.begin());
	out.stencil = s.stencil_ref;
	return true;
}
}

bool VkShimDraw(const ShimState &state, bool indexed, UINT count, UINT instances, UINT first, INT base, UINT first_instance)
{
	if (!vkshim || !count || !instances || !state.viewport_count)
		return false;
	auto &r = *vkshim;
	if (!r.features.null_descriptor) {
		static bool reported;
		Dx12ShimNotImplemented("Draw without nullDescriptor", &reported);
		return false;
	}
	PipelineKey key{};
	Shaders shaders{};
	VertexInput input;
	if (!shader_stages(state, shaders, key.ids) || !vertex_input(state, shaders[0], key, input))
		return false;
	key.topology = topology(state.topology);
	if (key.topology == VK_PRIMITIVE_TOPOLOGY_MAX_ENUM ||
			(key.topology >= VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY && !r.features.geometry)) {
		static bool reported;
		Dx12ShimNotImplemented("Draw with unsupported primitive topology", &reported);
		return false;
	}
	ShimResource *ib = indexed ? ShimResourceOf(state.ib) : nullptr;
	VkIndexType index_type = state.ib_format == DXGI_FORMAT_R16_UINT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
	VkDeviceSize index_offset = state.ib_offset;
	if (indexed) {
		if (!ib || (state.ib_format != DXGI_FORMAT_R16_UINT && state.ib_format != DXGI_FORMAT_R32_UINT) ||
				index_offset >= ib->byte_width || index_offset % (index_type == VK_INDEX_TYPE_UINT16 ? 2 : 4))
			return false;
		if (ib->cpu_only && ib->readback_pending && FAILED(VkShimFetchReadback(ib, ib->byte_width, true)))
			return false;
	}
	Targets targets;
	if (!draw_targets(state, targets))
		return false;
	VkExtent2D extent = {targets.frame.width, targets.frame.height};
	DynamicState dynamic;
	if (!viewports(state, extent, dynamic) || !raster_state(key, state))
		return false;
	if (!blend_state(key, state, targets.pass.count))
		return false;
	depth_state(key, state);
	key.viewport_count = state.viewport_count;
	if (!r.graphics)
		r.graphics = new VkShimGraphicsCache();
	key.pass = targets.frame.pass = render_pass(targets.pass);
	if (!key.pass)
		return false;
	auto fb = framebuffer(targets.frame, targets.present_only);
	auto *layout = pipeline_layout(key.ids, shaders);
	if (!fb || !layout)
		return false;
	auto pipe = pipeline(key, shaders, *layout, targets.pass, input);
	if (!pipe)
		return false;
	auto set = VkShimPrepareDescriptors(state, *layout, targets.accesses);
	if (!set)
		return false;
	VertexBuffers vbs;
	if (!vertex_buffers(state, input, indexed ? 0 : first + count, first_instance + instances, vbs, targets.accesses))
		return false;
	VkBuffer index_buffer{};
	if (ib && ib->cpu_only) {
		if (!ShimPrepareAccess(ib, false, false) || ib->shadow.size() < ib->byte_width)
			return false;
		VkDeviceSize bytes = ib->byte_width - state.ib_offset;
		auto *upload = VkShimUpload(bytes, 4, &index_buffer, &index_offset);
		if (!upload)
			return false;
		memcpy(upload, ib->shadow.data() + state.ib_offset, (size_t)bytes);
	} else if (ib) {
		if (!VkShimAccessible(ib, false))
			return false;
		index_buffer = ib->vk->buffer;
		targets.accesses.push_back({ib->vk, false, VK_IMAGE_LAYOUT_UNDEFINED});
	}
	VkRenderPassBeginInfo begin = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
	begin.renderPass = key.pass;
	begin.framebuffer = fb;
	begin.renderArea.extent = extent;
	return VkShimEnqueue(targets.accesses, [=, dynamic = std::move(dynamic), vbs = std::move(vbs), pipeline_layout = layout->layout]
			(const VkShimApi &api, VkCommandBuffer cmd) {
		api.CmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
		api.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
		api.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &set, 0, nullptr);
		api.CmdSetViewport(cmd, 0, (UINT)dynamic.viewports.size(), dynamic.viewports.data());
		api.CmdSetScissor(cmd, 0, (UINT)dynamic.scissors.size(), dynamic.scissors.data());
		api.CmdSetBlendConstants(cmd, dynamic.blend.data());
		api.CmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, dynamic.stencil);
		for (size_t i = 0; i < vbs.slots.size(); ++i)
			api.CmdBindVertexBuffers(cmd, vbs.slots[i], 1, &vbs.buffers[i], &vbs.offsets[i]);
		if (indexed) {
			api.CmdBindIndexBuffer(cmd, index_buffer, index_offset, index_type);
			api.CmdDrawIndexed(cmd, count, instances, first, base, first_instance);
		} else
			api.CmdDraw(cmd, count, instances, first, first_instance);
		api.CmdEndRenderPass(cmd);
	});
}
