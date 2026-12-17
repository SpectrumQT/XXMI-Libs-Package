#include "TextureDHash.h"
#include "Bridge.h"
#include "DrawPath.h"
#include "Dx12CommandQueue.h"
#include "ShimObjects.h"
#include "ResourceTracker.h"
#include "DHash64Dx12.h"

#include <algorithm>
#include <map>
#include <tuple>
#include <DirectXTex.h>

using Microsoft::WRL::ComPtr;

struct Dx12DHashResult {
	ID3D12Resource *source = nullptr;
	UINT64 serial = 0;
	ComPtr<ID3D12Resource> readback;
	SIZE_T offset = 0;
	size_t request_index = 0;
	UINT64 fence = 0;
	UINT64 requested = 0;
	UINT64 completed = 0;
	UINT64 requested_upload = 0, completed_upload = 0;
	UINT64 value = 0;
	UINT sampled_mip = 0, completed_mip = 0;
	bool supported = false;

	void snapshot(const Dx12DHashResult &cached)
	{
		*this = cached;
		// During a rehash the cache can still serve its previous value.
		if (fence)
			completed = 0;
	}
};

struct Dx12TextureDHashCache {
	std::map<std::tuple<DXGI_FORMAT, UINT, UINT, UINT, UINT>, std::shared_ptr<Dx12DHashResult>> views;
};

namespace {
struct Pipeline {
	ComPtr<ID3D12RootSignature> root;
	ComPtr<ID3D12PipelineState> state;
	ID3D12Device *owner = nullptr;

	bool ready(ID3D12Device *device) {
		if (owner == device)
			return state != nullptr;
		root.Reset();
		state.Reset();
		owner = device;
		if (FAILED(device->CreateRootSignature(0, dhash_dx12, sizeof(dhash_dx12), IID_PPV_ARGS(&root))))
			return false;
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
		desc.pRootSignature = root.Get();
		desc.CS = { dhash_dx12, sizeof(dhash_dx12) };
		return SUCCEEDED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&state)));
	}
};

bool buffer(ID3D12Device *device, UINT64 bytes, bool output, ComPtr<ID3D12Resource> &resource)
{
	D3D12_HEAP_PROPERTIES heap{};
	heap.Type = output ? D3D12_HEAP_TYPE_DEFAULT : D3D12_HEAP_TYPE_READBACK;
	D3D12_RESOURCE_DESC desc{};
	desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	desc.Width = bytes;
	desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
	desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	desc.Flags = output ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
	return SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
		output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
		IID_PPV_ARGS(&resource)));
}

struct DHashBatch {
	ComPtr<ID3D12Resource> output, readback;
	SIZE_T bytes = 0;
	static constexpr SIZE_T stride = D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;

	bool record(Dx12DHashResult &result, const Dx12DHashRequest &request, UINT mip, D3D12_RESOURCE_STATES before);
	void submit();
};

