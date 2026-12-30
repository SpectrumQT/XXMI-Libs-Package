#pragma once

#include <array>
#include <condition_variable>
#include <mutex>
#include <atomic>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "Dx12Common.h"
#include "DxilMetadata.h"
#include "../ShaderRecovery.h"
#include "../../ShaderFingerprint/Container.h"

std::span<const BYTE> Dx12DxilProgram(const D3D12_SHADER_BYTECODE &bytecode);

// What a pipeline state or root signature was created from cannot be read
// back from the object, so it is recorded when the device proxy creates one:
// the shaders of a pipeline, identified by the same hash of their bytecode
// that HackerDevice uses for D3D11 shaders, and the layout of a root
// signature, which is what maps a shader register to a root argument.
//
// The records are keyed by the address of the object and go away with it. A
// pointer returned by the Find functions is good for as long as the object is
// alive, which the game guarantees for anything set on a command list that is
// still being recorded.

enum Dx12ShaderStage {
	DX12_STAGE_VS,
	DX12_STAGE_PS,
	DX12_STAGE_GS,
	DX12_STAGE_HS,
	DX12_STAGE_DS,
	DX12_STAGE_CS,
	DX12_STAGE_COUNT
};
extern const char *const dx12_stage_names[DX12_STAGE_COUNT];

const UINT DX12_CB_SIZES = 16;

enum : UINT16 {
	DX12_BUFFER_RAW = 0xffff,
	DX12_BUFFER_UINT = 0xfffe,
	DX12_BUFFER_SINT = 0xfffd,
	DX12_BUFFER_FLOAT = 0xfffc,
};
UINT16 Dx12BufferBinding(D3D_SHADER_INPUT_TYPE type, D3D_RESOURCE_RETURN_TYPE component, UINT stride);
enum class ShaderResourceType : uint8_t;

struct Dx12RawRead {
	unsigned uav, srv;
};

// Returns the target count, with all slots marked writable if the signature is missing.
UINT Dx12ReadPixelTargets(const void *bytecode, size_t size, UINT &mask);

struct Dx12ShaderInfo {
	struct Dx12ShaderSource *source = nullptr;
	UINT32 checksum = 0;
	struct DxilPatchState *patch_state = nullptr;
	UINT64 hash;
	Dx12ShaderStage stage;
	UINT32 size;
	// DXIL (shader model 6) as opposed to the DXBC that D3D11 also takes
	bool dxil;
	bool optional_patch_textures = false;
	std::shared_ptr<const std::vector<DxilRayQuery>> queries;
	std::shared_ptr<const DxilSkinCache> skin_cache;
	std::shared_ptr<const DxilVertexFetch> vertex_fetch;
	std::span<const Dx12RawRead> raw_reads;
	// Whether the registers below could be read from the shader: PSV0
	// for DXIL, RDEF for DXBC
	bool reflected;
	const struct ShaderBindings *bindings = nullptr;
	const std::string *declarations = nullptr;
	// An SRV range without an upper bound. Any register may be read.
	bool unbounded_srv;
	// Whether this vertex shader actually reads POSITION0.
	bool reads_position;
	bool reads_attribute0;
	// A view register the masks below have no bit for: of another space
	// than 0, or past what they reach
	bool unmasked;
	// A UAV in any register space, including one outside the mask below.
	bool has_uav;
	// Registers of space 0 the shader declares: t0-t127, b0-b63, u0-u63
	UINT64 srv[2];
	// Unlike srv, this excludes original slots removed by a DXIL patch.
	std::array<UINT64, 2> retained_textures{};
	// The dimensions of SRVs added to a patched DXIL shader, and of SRVs in
	// a mod shader, for a null descriptor where the draw binds nothing.
	BYTE srv_dimension[128] = {};
	UINT16 srv_buffer[128] = {};
	UINT64 cbv;
	UINT64 uav;
	UINT samplers;
	BYTE uav_dimension[64] = {};
	UINT16 uav_buffer[64] = {};
	// How many bytes the shader declares for the constant buffers b0-b15 of
	// space 0, which is all that tells where a buffer bound by address
	// ends. 0 where it has none or that could not be read.
	UINT32 cb_bytes[DX12_CB_SIZES];
	// How many render targets a pixel shader writes
	UINT32 targets;
	UINT target_mask = 0xff;
	DxilInputRows input_rows;
	DxilTargetIds target_ids;
	const BYTE *bytecode;
	ShaderResourceType srv_types[128] = {};
};

