#pragma once

#include <d3d11_1.h>
#include <atomic>
#include <optional>
#include <span>

#include "Dx12CommandList.h"
#include "../DrawCallInfo.h"

struct ShimResource;
struct ShimState;
class ShimDepthStencilState;

// What HackerContext does around every Draw and Dispatch of a D3D11 game, for
// the draws and dispatches a D3D12 game records: run the [ShaderOverride]
// sections of the shaders in use, with everything those can do from there.
//
// D3D12 has no context whose bindings the engine could read and change, so
// for the duration of one such call the shim context stands in for it (a
// "scope"):
//
//   - What the engine asks it for (ps-t0, vb0, ib, ...) is answered from
//     what the game has set on the command list, as D3D11 objects made up
//     for the purpose. Game texture references carry the resource identity
//     and serial number. GPU access requires a known state on this list.
//   - What the engine binds stays with the shim context and is applied to the
//     game's list when something is drawn: the game's own call, unless
//     handling = skip said otherwise, and any draw of the mod's. Those use the
//     game's pipeline state, so a mod's buffers have to be laid out like the
//     ones they replace.
//   - Afterwards the list is put back the way the game left it.
//
// A compute shader of a mod normally goes to our own list, which is executed
// before the game's. Copies and dispatches that consume the draw's skinned
// vertices run on the game's list after skinning.
// A mod can read a constant buffer of the game, as those are
// filled in by the time the game binds them. What it writes that a draw of
// the game recorded earlier uses is written to another resource, so that the
// draw keeps what it had (ShimRenameResource). In place of a dispatch of the
// game it has the game's constant buffers where it bound none, and for the
// buffers the game's shader writes a buffer of ours each
// (Dx12ScopeWrittenBuffer).
//
// Draws that inherit game stages use a variant of the game pipeline and
// its root signature. A draw with its own vertex and pixel shaders can use
// the shim pipeline on the game's list when it needs the current scene.

// Whether any draw could be of interest at all. Read without the lock by the
// threads recording, like dx12_draw_generation, which changes when what was
// worked out for a pipeline state no longer holds.
extern volatile bool dx12_draw_path_active;
extern std::atomic<UINT> dx12_draw_generation;

bool Dx12DrawPipelineWanted(Dx12GraphicsCommandList *list);

// Dx12FindPipeline and Dx12FindRootSignature for what is set on the list.
// Those take a lock that the threads recording would share for every draw.
static inline const Dx12PipelineInfo* Dx12ListPipeline(Dx12GraphicsCommandList *list)
{
	ID3D12PipelineState *pipeline = list->mState.pipeline;

	if (list->mInfoPipeline != pipeline) {
		Dx12GraphicsCommandList::PipelineMemo *memo = list->MemoOf(pipeline);

		if (!pipeline || memo->pipeline != pipeline) {
			memo->pipeline = pipeline;
			memo->info = pipeline ? Dx12FindPipeline(pipeline) : NULL;
			memo->wanted_generation = 0;
		}
		list->mInfo = memo->info;
		list->mInfoPipeline = pipeline;
	}
	return list->mInfo;
}

static inline const Dx12RootSignatureInfo* Dx12ListRootSignature(Dx12GraphicsCommandList *list, bool compute)
{
	ID3D12RootSignature *signature = compute ? list->mState.compute.signature : list->mState.graphics.signature;

	if (list->mInfoSignature[compute] != signature) {
		list->mSignatureInfo[compute] = signature ? Dx12FindRootSignature(signature) : NULL;
		list->mInfoSignature[compute] = signature;
	}
	return list->mSignatureInfo[compute];
}

// The check every draw of the game pays for
static inline bool Dx12DrawWanted(Dx12GraphicsCommandList *list)
{
	if (!dx12_draw_path_active)
		return false;
	if (list->mWantedPipeline != list->mState.pipeline || list->mWantedGeneration != dx12_draw_generation)
		return Dx12DrawPipelineWanted(list);
	return list->mWanted;
}

// For the list proxy. True if the call was dealt with, which includes making
// it: the proxy then has nothing left to do.
bool Dx12Draw(Dx12GraphicsCommandList *list, bool indexed, UINT count, UINT instances, UINT start,
		INT base_vertex, UINT start_instance);
struct Dx12IndirectCommand {
	const Dx12IndirectSignature &info;
	ID3D12CommandSignature *signature;
	UINT maximum;
	ID3D12Resource *arguments;
	UINT64 offset;
	ID3D12Resource *count;
	UINT64 count_offset;

	void Issue(Dx12GraphicsCommandList *list, bool modified = false) const;
	void Log(FILE *file) const;
};

bool Dx12Dispatch(Dx12GraphicsCommandList *list, UINT x, UINT y, UINT z, const Dx12IndirectCommand *indirect = nullptr);
// The draws and dispatches of the list that were not stopped for are counted
// on it, and handed on here: before the engine is asked about one that is, and
// when the list is closed
void Dx12FlushFastDraws(Dx12GraphicsCommandList *list);