bool DHashBatch::record(Dx12DHashResult &result, const Dx12DHashRequest &request, UINT mip, D3D12_RESOURCE_STATES before)
{
	static Pipeline pipeline;
	auto *device = dx12_shim->device;
	auto *source = request.source.Get();
	if (!pipeline.ready(device) || !Dx12ShimReadGameResource(source))
		return false;

	D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
	auto cpu = Dx12ShimAllocViews(1, &gpu);
	if (!cpu.ptr)
		return false;
	D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
	srv.Format = request.format;
	srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	srv.Shader4ComponentMapping = request.mapping;
	srv.Texture2D.MostDetailedMip = mip;
	srv.Texture2D.MipLevels = 1;
	device->CreateShaderResourceView(source, &srv, cpu);

	auto *list = Dx12ShimList();
	D3D12_RESOURCE_BARRIER change{};
	change.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	change.Transition = {source, mip, before, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
	bool transition = !(before & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	if (transition)
		list->ResourceBarrier(1, &change);
	Dx12ShimBindHeaps();
	Dx12ShimSetComputeRootSignature(pipeline.root.Get());
	Dx12ShimSetPipelineState(pipeline.state.Get());
	list->SetComputeRootDescriptorTable(0, gpu);
	list->SetComputeRootUnorderedAccessView(1, output->GetGPUVirtualAddress() + bytes);
	list->Dispatch(1, 1, 1);
	if (transition) {
		std::swap(change.Transition.StateBefore, change.Transition.StateAfter);
		list->ResourceBarrier(1, &change);
	}
	Dx12ShimDeferRelease(source);
	result.readback = readback;
	result.offset = bytes;
	result.fence = Dx12ShimPendingFence();
	bytes += stride;
	return true;
}

void DHashBatch::submit()
{
	auto *list = Dx12ShimList();
	D3D12_RESOURCE_BARRIER change{};
	change.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	change.Transition = {output.Get(), 0, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
	list->ResourceBarrier(1, &change);
	list->CopyBufferRegion(readback.Get(), 0, output.Get(), 0, bytes);
	Dx12ShimDeferRelease(output.Get());
	Dx12ShimDeferRelease(readback.Get());
	Dx12ShimSubmit();
}
}

bool Dx12GetTextureDHash(ID3D11Resource *resource, ID3D11View *view, UINT preferred, bool rehash,
	uint64_t &hash, bool &pending, std::shared_ptr<Dx12DHashResult> *capture)
{
	D3D11_RESOURCE_DIMENSION dimension;
	resource->GetType(&dimension);
	if (dimension != D3D11_RESOURCE_DIMENSION_TEXTURE2D || !dx12_shim)
		return false;
	auto *texture = static_cast<ShimTexture2D*>(resource);
	if (!texture->dhash_source)
		return false;
	auto *list = Dx12DHashCommandList();
	if (list && (texture->mDesc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS)) &&
	    std::ranges::any_of(list->mDHashWrites, [&](const auto &write) { return write.resource == texture->dhash_source; }))
		return false;
	DXGI_FORMAT format = texture->mDesc.Format;
	UINT first = 0, count = texture->mDesc.MipLevels;
	UINT mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	ComPtr<ID3D11ShaderResourceView> srv;
	if (view && SUCCEEDED(view->QueryInterface(IID_PPV_ARGS(&srv)))) {
		D3D11_SHADER_RESOURCE_VIEW_DESC desc;
		srv->GetDesc(&desc);
		if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
			return false;
		const auto *shim = static_cast<ShimShaderResourceView*>(srv.Get());
		mapping = shim->dhash_component_mapping;
		format = desc.Format;
		const UINT base = desc.Texture2D.MostDetailedMip;
		if (base >= count)
			return false;
		const UINT end = base + (std::min)(count - base, desc.Texture2D.MipLevels);
		first = (std::max)(base, shim->dhash_min_mip);
		if (first >= end)
			return false;
		count = end - first;
	}
	if (!texture->dhash_cache)
		texture->dhash_cache = std::make_shared<Dx12TextureDHashCache>();
	auto &entry = texture->dhash_cache->views[{format, first, count, mapping, preferred}];
	if (!entry) {
		entry = std::make_shared<Dx12DHashResult>();
		entry->source = texture->dhash_source;
		entry->serial = texture->dhash_serial;
		auto type = DirectX::FormatDataType(format);
		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
		entry->supported = mapping && (type == DirectX::FORMAT_TYPE_UNORM || type == DirectX::FORMAT_TYPE_SNORM || type == DirectX::FORMAT_TYPE_FLOAT)
			&& !DirectX::IsDepthStencil(format) && !DirectX::IsPlanar(format, true)
			&& SUCCEEDED(dx12_shim->device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))
			&& (support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE);
	}
	if (!entry->supported)
		return false;
	auto &result = *entry;
	// Even a cached view can be overwritten between draws. Resolve captures
	// only after submission has removed requests invalidated by later writes.
	bool known = false;
	if (!capture || !list) {
		known = Dx12ReadTextureDHash(result, hash, pending);
		if (!list || result.fence || (known && !rehash))
			return known;
		UINT mip;
		UINT64 generation;
		LONG state;
		if (!Dx12DHashMip(result.source, result.serial, preferred, result.completed_upload,
			first, count, &mip, &generation, &state) || generation == result.completed || state == DX12_STATE_UNKNOWN)
			return known;
	}
	auto &requests = list->mDHashRequests;
	if (result.request_index >= requests.size() || requests[result.request_index].result.lock() != entry) {
		result.request_index = requests.size();
		requests.push_back({entry, result.source, result.serial, format, first, count, preferred, mapping, rehash, texture->dhash_placed});
	}
	if (capture) {
		auto &request = requests[result.request_index];
		*capture = request.capture.lock();
		if (!*capture) {
			*capture = std::make_shared<Dx12DHashResult>();
			(*capture)->source = result.source;
			(*capture)->serial = result.serial;
			request.capture = *capture;
		}
	}
	return known;
}