struct Dx12RootRange {
	D3D12_DESCRIPTOR_RANGE_TYPE type;
	UINT base;
	// UINT_MAX if unbounded
	UINT count;
	UINT space;
	D3D12_DESCRIPTOR_RANGE_FLAGS flags;
	// In descriptors from the start of the table
	UINT offset;
};

struct Dx12RootParameter {
	D3D12_ROOT_PARAMETER_TYPE type;
	D3D12_SHADER_VISIBILITY visibility;
	// Root descriptors and constants
	UINT reg;
	UINT space;
	UINT constant_offset = 0, constant_count = 0;
	UINT64 constant_mask(UINT offset, UINT count) const
	{
		if (!count || offset >= constant_count || count > constant_count - offset)
			return 0;
		return (UINT64_MAX >> (D3D12_MAX_ROOT_COST - count)) << (constant_offset + offset);
	}
	// Descriptor tables
	std::vector<Dx12RootRange> ranges;
};

// Registers of space 0 that shaders of a mod read and a root signature of the
// game has nothing for, by stage
struct Dx12ExtraRegisters {
	UINT64 srv[DX12_STAGE_COUNT][2];
	UINT64 cbv[DX12_STAGE_COUNT];
	UINT64 uav[DX12_STAGE_COUNT];

	bool operator==(const Dx12ExtraRegisters &) const = default;
};

struct Dx12ExtensionLayout {
	Dx12ExtraRegisters extra;
	std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;

	bool operator==(const Dx12ExtensionLayout &other) const;
};

// The game's root signature with a descriptor table more for each stage that
// has extra registers: the b registers of the stage in ascending order, then
// its t registers, then its u registers, one descriptor each
struct Dx12ExtendedSignature : Dx12ExtensionLayout {
	UINT64 blob_hash;
	bool prepared;
	ID3D12RootSignature *signature;
	// The root parameter of the table of each stage, -1 for none
	int parameters[DX12_STAGE_COUNT];
};

struct Dx12RootSignatureInfo {
	UINT64 uav_parameters = 0;
	std::vector<Dx12RootParameter> parameters;
	D3D12_ROOT_SIGNATURE_FLAGS flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
	UINT cbv_registers[DX12_STAGE_COUNT] = {};
	// Only the location is immutable. Command lists can bind different heaps,
	// table bases and root descriptors through the same signature.
	struct RegisterEntry {
		UINT offset{};
		BYTE stage = DX12_STAGE_COUNT;
		BYTE type{}, reg{}, parameter{};
	};
	mutable std::atomic<RegisterEntry> registers[64]{};
	struct PixelTable {
		UINT offset{};
		UINT parameter = UINT_MAX;
	};
	PixelTable pixel_srvs[32];
	// What it was created from, for Dx12ExtendRootSignature
	std::vector<BYTE> blob;
	// For DrawPath: whether a register is one its shaders can be given
	// something for, with the register it was worked out for. 0 if it
	// has not been.
	mutable volatile LONG ini_params = 0;
	mutable INIT_ONCE static_samplers_once = INIT_ONCE_STATIC_INIT;
	mutable UINT static_samplers[DX12_STAGE_COUNT] = {};
	// A draw keeps a pointer while the preparation worker can append another entry.
	mutable std::deque<Dx12ExtendedSignature> extended;
	mutable std::vector<Dx12ExtensionLayout> invalid_layouts;
	struct FailedLayout {
		Dx12ExtensionLayout layout;
		std::unique_ptr<ShaderRecovery::Ticket> retry;
	};
	mutable std::vector<FailedLayout> failed_layouts;
	mutable std::mutex extension_lock;
	mutable std::condition_variable extension_ready;
	mutable bool extending = false;
	// Shader combinations can outnumber layouts. Evicting a lookup never releases a signature.
	struct ExtensionLookup {
		UINT64 key;
		Dx12ExtendedSignature *extension;
		bool original;
		bool valid;
	};
	mutable std::vector<ExtensionLookup> extension_lookup;

