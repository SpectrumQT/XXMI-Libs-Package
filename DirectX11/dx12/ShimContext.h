#pragma once

#include "ShimPipeline.h"

class Dx12GraphicsCommandList;

// The D3D11 immediate context the engine works through. Binding calls only
// record what was bound: D3D12 wants it all at once, as a pipeline state and
// tables of descriptors, so it is put together when something is drawn.
class ShimContext final : public ID3D11DeviceContext1
{
public:
	volatile LONG mRef;
	ShimPrivateData mPrivate;
	// What the frame's own command lists have bound, and what the mods
	// bind for a draw of the game: the engine starts on each of those with
	// a context that has nothing of the frame's on it. See DrawPath.
	ShimState mFrameState, mScopeState;
	ShimState *mState;
	// Set by whatever changes a binding, for the draw path to tell whether
	// a draw left mScopeState as it found it
	bool mChanged;
	UINT64 mRecordedDispatches = 0;

	bool DrawApart(bool indexed, UINT count, UINT instances, UINT start, INT base_vertex, UINT start_instance,
		Dx12GameListResources *game = nullptr);
	void RecordDispatch(UINT x, UINT y, UINT z);
	static bool DispatchOnList(const ShimState *state, Dx12GraphicsCommandList *game_list, UINT x, UINT y, UINT z,
		const ShimView *overwrite = nullptr);
	static void CopyTextureOnShimList(ShimResource *dst, ShimResource *src);
	static void CopyBuffer(ShimBuffer *target, UINT64 dst_offset, ShimBuffer *source, UINT64 src_offset, UINT64 size);

	ShimContext();

	// What ClearState leaves, without releasing what was bound
	void ResetState();

	void SetShader(Dx12ShaderStage stage, ID3D11DeviceChild *shader);
	void GetShader(Dx12ShaderStage stage, ID3D11DeviceChild **shader, UINT *class_instances);
	void SetConstantBuffers(Dx12ShaderStage stage, UINT start, UINT count, ID3D11Buffer *const *buffers,
			const UINT *first, const UINT *constants);
	void GetConstantBuffers(Dx12ShaderStage stage, UINT start, UINT count, ID3D11Buffer **buffers,
			UINT *first, UINT *constants);
	void SetShaderResources(Dx12ShaderStage stage, UINT start, UINT count, ID3D11ShaderResourceView *const *views);
	void SetComputeUavs(UINT start, UINT count, ID3D11UnorderedAccessView *const *views);
	void SetVertexBuffers(UINT start, UINT count, ID3D11Buffer *const *buffers, const UINT *strides, const UINT *offsets);
	void SetIndexBuffer(ID3D11Buffer *buffer, DXGI_FORMAT format, UINT offset);
	void GetShaderResources(Dx12ShaderStage stage, UINT start, UINT count, ID3D11ShaderResourceView **views);
	// Borrowed for immediate use under the shim lock, before another lookup or binding change.
	ID3D11Resource *BorrowDx12PixelResource(UINT slot);
	ID3D11Buffer *BorrowVertexBuffer(UINT slot, UINT *stride, UINT *offset);
	ID3D11Buffer *BorrowIndexBuffer(DXGI_FORMAT *format, UINT *offset);
	// False while a buffer other than the game's is bound at the slot.
	bool ReadGameConstant(Dx12ShaderStage stage, UINT slot, UINT byte_offset, void *data, UINT bytes);
	void SetSamplers(Dx12ShaderStage stage, UINT start, UINT count, ID3D11SamplerState *const *samplers);
	void GetSamplers(Dx12ShaderStage stage, UINT start, UINT count, ID3D11SamplerState **samplers);

	bool IsOutput(const ShimView *input);
	void UnbindInput(const ShimView *output);
	void SetRenderTargets(UINT count, ID3D11RenderTargetView *const *views, ID3D11DepthStencilView *depth_stencil);

#include "generated/ShimContext.decl.inl"
};