extern volatile UINT dx12_standins_live;
extern volatile LONG dx12_tracked_skins_live;
inline bool Dx12TrackGameWrites()
{
	return dx12_standins_live || dx12_tracked_skins_live;
}
void Dx12GameBufferWritten(Dx12GraphicsCommandList *list, ID3D12Resource *resource, UINT64 offset = 0, UINT64 bytes = 0);
void Dx12GameBufferCleared(Dx12GraphicsCommandList *list, ID3D12Resource *resource, const Dx12DescriptorSlot &view);
void Dx12GameDispatched(Dx12GraphicsCommandList *list, bool unknown_writes = false);
// A bundle's dispatches write when it is executed. Dx12BundleDispatched after
// each is recorded works out what it can write, from what the bundle set
// itself; Dx12BundleExecuted, as the bundle is executed, has the buffers of
// ours that stood in for those, or for all where that was not known, stand
// in no longer.
void Dx12BundleDispatched(Dx12GraphicsCommandList *bundle);
void Dx12BundleExecuted(Dx12GraphicsCommandList *list, Dx12GraphicsCommandList *bundle);

// Once per frame of the game (dx12/PresentPass.cpp), with the lock of Bridge.h
// held
void Dx12DrawPathFrameEnded();
void Dx12ClearVisitedShaders();
void Dx12RelinkShader(const struct Dx12ShaderInfo *shader);
// After the configuration was read again, which threw away what was worked
// out for the game's shaders
void Dx12DrawPathConfigReloaded();
void Dx12PreparePatchedPipeline(const Dx12PipelineInfo *info, ID3D12DeviceChild *owner);
// After command lists were run outside of a draw and of the above, with the
// lock still held: they may have assigned to what the draws not stopped for
// go by
void Dx12DrawPathEngineRan();

// For the key that compares against the game as it is without us: whether
// nothing of the mods is to reach a frame, neither through the game's draws
// nor at present
extern bool dx12_mods_disabled;
void Dx12ToggleMods();
// A list of ours failed to close: mods stay off until the game restarts, as
// what failed would fail again
void Dx12ModsFaulted(HRESULT hr);

// The engine's half of a scope, for a draw that is not on a D3D12 list: of a
// Vulkan game (vk/VkDrawPath), which answers what the functions below are
// asked while it has one open. With the lock of Bridge.h held.
void Dx12OpenForeignScope();
void Dx12CloseForeignScope();

// What tells such a draw is not worth stopping for, as far as that is the
// same for it: whether the command lists of its shaders, by Dx12ShaderStage
// and 0 for none, can do nothing but ask for the TextureOverride sections of
// what the filter then lists. Worked out with the lock held, if what the
// filter has is not of the configuration as it is, and asked without.
void Dx12WorkOutFilter(Dx12DrawFilter *filter, const UINT64 *shader_hashes);
bool Dx12FilterOnlyChecks(const Dx12DrawFilter *filter, Dx12DrawFilter *worked_out);

// For the shim context. All but the first are only for while a scope is open,
// and what they return is not referenced.
bool Dx12InDrawScope();
Dx12GraphicsCommandList *Dx12ScopeCommandList();
bool Dx12ShaderStageFromType(wchar_t shader_type, Dx12ShaderStage *stage);

// A range of the game's constant buffer at the register, read on the CPU
// while the call is recorded. Only initialized root constants or CPU-visible
// ranges within the shader's declaration and the current binding are readable.
bool Dx12ScopeReadConstant(Dx12ShaderStage stage, UINT slot, UINT byte_offset, ID3D11Buffer *bound, void *data, UINT bytes);
// Whether the game's pipeline has a shader for the stage
bool Dx12ScopeHasShader(Dx12ShaderStage stage);
D3D12_DEPTH_STENCIL_DESC2 Dx12DrawDepthStencilState(const ShimDepthStencilState *state, bool inherit_pipeline);
UINT Dx12DrawColorWrites(const ShimState &mod, bool inherit_pipeline);
bool Dx12DrawHasSamples(const ShimState &mod, bool inherit_pipeline);
bool Dx12ScopeRegionHash(ID3D11Buffer *buffer, UINT offset, UINT bytes, uint32_t *hash);
uint32_t ScopeMeshHash(ID3D11Buffer *buffer, DrawCallInfo &call, DXGI_FORMAT index_format, UINT stride);
ID3D11Buffer* Dx12ScopeVertexBuffer(UINT slot, UINT *stride);
// Once a command depends on the current scene or a game-list write,
// subsequent commands in the scope must follow it on the same list.
Dx12GraphicsCommandList* Dx12ScopeGameList(const ShimResource *resource = nullptr);
Dx12GraphicsCommandList* Dx12ScopeShaderList(const ShimState &state, Dx12ShaderStage index);
bool Dx12ScopeGameListReady();
void Dx12ScopeGameListFailed();
void Dx12ScopeFailedUavs(ID3D11UnorderedAccessView *const *uavs, UINT64 used, bool on_game_list);
ID3D12Resource* Dx12ScopeSkinSource(UINT64 va, UINT64 *bytes);
ID3D12Resource* Dx12ScopeSkinInput(ID3D11ShaderResourceView *srv, UINT64 *offset, UINT64 *bytes);
bool Dx12ScopeDescriptors(D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count,
		D3D12_CPU_DESCRIPTOR_HANDLE *cpu, D3D12_GPU_DESCRIPTOR_HANDLE *gpu, ID3D12DescriptorHeap **heap);