	~Dx12RootSignatureInfo();
};

// S_FALSE means the original signature already covers the requested layout.
ShaderRecovery::Failure Dx12CreationFailure(HRESULT hr);
HRESULT Dx12ExtendRootSignature(const Dx12RootSignatureInfo *info, ID3D12Device *device, Dx12ExtendedSignature *extended);
std::optional<bool> Dx12HasStaticSampler(const Dx12RootSignatureInfo *info, Dx12ShaderStage stage, UINT reg);

struct Dx12InputElement {
	std::string semantic;
	UINT index;
	DXGI_FORMAT format;
	UINT slot;
	UINT offset;
	bool per_instance;
	UINT step_rate;
};

// What DrawPath has worked out about the draws made with a pipeline state,
// kept with it to be found without a lookup. Written with the lock of the
// draw path held and read without: generation is 0 while the rest is being
// written.
struct Dx12DrawFilter {
	volatile LONG generation;
	UINT override_generation;
	bool only_checks;
	bool ib;
	BYTE cb_count;
	BYTE condition_count;
	UINT vbs;
	struct {
		BYTE stage, slot;
	} cbs[8];
	BYTE texture_count;
	struct {
		BYTE stage, slot;
	} textures[16];
	// Bits of the conditions DrawPath watches: the ones that have to be
	// false and the ones that have to be true for only_checks to hold
	UINT64 guards_zero, guards_nonzero;
	// Bit per stage whose shader has a DXIL ShaderRegex patch
	UINT dxil_patched_stages;
	struct ConditionalSlots {
		UINT vbs;
		UINT16 textures;
		BYTE cbs;
		BYTE ib : 1;
		BYTE nonzero : 1;
		BYTE guard : 6;
	} conditions[8];
};

inline D3D12_DEPTH_STENCIL_DESC2 Dx12DefaultDepthStencil(bool enabled)
{
	D3D12_DEPTH_STENCIL_DESC2 desc{};
	desc.DepthEnable = enabled;
	desc.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	desc.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
	desc.FrontFace = desc.BackFace = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
		D3D12_COMPARISON_FUNC_ALWAYS, D3D12_DEFAULT_STENCIL_READ_MASK, D3D12_DEFAULT_STENCIL_WRITE_MASK };
	return desc;
}

struct Dx12DepthStencilAccess {
	UINT tests = D3D12_CLEAR_FLAG_DEPTH;
	UINT writes = D3D12_CLEAR_FLAG_DEPTH;
	bool blocks_color = false;

	static Dx12DepthStencilAccess From(const D3D12_DEPTH_STENCIL_DESC2 &desc)
	{
		Dx12DepthStencilAccess access = {0, 0};
		access.blocks_color = desc.DepthEnable && desc.DepthFunc == D3D12_COMPARISON_FUNC_NEVER;
		if (desc.DepthEnable && !access.blocks_color) {
			access.tests |= D3D12_CLEAR_FLAG_DEPTH;
			if (desc.DepthWriteMask)
				access.writes |= D3D12_CLEAR_FLAG_DEPTH;
		}
		if (desc.StencilEnable) {
			access.tests |= D3D12_CLEAR_FLAG_STENCIL;
			auto writes_stencil = [&](const D3D12_DEPTH_STENCILOP_DESC1 &face) {
				if (!face.StencilWriteMask)
					return false;
				if (face.StencilFunc != D3D12_COMPARISON_FUNC_ALWAYS && face.StencilFailOp != D3D12_STENCIL_OP_KEEP)
					return true;
				if (face.StencilFunc == D3D12_COMPARISON_FUNC_NEVER)
					return false;
				const bool depth_can_fail = desc.DepthEnable && desc.DepthFunc != D3D12_COMPARISON_FUNC_ALWAYS;
				return (depth_can_fail && face.StencilDepthFailOp != D3D12_STENCIL_OP_KEEP)
					|| (!access.blocks_color && face.StencilPassOp != D3D12_STENCIL_OP_KEEP);
			};
			if (writes_stencil(desc.FrontFace) || writes_stencil(desc.BackFace))
				access.writes |= D3D12_CLEAR_FLAG_STENCIL;
		}
		return access;
	}
};

