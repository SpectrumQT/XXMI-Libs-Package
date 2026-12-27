#pragma once

#include "ShimObjects.h"

// Everything the engine has bound on the shim context. D3D11 holds a
// reference on whatever is bound, and so does this.
struct ShimStageState {
	ID3D11DeviceChild *shader;
	// A mod set no shader, as with gs = null, which is not the same as
	// shader being NULL for the game's being kept
	bool shader_unbound;
	ID3D11Buffer *cbs[SHIM_CBV_SLOTS];
	// In constants of 16 bytes. A count of 0 is the whole buffer.
	UINT cb_first[SHIM_CBV_SLOTS];
	UINT cb_count[SHIM_CBV_SLOTS];
	ID3D11ShaderResourceView *srvs[SHIM_SRV_SLOTS];
	ID3D11SamplerState *samplers[SHIM_SAMPLER_SLOTS];
	// A bit per slot of cbs and srvs that has something bound, for going
	// through the few that do
	UINT cb_mask;
	UINT cb_unbound;
	UINT srv_mask[(SHIM_SRV_SLOTS + 31) / 32];
	// A bit per slot of srvs a mod set none at, as with a resource whose
	// file is missing, which D3D11 reads as zeros: not the same as nothing
	// set there for the game's being kept
	UINT srv_unbound[(SHIM_SRV_SLOTS + 31) / 32];
};

struct TextureOverride;
class ResourceCopyOperation;

struct SkinBindingSource {
	const TextureOverride *override;
	const ResourceCopyOperation *command;
	bool operator==(const SkinBindingSource &) const = default;
};

struct ShimState {
	ShimStageState stages[DX12_STAGE_COUNT];
	ID3D11UnorderedAccessView *cs_uavs[SHIM_UAV_SLOTS];
	// Those of the output merger, by register
	ID3D11UnorderedAccessView *om_uavs[SHIM_UAV_SLOTS];

	ID3D11RenderTargetView *rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
	ID3D11DepthStencilView *dsv;
	UINT game_rtv_limit;
	ID3D11BlendState *blend;
	FLOAT blend_factor[4];
	UINT sample_mask;
	ID3D11DepthStencilState *depth_stencil;
	UINT stencil_ref;
	ID3D11RasterizerState *rasterizer;

	D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
	UINT viewport_count;
	D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
	UINT scissor_count;

	ID3D11InputLayout *input_layout;
	D3D11_PRIMITIVE_TOPOLOGY topology;
	ID3D11Buffer *vbs[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
	UINT vb_strides[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
	UINT vb_offsets[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
	ID3D11Buffer *ib;
	DXGI_FORMAT ib_format;
	UINT ib_offset;
	SkinBindingSource skin_ib, skin_uv;
	// A mod set no index buffer, as with a file of it that is missing,
	// which is not the same as ib being NULL for the game's being kept
	bool ib_unbound;

	// Whether any of these slots was set since the state was last reset,
	// which tells ShimContext::ClearState what it need not go through
	bool samplers_set, vbs_set, targets_set, om_uavs_set;
	// A bit per slot of cs_uavs and om_uavs that has a view. Not kept by
	// ShimContext::Dispatch for the views it lends the shader while it runs.
	UINT64 cs_uav_mask, om_uav_mask;
};

bool Dx12ShimPipelineInit();
D3D12_PRIMITIVE_TOPOLOGY_TYPE Dx12ShimTopologyType(D3D11_PRIMITIVE_TOPOLOGY topology);
D3D12_INDEX_BUFFER_STRIP_CUT_VALUE Dx12ShimStripCut(D3D11_PRIMITIVE_TOPOLOGY topology, DXGI_FORMAT format);
D3D12_RASTERIZER_DESC Dx12ShimRasterizer(const D3D11_RASTERIZER_DESC &state);
struct Dx12CmdState;
void Dx12ShimSetViewports(ID3D12GraphicsCommandList *list, const ShimState &state, const Dx12CmdState *game);
bool Dx12ShimSupportsShaderBindings(const ShimShader *shader);

// Record everything a draw or dispatch with this state needs up to the call
// itself. They return false if it cannot be done, having said why in the log,
// and the call has to be dropped.
class Dx12GameListResources;
bool Dx12ShimPrepareDraw(const ShimState *state, bool indexed, Dx12GameListResources *game = nullptr);
bool Dx12ShimPrepareDispatch(const ShimState *state, Dx12GameListResources *game = nullptr, const ShimView *overwrite = nullptr);

// Under the shim lock, once a frame: after a config load, has the compute
// pipelines of its CustomShader sections made on another thread
void Dx12ShimMakeComputePipelinesAhead();

// Drops the pipeline states made with a shader or input layout that is going
// away
void Dx12ShimForgetPipelines(UINT64 id);


// A view of nothing, of the dimension a shader declares (ShimShader::srv_dimension)
bool Dx12ShimNullSrv(BYTE dimension, UINT16 buffer, D3D12_CPU_DESCRIPTOR_HANDLE handle);
bool Dx12ShimNullUav(BYTE dimension, UINT16 buffer, D3D12_CPU_DESCRIPTOR_HANDLE handle);