bool Dx12ReadTextureDHash(Dx12DHashResult &result, uint64_t &hash, bool &pending)
{
	if (result.fence && Dx12ShimFenceReached(result.fence)) {
		void *mapped;
		D3D12_RANGE range{result.offset, result.offset + sizeof(hash)};
		UINT mip;
		UINT64 generation;
		LONG state;
		if (!Dx12ShimSubmissionDiscarded(result.fence) && Dx12ShimFence(nullptr)->GetCompletedValue() != UINT64_MAX
		    && Dx12DHashMip(result.source, result.serial, 0, 0, result.sampled_mip, 1, &mip, &generation, &state)
		    && generation == result.requested && SUCCEEDED(result.readback->Map(0, &range, &mapped))) {
			memcpy(&result.value, static_cast<const BYTE*>(mapped) + result.offset, sizeof(hash));
			D3D12_RANGE no_writes{};
			result.readback->Unmap(0, &no_writes);
			result.completed = result.requested;
			result.completed_upload = result.requested_upload;
			result.completed_mip = result.sampled_mip;
		}
		result.fence = 0;
		result.readback.Reset();
	}
	if (result.completed) {
		UINT mip;
		UINT64 generation, invalidated;
		LONG state;
		if (!Dx12DHashMip(result.source, result.serial, 0, 0, result.completed_mip, 1,
			&mip, &generation, &state, &invalidated) || invalidated > result.completed) {
			result.completed = result.completed_upload = 0;
			result.value = 0;
		}
	}
	hash = result.value;
	pending = !result.completed && result.fence;
	return result.completed != 0;
}

void Dx12SubmitTextureDHashes(ID3D12CommandQueue *queue, const std::vector<Dx12DHashRequest> &requests)
{
	ComPtr<ID3D12CommandQueue> previous;
	DHashBatch batch;
	for (const auto &r : requests) {
		auto result = r.result.lock();
		auto capture = r.capture.lock();
		const bool update_cache = result && !result->fence && (!result->completed || r.rehash);
		if (!capture && !update_cache)
			continue;
		UINT mip;
		UINT64 generation, upload_version;
		LONG state;
		if (!Dx12DHashMip(r.source.Get(), r.serial, r.preferred, capture ? 0 : result->completed_upload, r.first, r.count,
			&mip, &generation, &state, nullptr, &upload_version) || state == DX12_STATE_UNKNOWN)
			continue;
		if (capture) {
			if (result && ((result->fence && result->requested == generation && result->sampled_mip == mip) ||
			    (!result->fence && result->completed == generation && result->completed_mip == mip))) {
				capture->snapshot(*result);
				continue;
			}
			if (!update_cache)
				result = capture;
		} else if (generation == result->completed)
			continue;
		if (queue != dx12_shim->queue) {
			// The submission lock keeps the game's next signal or wait behind this read.
			// Do not put the presentation queue behind an unresolved scene wait.
			const auto desc = queue->GetDesc();
			if (desc.Type != D3D12_COMMAND_LIST_TYPE_DIRECT || desc.NodeMask > 1 ||
			    Dx12ShimQueueUnordered(queue) || !Dx12QueueCanDrain(queue))
				return;
			previous = dx12_shim->queue;
			if (!Dx12ShimSetQueue(queue))
				return;
		}
		if (!batch.output) {
			const UINT64 bytes = requests.size() * DHashBatch::stride;
			if (!buffer(dx12_shim->device, bytes, true, batch.output) || !buffer(dx12_shim->device, bytes, false, batch.readback))
				break;
		}
		if (batch.record(*result, r, mip, static_cast<D3D12_RESOURCE_STATES>(state))) {
			result->requested = generation;
			result->requested_upload = upload_version;
			result->sampled_mip = mip;
			if (capture && capture != result)
				capture->snapshot(*result);
		}
	}
	if (batch.bytes)
		batch.submit();
	if (previous && !Dx12ShimSetQueue(previous.Get()))
		Dx12LogInfo("Could not restore queue %p after texture hashing, retrying at present\n", previous.Get());
}