inline UINT Dx12ColorWriteMask(const auto &blend)
{
	UINT mask = 0;
	for (UINT i = 0; i < ARRAYSIZE(blend.RenderTarget); ++i)
		if (blend.RenderTarget[blend.IndependentBlendEnable ? i : 0].RenderTargetWriteMask)
			mask |= 1u << i;
	return mask;
}

struct Dx12PipelineInfo {
	std::shared_ptr<const Dx12ShaderInfo> sources[DX12_STAGE_COUNT];
	std::shared_ptr<ShaderRecovery::Queue> recovery;
	const Dx12ShaderInfo *shaders[DX12_STAGE_COUNT];
	D3D12_DEPTH_STENCIL_DESC2 DepthStencil() const;
	size_t depth_stencil_offset = SIZE_MAX;
	bool default_depth_enabled = false;
	UINT color_writes = 0xff;
	bool blended = false;
	UINT sample_mask = UINT_MAX;
	size_t blend_offset = 0;
	// Whether those are all the shaders it has. Not so with a mesh shader,
	// or where the description could not be read to its end.
	bool shaders_known = true;
	std::vector<Dx12InputElement> input_layout;
	// Bit per vertex buffer slot the input layout reads
	UINT vb_slots = 0;
	UINT instance_slots = 0;
	// Slots with an input that the vertex shader signature actually consumes.
	UINT vb_read_slots = 0;
	bool vb_reads_known = false;
	bool reads_skin_texcoord = false;
	mutable Dx12DrawFilter filter = {};

	// What a graphics pipeline was created from, for creating it again
	// with another input layout or other shaders: a pipeline state stream,
	// or a D3D12_GRAPHICS_PIPELINE_STATE_DESC if not creation_stream. What
	// it points at was the game's and is gone, but for the root signature,
	// which is referenced.
	std::vector<BYTE> creation;
	bool creation_stream = false;
	// Of a stream: its size, how much of it could be read, and the type
	// of the subobject that ended the reading before the end
	UINT stream_bytes = 0, stream_read = 0, stream_stopped_at = 0;
	ID3D12RootSignature *root_signature = NULL;
	struct Variant {
		UINT64 key;
		ID3D12PipelineState *pipeline;
		bool creating;
		bool prepared = false;
		std::unique_ptr<ShaderRecovery::Ticket> retry;
	};
	mutable std::mutex variants_lock;
	mutable std::condition_variable variant_ready;
	mutable std::vector<Variant> variants;
	unsigned queued_generation = UINT_MAX;

	~Dx12PipelineInfo();
};

extern std::atomic<unsigned> dx12_patch_queue_limit;
extern std::atomic<unsigned> dx12_access_stages;
void Dx12PrepareExistingPipelines();

// For the methods creating these objects, on success. ppv is what the game
// asked for, which may be nothing at all.
void Dx12RegisterRootSignature(void **ppvRootSignature, const void *blob, SIZE_T size);
void Dx12RegisterPipeline(void **ppPipelineState, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc,
	const std::shared_ptr<ShaderRecovery::Queue> &recovery);
void Dx12RegisterPipeline(void **ppPipelineState, const D3D12_COMPUTE_PIPELINE_STATE_DESC *desc,
	const std::shared_ptr<ShaderRecovery::Queue> &recovery);
void Dx12RegisterPipeline(void **ppPipelineState, const D3D12_PIPELINE_STATE_STREAM_DESC *desc,
	const std::shared_ptr<ShaderRecovery::Queue> &recovery);

