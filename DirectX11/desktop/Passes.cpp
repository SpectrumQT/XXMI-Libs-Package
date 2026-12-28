#include "../../ThirdPartyLibs/nlohmann/json.hpp"
#include "Passes.h"
#include "Analysis.h"
#include "../HackerDevice.h"
#include "../globals.h"

#include <algorithm>
#include <atomic>
#include <fstream>
#include <wrl/client.h>

namespace DesktopAnalysis {
thread_local uint32_t pass_execution;

uint32_t PassBatch::Begin()
{
	if (executions.size() >= 50000 || !remaining)
		return 0;
	executions.emplace_back();
	return uint32_t(executions.size());
}

void PassBatch::Hit(const std::string &path)
{
	if (!pass_execution || !remaining)
		return;
	auto &ids = executions[pass_execution - 1];
	if (!ids.empty() && !ids.back())
		return;
	auto it = paths.find(path);
	if (it != paths.end() && std::find(ids.begin(), ids.end(), it->second) != ids.end())
		return;
	const size_t cost = 4 + (it == paths.end() ? path.size() + 16 : 0);
	if (path.empty() || path.size() > 4096 || ids.size() >= 256 || remaining <= cost ||
			(it == paths.end() && paths.size() >= 8192)) {
		ids.push_back(0);
		Missing("pass INI metadata limit reached");
		return;
	}
	if (it == paths.end())
		it = paths.emplace(path, uint32_t(paths.size() + 1)).first;
	ids.push_back(it->second);
	remaining -= cost;
}

void PassBatch::Link(uint32_t frame, uint32_t draw)
{
	if (!remaining)
		return;
	size_t cost = 128 + (draws.empty() ? 0 : draws.back().views.size() * 160);
	if (draws.size() >= 50000 || cost >= remaining) {
		remaining = 0;
		Missing("pass metadata limit reached");
		return;
	}
	remaining -= cost;
	draws.push_back({frame, draw, pass_execution});
}

PassDraw *PassBatch::Current()
{
	return !draws.empty() && remaining ? &draws.back() : nullptr;
}

void PassDraw::Buffer(std::string slot, uint64_t resource, uint64_t offset, uint64_t bytes)
{
	if (!resource || !bytes || offset + bytes < offset) {
		partial = true;
		return;
	}
	PassView view{std::move(slot), resource};
	view.offset = offset;
	view.bytes = bytes;
	views.push_back(std::move(view));
}

bool PassBatch::Write(const std::wstring &path) const
{
	using nlohmann::json;
	std::ofstream file((path + L"\\passes.jsonl").c_str(), std::ios::binary);
	size_t budget = 32 << 20;
	auto emit = [&](const json &row) {
		auto line = row.dump();
		if (line.size() + 1 > budget)
			return false;
		budget -= line.size() + 1;
		file << line << '\n';
		return file.good();
	};
	if (!emit({{"version", 1}}))
		return false;
	for (const auto &[name, id] : paths)
		if (!emit({{"id", id}, {"path", name}}))
			return false;
	std::map<std::pair<bool, uint64_t>, unsigned> resources;
	std::map<PassView, unsigned> views;
	std::vector<unsigned> previous;
	// Bound expanded references as well as the delta-encoded file.
	size_t references = 500000;
	for (const auto &draw : draws) {
		const size_t hits = draw.execution ? executions[draw.execution - 1].size() : 0;
		if (draw.views.size() > 1024 || draw.views.size() + hits > references)
			return false;
		references -= draw.views.size() + hits;
		std::vector<unsigned> ids;
		for (const auto &v : draw.views) {
			auto [it, added] = views.try_emplace(v, unsigned(views.size() + 1));
			if (added) {
				if (views.size() > 150000)
					return false;
				auto resource = resources.try_emplace(std::pair{v.bytes != 0, v.resource}, unsigned(resources.size() + 1)).first;
				json row = {{"id", it->second}, {"slot", v.slot}, {"resource", resource->second}};
				if (v.bytes) {
					row["offset"] = v.offset;
					row["bytes"] = v.bytes;
				} else {
					row["width"] = v.width;
					row["height"] = v.height;
					row["format"] = v.format;
					row["samples"] = v.samples;
					row["mip"] = v.mip;
					row["layer"] = v.layer;
					row["plane"] = v.plane;
				}
				if (!emit(row))
					return false;
			}
			ids.push_back(it->second);
		}
		json row = {{"frame", draw.frame}, {"draw", draw.draw}};
		if (draw.boundary) row["boundary"] = draw.boundary;
		if (draw.partial) row["partial"] = true;
		if (draw.blended) row["blended"] = true;
		if (draw.fallback) row["fallback"] = true;
		if (draw.execution) row["inis"] = executions[draw.execution - 1];
		if (ids != previous) {
			row["views"] = ids;
			previous = std::move(ids);
		}
		if (!emit(row))
			return false;
	}
	file.close();
	return file.good();
}

// A private serial follows the object's lifetime even when the driver reuses its address.
static uint64_t serial(ID3D11Resource *resource)
{
	static constexpr GUID key{0x2bdfdb8a,0x5126,0x46c5,{0x86,0x52,0x41,0x33,0xba,0x6b,0xe8,0xe7}};
	static std::atomic<uint64_t> next{};
	uint64_t id = 0;
	UINT bytes = sizeof(id);
	if (FAILED(resource->GetPrivateData(key, &bytes, &id))) {
		id = ++next;
		if (FAILED(resource->SetPrivateData(key, sizeof(id), &id)))
			return 0;
	}
	return id;
}

void PassDraw::Context(ID3D11DeviceContext *context, bool compute)
{
	partial = false;
	auto image = [&](ID3D11View *view, std::string slot, UINT format, UINT mip, UINT layer) {
		Microsoft::WRL::ComPtr<ID3D11Resource> resource;
		view->GetResource(&resource);
		D3D11_RESOURCE_DIMENSION type;
		resource->GetType(&type);
		if (type != D3D11_RESOURCE_DIMENSION_TEXTURE2D || mip >= 32) {
			partial = true;
			return;
		}
		D3D11_TEXTURE2D_DESC desc;
		static_cast<ID3D11Texture2D *>(resource.Get())->GetDesc(&desc);
		const auto id = serial(resource.Get());
		if (!id) {
			partial = true;
			return;
		}
		views.push_back({std::move(slot), id, (std::max)(1u, desc.Width >> mip),
			(std::max)(1u, desc.Height >> mip), format, desc.SampleDesc.Count, mip, layer});
	};
	if (!compute) {
		Microsoft::WRL::ComPtr<ID3D11BlendState> blend;
		context->OMGetBlendState(&blend, nullptr, nullptr);
		if (blend) {
			D3D11_BLEND_DESC desc;
			blend->GetDesc(&desc);
			blended = desc.RenderTarget[0].BlendEnable != FALSE;
		}
		ID3D11RenderTargetView *colors[8]{};
		ID3D11DepthStencilView *depth = nullptr;
		context->OMGetRenderTargets(8, colors, &depth);
		for (UINT i = 0; i < 8; i++) {
			if (!colors[i]) continue;
			D3D11_RENDER_TARGET_VIEW_DESC d{};
			colors[i]->GetDesc(&d);
			if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D || d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMS ||
				(d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY && d.Texture2DArray.ArraySize == 1))
				image(colors[i], "o" + std::to_string(i), d.Format, d.Texture2D.MipSlice,
					d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? d.Texture2DArray.FirstArraySlice : 0);
			else partial = true;
			colors[i]->Release();
		}
		if (depth) {
			D3D11_DEPTH_STENCIL_VIEW_DESC d{};
			depth->GetDesc(&d);
			if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D || d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS ||
				(d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY && d.Texture2DArray.ArraySize == 1))
				image(depth, "oD", d.Format, d.Texture2D.MipSlice,
					d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY ? d.Texture2DArray.FirstArraySlice : 0);
			else partial = true;
			depth->Release();
		}
		ID3D11Buffer *buffers[32]{};
		UINT offsets[32]{};
		context->IAGetVertexBuffers(0, 32, buffers, nullptr, offsets);
		for (UINT i = 0; i < 32; i++) {
			if (!buffers[i]) continue;
			D3D11_BUFFER_DESC d;
			buffers[i]->GetDesc(&d);
			if (offsets[i] < d.ByteWidth)
				Buffer("vb" + std::to_string(i), serial(buffers[i]), offsets[i], d.ByteWidth - offsets[i]);
			buffers[i]->Release();
		}
	}
	auto buffer_view = [&](ID3D11View *view, std::string slot, DXGI_FORMAT format, UINT first, UINT count) {
		Microsoft::WRL::ComPtr<ID3D11Resource> resource;
		view->GetResource(&resource);
		D3D11_BUFFER_DESC desc;
		static_cast<ID3D11Buffer *>(resource.Get())->GetDesc(&desc);
		uint64_t stride = desc.StructureByteStride ? desc.StructureByteStride : dxgi_format_size(format);
		Buffer(std::move(slot), serial(resource.Get()), first * stride, count * stride);
	};
	auto inputs = [&](const char *stage, auto getter) {
		ID3D11ShaderResourceView *srvs[128]{};
		(context->*getter)(0, 128, srvs);
		for (UINT i = 0; i < 128; i++) {
			if (!srvs[i]) continue;
			D3D11_SHADER_RESOURCE_VIEW_DESC d{};
			srvs[i]->GetDesc(&d);
			if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D || d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS ||
				(d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY && d.Texture2DArray.ArraySize == 1))
				image(srvs[i], stage + std::to_string(i), d.Format, d.Texture2D.MostDetailedMip,
					d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY ? d.Texture2DArray.FirstArraySlice : 0);
			else if (d.ViewDimension == D3D11_SRV_DIMENSION_BUFFER || d.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX)
				buffer_view(srvs[i], stage + std::to_string(i), d.Format, d.Buffer.FirstElement, d.Buffer.NumElements);
			else
				partial = true;
			srvs[i]->Release();
		}
	};
	if (compute) {
		inputs("cs-t", &ID3D11DeviceContext::CSGetShaderResources);
		ID3D11UnorderedAccessView *outputs[8]{};
		context->CSGetUnorderedAccessViews(0, 8, outputs);
		for (UINT i = 0; i < 8; i++) {
			if (!outputs[i]) continue;
			D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
			outputs[i]->GetDesc(&d);
			auto slot = "cs-u" + std::to_string(i);
			if (d.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D)
				image(outputs[i], slot, d.Format, d.Texture2D.MipSlice, 0);
			else if (d.ViewDimension == D3D11_UAV_DIMENSION_BUFFER)
				buffer_view(outputs[i], std::move(slot), d.Format, d.Buffer.FirstElement, d.Buffer.NumElements);
			else partial = true;
			outputs[i]->Release();
		}
	} else {
		inputs("vs-t", &ID3D11DeviceContext::VSGetShaderResources);
		inputs("ps-t", &ID3D11DeviceContext::PSGetShaderResources);
	}
}
}
