#pragma once

#include <cstdint>
#include <d3d12.h>

inline UINT Dx12IndexWidth(DXGI_FORMAT format)
{
	return format == DXGI_FORMAT_R16_UINT ? 2 : format == DXGI_FORMAT_R32_UINT ? 4 : 0;
}

inline bool Dx12ContainsIndices(const D3D12_INDEX_BUFFER_VIEW &view, UINT start, UINT count)
{
	const UINT width = Dx12IndexWidth(view.Format);
	const UINT64 end = UINT64(start) + count;
	return width && view.BufferLocation && !(view.BufferLocation % width) && end <= view.SizeInBytes / width &&
		end * width <= UINT64_MAX - view.BufferLocation;
}