const Dx12PipelineInfo* Dx12FindPipeline(ID3D12PipelineState *pipeline);
HRESULT Dx12CreateShimPipeline(ID3D12Device *device, D3D12_GRAPHICS_PIPELINE_STATE_DESC &desc,
	const D3D12_DEPTH_STENCIL_DESC2 &depth, ID3D12PipelineState **pipeline);
// What a pipeline of the game is made again with. Where nothing is given the
// game's is kept.
struct Dx12VariantTargets {
	D3D12_RT_FORMAT_ARRAY colors;
	DXGI_SAMPLE_DESC samples;
	DXGI_FORMAT depth;
	D3D12_RASTERIZER_DESC rasterizer;
};

struct Dx12PipelineVariantDesc {
	const Dx12VariantTargets *targets;
	D3D12_PRIMITIVE_TOPOLOGY_TYPE topology;
	D3D12_INDEX_BUFFER_STRIP_CUT_VALUE strip_cut;
	// An input layout of a mod, hashed by the caller
	UINT64 layout_hash;
	const D3D12_INPUT_ELEMENT_DESC *elements;
	UINT element_count;
	// Shaders of a mod in place of the game's, with their bytecode set
	const Dx12ShaderInfo *shaders[DX12_STAGE_COUNT];
	// Bit per stage a mod wants no shader for, where the game has one
	UINT removed_stages;
	// In place of the game's root signature, for registers of the mod's
	// shaders the game's has nothing for (Dx12ExtendRootSignature)
	ID3D12RootSignature *root_signature;
	UINT64 root_hash;
	// Output-merger state set by a CustomShader on the shim context
	bool blend_override;
	D3D12_BLEND_DESC blend;
	bool sample_mask_override;
	UINT sample_mask;
	bool depth_stencil_override;
	D3D12_DEPTH_STENCIL_DESC2 depth_stencil;
	// No note in dx12_report.txt if it cannot be made
	bool quiet;
};

// The game's pipeline made again with that. Not referenced: it lives as long
// as the game's does. NULL if it cannot be made, for one because the game's
// shaders were not kept, with why in why_failed if that is given.
ID3D12PipelineState* Dx12PipelineVariant(const Dx12PipelineInfo *info, ID3D12Device *device, const Dx12PipelineVariantDesc *variant,
		const char **why_failed, bool &retry_patch, bool preparing = false);
std::shared_ptr<const Dx12ShaderInfo> Dx12FindShader(UINT64 hash);
std::weak_ptr<const Dx12ShaderInfo> Dx12ShaderOwner(const Dx12ShaderInfo &shader);
std::shared_ptr<ShaderRecovery::Queue> Dx12ShaderQueue(const Dx12ShaderInfo &shader);
const Dx12ShaderInfo *Dx12AnalyzeShader(const Dx12ShaderInfo *shader);
bool Dx12BytecodeIsDxil(const void *bytecode, size_t size);
// Reads resource metadata from a shader container without registering it.
// Returns false when neither PSV0 nor RDEF can be read completely.
bool Dx12ReflectShaderResources(const void *bytecode, size_t size, Dx12ShaderInfo *info, bool *no_heap_handles = nullptr,
		struct ShaderSamplers *samplers = nullptr);

UINT Dx12TexcoordRegister(const std::vector<Dx12SignatureElement> &inputs, UINT index);
// Whether any shader the game has made a graphics pipeline of so far is DXIL,
// which a shader of a mod drawn with that pipeline has to be as well
bool Dx12GameHasDxilShaders();
size_t Dx12GetShaders(size_t cursor, std::vector<std::shared_ptr<const Dx12ShaderInfo>> *found);
const Dx12RootSignatureInfo* Dx12FindRootSignature(ID3D12RootSignature *signature);
void Dx12ReleaseRetiredRootSignatures();

void Dx12GetPipelineCounts(size_t *pipelines, size_t *root_signatures, size_t *shaders);