bool Dx12ScopeBeginPipelineChange();
void Dx12ScopeRestorePipeline(bool compute);
struct Dx12ResourceInfo;
uint32_t Dx12PickTextureHash(const Dx12ResourceInfo *info, const struct PaletteDeclaration *range = nullptr);
struct Dx12SkinPixelTable {
	Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> shadow;
	D3D12_GPU_DESCRIPTOR_HANDLE bound{};
};
std::optional<ID3D12Resource*> Dx12SkinTexture(Dx12GraphicsCommandList *list, UINT parameter, UINT offset, class CustomResource *source,
		D3D12_SHADER_RESOURCE_VIEW_DESC &view, Dx12SkinPixelTable &table);
bool Dx12CanRestoreCompute(Dx12GraphicsCommandList *list);
void Dx12RestoreCompute(Dx12GraphicsCommandList *list, ID3D12PipelineState *graphics_override = nullptr);
ID3D11Buffer* Dx12ScopeStreamOutput();
ID3D11Buffer* Dx12ScopeIndexBuffer(DXGI_FORMAT *format);
struct TextureOverride;
class ResourceCopyOperation;
void Dx12NoteSkinBinding(bool index, const TextureOverride *override, const ResourceCopyOperation *binding);
const TextureOverride *Dx12SetSkinDrawOverride(const TextureOverride *override);
bool Dx12InSkinDispatch();
bool Dx12MatchesSkinOutput(uint32_t output, uint32_t blend);
uint32_t Dx12LodBlend(uint32_t checked_uv);
void Dx12SkipSkinPosition(const TextureOverride *override);
void Dx12CheckSkinPosition();
const SkinTexcoord *Dx12SkinTexcoord(const TextureOverride *override);
bool Dx12SkinCheckNeedsNativeWeights(UINT slot);
void Dx12NoteSkinVertexWrite(UINT slot, bool was_unbound);

class Dx12InferredSkinOverride {
	bool was_inferred = false;
	bool matched = false;
public:
	Dx12InferredSkinOverride(UINT slot, const TextureOverride *override);
	~Dx12InferredSkinOverride();
	bool Skip() const;
};

class Dx12NativeSkinWeightCheck {
	struct Binding {
		ID3D11Buffer *buffer = nullptr;
		UINT stride, offset;
	};
	Binding saved[2];
public:
	explicit Dx12NativeSkinWeightCheck(UINT slot);
	~Dx12NativeSkinWeightCheck();
	Dx12NativeSkinWeightCheck(const Dx12NativeSkinWeightCheck &) = delete;
	Dx12NativeSkinWeightCheck &operator=(const Dx12NativeSkinWeightCheck &) = delete;
	bool Active() const { return saved[1].buffer != nullptr; }
};
ID3D11Buffer* Dx12ScopeConstantBuffer(Dx12ShaderStage stage, UINT slot);
ID3D11ShaderResourceView* Dx12ScopeShaderResource(Dx12ShaderStage stage, UINT slot);
DXGI_FORMAT Dx12ScopePixelFormat(UINT slot);
bool Dx12MaterialDescriptorsCurrent(UINT slots);
ID3D11Resource* Dx12ScopePixelResource(UINT slot);
ID3D11RenderTargetView* Dx12ScopeRenderTarget(UINT slot);
ID3D11DepthStencilView* Dx12ScopeDepthStencil();
ID3D11UnorderedAccessView* Dx12ScopeUnorderedAccess(Dx12ShaderStage stage, UINT slot);
// For a compute shader of a mod that writes what the game has at the
// register: a view of a buffer of ours that stands in for the game's. NULL if
// there is nothing a mod could write.
ID3D11UnorderedAccessView* Dx12ScopeWrittenBuffer(UINT slot);
ShimResource *Dx12WrittenDeltas(const Dx12Ray::BufferSpan &span, UINT64 writer);
bool Dx12CanBatchDraws();
void Dx12ScopeDrawBatch(bool indexed, std::span<const ModDraw> draws);
void Dx12ScopeDraw(bool indexed, UINT count, UINT instances, UINT start, INT base_vertex, UINT start_instance);
void Dx12ScopeUnsupported(const char *what);
// For a ps-s0 = ... line of a mod, which only does something on D3D11 so far
void Dx12SamplerBindingIgnored(const wchar_t *ini_line);
bool Dx12ScopeCanBindSampler(wchar_t shader_type, UINT slot);
// Once a dispatch of a mod made it to our list, or was dropped: only the
// first leaves what Dx12ScopeWrittenBuffer gave out written
void Dx12ScopeDispatched(bool recorded);
