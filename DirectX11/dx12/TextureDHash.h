#pragma once

#include <d3d11.h>
#include <cstdint>
#include <memory>
#include <vector>
#include <d3d12.h>
#include <wrl/client.h>

struct Dx12DHashResult;
bool Dx12GetTextureDHash(ID3D11Resource *resource, ID3D11View *view, UINT preferred, bool rehash,
	uint64_t &hash, bool &pending, std::shared_ptr<Dx12DHashResult> *capture = nullptr);
bool Dx12ReadTextureDHash(Dx12DHashResult &result, uint64_t &hash, bool &pending);

struct Dx12DHashRequest {
	std::weak_ptr<Dx12DHashResult> result;
	Microsoft::WRL::ComPtr<ID3D12Resource> source;
	UINT64 serial;
	DXGI_FORMAT format;
	UINT first, count, preferred, mapping;
	bool rehash, placed;
	std::weak_ptr<Dx12DHashResult> capture;

	bool overlaps(ID3D12Resource *resource, UINT mip) const {
		return source.Get() == resource && (mip == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ||
			(mip >= first && mip - first < count));
	}
};

void Dx12SubmitTextureDHashes(ID3D12CommandQueue *queue, const std::vector<Dx12DHashRequest> &requests);
