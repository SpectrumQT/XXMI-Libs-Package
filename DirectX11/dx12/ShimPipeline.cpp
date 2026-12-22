#include "ShimPipeline.h"

#include <bit>

#include <array>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <tuple>
#include <unordered_map>
#include <DirectXTex.h>

#include "DrawPath.h"
#include "HashDump.h"
#include "ResourceTracker.h"
#include "ShimDevice.h"
#include "util.h"
#include "../CommandList.h"
#include "../profiling.h"
#include "../ShaderStats.h"

// The shaders of mods are D3D11 shaders: every stage has its own registers,
// all in space 0, and binds by slot. The root signature for a set of them
// mirrors that with up to three descriptor tables per stage and a shared
// UAV table. An SRV table contains only the registers the shader declares.
//
// The order of the root parameters is the order of for_each_table.

const Dx12ShaderStage graphics_stages[] = { DX12_STAGE_VS, DX12_STAGE_PS, DX12_STAGE_GS, DX12_STAGE_HS, DX12_STAGE_DS };

struct RootKey {
	using SrvMask = std::array<UINT64, 2>;
	std::array<BYTE, DX12_STAGE_COUNT> cbvs;
	std::array<BYTE, DX12_STAGE_COUNT> samplers;
	std::array<SrvMask, DX12_STAGE_COUNT> srv_masks;
	BYTE uavs;
	bool input_assembler;

	bool operator<(const RootKey &other) const
	{
		return std::tie(input_assembler, uavs, cbvs, samplers, srv_masks)
			< std::tie(other.input_assembler, other.uavs, other.cbvs, other.samplers, other.srv_masks);
	}
};

struct PipelineKey {
	// Of the shaders by stage, then the input layout. 0 for none.
	UINT64 ids[DX12_STAGE_COUNT + 1];
	D3D11_BLEND_DESC blend;
	D3D11_RASTERIZER_DESC rasterizer;
	D3D11_DEPTH_STENCIL_DESC depth_stencil;
	UINT sample_mask;
	DXGI_FORMAT rtv_formats[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
	UINT rtv_count;
	DXGI_FORMAT dsv_format;
	DXGI_SAMPLE_DESC samples;
	D3D12_PRIMITIVE_TOPOLOGY_TYPE topology;
	D3D12_INDEX_BUFFER_STRIP_CUT_VALUE strip_cut;

	bool operator==(const PipelineKey &other) const
	{
		return !memcmp(this, &other, sizeof(*this));
	}
};

struct PipelineKeyHash {
	size_t operator()(const PipelineKey &key) const
	{
		return crc32c_hw(0, &key, sizeof(key));
	}
};

struct ComputePipeline {
	RootKey root;
	ID3D12RootSignature *signature;
	ID3D12PipelineState *pipeline;
};

static std::map<RootKey, ID3D12RootSignature*> root_signatures;
// A NULL pipeline is one that could not be created, which is not tried again
static std::unordered_map<PipelineKey, ID3D12PipelineState*, PipelineKeyHash> pipelines;
// By the id of the compute shader
static std::map<UINT64, ComputePipeline> compute_pipelines;

static D3D12_CPU_DESCRIPTOR_HANDLE default_sampler;
static D3D12_CPU_DESCRIPTOR_HANDLE null_rtv;
static HRESULT (WINAPI *serialize_root_signature)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);

static void log_once(bool *reported, const char *message)
{
	if (*reported)
		return;
	*reported = true;
	Dx12LogInfo("*** %s\n", message);
}

bool Dx12ShimPipelineInit()
{
	D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
	D3D12_SAMPLER_DESC sampler = {};
	HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");

	// Not linked against, or our DLL would bring d3d12.dll into every game
	*(FARPROC*)&serialize_root_signature = d3d12 ? GetProcAddress(d3d12, "D3D12SerializeRootSignature") : NULL;
	if (!serialize_root_signature) {
		Dx12LogInfo("*** No D3D12SerializeRootSignature, mods will not be applied\n");
		return false;
	}

	// What D3D11 samples with when no sampler is bound
	sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sampler.MaxAnisotropy = 1;
	sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
	sampler.BorderColor[0] = sampler.BorderColor[1] = sampler.BorderColor[2] = sampler.BorderColor[3] = 1.0f;
	sampler.MinLOD = -FLT_MAX;
	sampler.MaxLOD = FLT_MAX;
	default_sampler = Dx12ShimAllocDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

	rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
	null_rtv = Dx12ShimAllocDescriptor(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

	if (!default_sampler.ptr || !null_rtv.ptr)
		return false;
	dx12_shim->device->CreateSampler(&sampler, default_sampler);
	dx12_shim->device->CreateRenderTargetView(NULL, &rtv, null_rtv);
	return true;
}

void Dx12ShimForgetPipelines(UINT64 id)
{
	bool uses;

	auto compute = compute_pipelines.find(id);
	if (compute != compute_pipelines.end()) {
		if (auto *pipeline = compute->second.pipeline) {
			Dx12ShimDeferRelease(pipeline);
			pipeline->Release();
		}
		compute_pipelines.erase(compute);
	}

	for (auto i = pipelines.begin(); i != pipelines.end();) {
		uses = false;
		for (UINT64 other : i->first.ids)
			uses = uses || other == id;
		if (!uses) {
			i++;
			continue;
		}

		if (i->second) {
			Dx12ShimDeferRelease(i->second);
			i->second->Release();
		}
		i = pipelines.erase(i);
	}
}

// -----------------------------------------------------------------------------
// Root signatures

enum TableKind { TABLE_CBV, TABLE_SRV, TABLE_SAMPLER, TABLE_UAV };

static const D3D12_SHADER_VISIBILITY stage_visibility[DX12_STAGE_COUNT] = {
	D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_SHADER_VISIBILITY_GEOMETRY,
	D3D12_SHADER_VISIBILITY_HULL, D3D12_SHADER_VISIBILITY_DOMAIN, D3D12_SHADER_VISIBILITY_ALL,
};

// Calls visit(kind, stage, count) for every table of the root signature, in
// the order of its root parameters. SRV tables use a mask instead of a linear
// count. stage is DX12_STAGE_COUNT for the table of unordered access views.
template <class Visitor>
static void for_each_table(const RootKey *key, Visitor visit)
{
	int stage;

	for (stage = 0; stage < DX12_STAGE_COUNT; stage++) {
		if (key->cbvs[stage])
			visit(TABLE_CBV, (Dx12ShaderStage)stage, key->cbvs[stage]);
		if (key->srv_masks[stage][0] || key->srv_masks[stage][1])
			visit(TABLE_SRV, (Dx12ShaderStage)stage, 0);
		if (key->samplers[stage])
			visit(TABLE_SAMPLER, (Dx12ShaderStage)stage, key->samplers[stage]);
	}
	if (key->uavs)
		visit(TABLE_UAV, DX12_STAGE_COUNT, key->uavs);
}

template <class Visitor>
static void for_each_srv_slot(const RootKey::SrvMask &mask, Visitor visit)
{
	for (UINT word = 0; word < mask.size(); word++) {
		for (UINT64 slots = mask[word]; slots; slots &= slots - 1)
			visit(word * 64 + std::countr_zero(slots));
	}
}

static ID3D12RootSignature* get_root_signature(const RootKey *key)
{
	static const D3D12_DESCRIPTOR_RANGE_TYPE range_types[] = {
		D3D12_DESCRIPTOR_RANGE_TYPE_CBV, D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
		D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
	};
	D3D12_ROOT_PARAMETER parameters[DX12_STAGE_COUNT * 3 + 1] = {};
	D3D12_ROOT_SIGNATURE_DESC desc = {};
	ID3D12RootSignature *signature = NULL;
	ID3DBlob *blob = NULL, *error = NULL;
	UINT count = 0;
	HRESULT hr;

	auto found = root_signatures.find(*key);
	if (found != root_signatures.end())
		return found->second;

	std::vector<D3D12_DESCRIPTOR_RANGE> ranges;
	for_each_table(key, [&](TableKind kind, Dx12ShaderStage stage, UINT registers) {
		size_t first = ranges.size();
		if (kind == TABLE_SRV) {
			for_each_srv_slot(key->srv_masks[stage], [&](UINT slot) {
				if (ranges.size() > first && slot == ranges.back().BaseShaderRegister + ranges.back().NumDescriptors)
					ranges.back().NumDescriptors++;
				else
					ranges.push_back({range_types[kind], 1, slot, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND});
			});
		} else {
			ranges.push_back({range_types[kind], registers, 0, 0, 0});
		}
		parameters[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		parameters[count].DescriptorTable.NumDescriptorRanges = (UINT)(ranges.size() - first);
		parameters[count].ShaderVisibility = stage == DX12_STAGE_COUNT ? D3D12_SHADER_VISIBILITY_ALL : stage_visibility[stage];
		count++;
	});
	for (UINT i = 0, first = 0; i < count; i++) {
		parameters[i].DescriptorTable.pDescriptorRanges = &ranges[first];
		first += parameters[i].DescriptorTable.NumDescriptorRanges;
	}

	desc.NumParameters = count;
	desc.pParameters = parameters;
	if (key->input_assembler)
		desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

	hr = serialize_root_signature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &error);
	if (SUCCEEDED(hr)) {
		hr = dx12_shim->device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
				IID_PPV_ARGS(&signature));
	}
	if (FAILED(hr)) {
		Dx12LogInfo("*** Failed to create a root signature with %u tables for a mod = 0x%x %s\n", count, hr,
			error ? (const char*)error->GetBufferPointer() : "");
	}
	if (blob)
		blob->Release();
	if (error)
		error->Release();

	root_signatures[*key] = signature;
	return signature;
}

// -----------------------------------------------------------------------------
// Descriptors

static DXGI_FORMAT null_buffer_format(UINT16 buffer)
{
	switch (buffer) {
	case DX12_BUFFER_RAW: return DXGI_FORMAT_R32_TYPELESS;
	case DX12_BUFFER_UINT: return DXGI_FORMAT_R32_UINT;
	case DX12_BUFFER_SINT: return DXGI_FORMAT_R32_SINT;
	case DX12_BUFFER_FLOAT: return DXGI_FORMAT_R32_FLOAT;
	default: return DXGI_FORMAT_UNKNOWN;
	}
}

static bool can_bind_null_acceleration_structure()
{
	// WARP can remove the device when a ray query traces a null TLAS.
	static bool reported;
	if (!dx12_shim->hardware_adapter)
		log_once(&reported, "Null raytracing acceleration structure SRVs require a hardware adapter.");
	return dx12_shim->hardware_adapter;
}

bool Dx12ShimSupportsShaderBindings(const ShimShader *shader)
{
	return !shader->unsupported_srv_range
		&& (!shader->uses_acceleration_structure || can_bind_null_acceleration_structure());
}

bool Dx12ShimNullSrv(BYTE dimension, UINT16 buffer, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
	D3D12_SHADER_RESOURCE_VIEW_DESC desc = {};

	desc.ViewDimension = dimension ? (D3D12_SRV_DIMENSION)dimension : D3D12_SRV_DIMENSION_TEXTURE2D;
	desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	switch (desc.ViewDimension) {
	case D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE:
		if (!can_bind_null_acceleration_structure())
			return false;
		desc.Format = DXGI_FORMAT_UNKNOWN;
		break;
	case D3D12_SRV_DIMENSION_BUFFER:
		if (!buffer)
			return false;
		desc.Format = null_buffer_format(buffer);
		if (buffer == DX12_BUFFER_RAW)
			desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		if (desc.Format == DXGI_FORMAT_UNKNOWN)
			desc.Buffer.StructureByteStride = buffer;
		break;
	case D3D12_SRV_DIMENSION_TEXTURE2DMS:
		break;
	case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
		desc.Texture2DMSArray.ArraySize = 1;
		break;
	case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
	case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
	case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
		// The array size or cube count is the fourth member of all
		// three
		desc.Texture2DArray.ArraySize = 1;
		// Fall through
	default:
		desc.Texture2D.MipLevels = 1;
		break;
	}
	dx12_shim->device->CreateShaderResourceView(NULL, &desc, handle);
	return true;
}

bool Dx12ShimNullUav(BYTE dimension, UINT16 buffer, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
	D3D12_UNORDERED_ACCESS_VIEW_DESC desc = {};

	desc.ViewDimension = dimension ? (D3D12_UAV_DIMENSION)dimension : D3D12_UAV_DIMENSION_TEXTURE2D;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	if (desc.ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
		if (!buffer)
			return false;
		desc.Format = null_buffer_format(buffer);
		if (buffer == DX12_BUFFER_RAW)
			desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		if (desc.Format == DXGI_FORMAT_UNKNOWN)
			desc.Buffer.StructureByteStride = buffer;
	} else if (desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE1DARRAY || desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY)
		desc.Texture2DArray.ArraySize = 1;
	else if (desc.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D)
		desc.Texture3D.WSize = 1;
	dx12_shim->device->CreateUnorderedAccessView(NULL, NULL, &desc, handle);
	return true;
}

// The write_ functions are false if what is bound is not ready, see
// ShimNotReady
static bool write_cbv(const ShimStageState *stage, UINT slot, D3D12_CPU_DESCRIPTOR_HANDLE handle, Dx12GameListResources *game)
{
	D3D12_CONSTANT_BUFFER_VIEW_DESC desc = {};
	ID3D11Buffer *buffer = stage->cbs[slot];
	ShimResourceDesc buffer_desc;
	UINT64 offset = 0, size = 0;

	if (buffer) {
		ShimGetResourceDesc(buffer, &buffer_desc);
		offset = (UINT64)stage->cb_first[slot] * 16;
		size = stage->cb_count[slot] ? (UINT64)stage->cb_count[slot] * 16 : buffer_desc.byte_width;
		size = offset < buffer_desc.byte_width ? min(size, buffer_desc.byte_width - offset) : 0;
	}
	if (size) {
		// GPU buffers and game-list uploads are padded to CBV alignment.
		desc.SizeInBytes = (UINT)((size + 255) & ~255ull);
		ShimResource *resource = ShimResourceOf(buffer);
		if (resource->cpu_only)
			ShimReadShadow(resource, offset, size);
		if (game && resource->foreign) {
			ID3D12Resource *upload;
			Dx12ResourceInfo info;
			UINT64 upload_offset;
			if (!resource->foreign_va || !Dx12FindBuffer(resource->foreign_va, &upload, &upload_offset)
			    || !Dx12GetResourceInfo(upload, &info) || info.heap_type != D3D12_HEAP_TYPE_UPLOAD
			    || upload_offset > info.desc.Width || offset + desc.SizeInBytes > info.desc.Width - upload_offset)
				return false;
			Dx12ShimPin(game->list, upload);
			desc.BufferLocation = resource->foreign_va + offset;
		} else if (game) {
			UINT bytes;
			UINT64 va = 0;
			if (resource->cpu_only) {
				va = Dx12ShimGameBufferAddress(buffer, game->list, &bytes);
				if (!va || offset + desc.SizeInBytes > bytes)
					return false;
			} else if (ShimUploadShadow(resource, offset, size)
			           && game->Transition(resource, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER)) {
				va = resource->resource->GetGPUVirtualAddress();
			}
			desc.BufferLocation = va ? va + offset : 0;
		} else {
			desc.BufferLocation = Dx12ShimBufferAddress(buffer, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, offset, size);
		}
		if (!desc.BufferLocation && !resource->foreign)
			return false;
	}

	dx12_shim->device->CreateConstantBufferView(desc.BufferLocation ? &desc : NULL, handle);
	return !buffer || !ShimNotReady(ShimResourceOf(buffer));
}

static bool write_srv(const ShimShader *shader, ID3D11ShaderResourceView *srv, UINT slot,
		D3D12_CPU_DESCRIPTOR_HANDLE handle, Dx12GameListResources *game)
{
	// A D3D11 view cannot supply the acceleration structure's GPU address.
	if (shader->srv_dimension[slot] == D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE)
		return Dx12ShimNullSrv(shader->srv_dimension[slot], 0, handle);

	ShimView *view = ShimViewOf(srv);
	if (view && view->incomplete())
		return false;
	if (game && view && view->resource->foreign && view->resource->skin_va) {
		UINT64 bytes;
		ID3D12Resource *source = Dx12ScopeSkinSource(view->resource->skin_va, &bytes);
		if (!source)
			return false;
		auto desc = view->desc12.srv;
		UINT stride = desc.Buffer.StructureByteStride ? desc.Buffer.StructureByteStride : dxgi_format_size(desc.Format);
		if (!stride || desc.Buffer.FirstElement >= bytes / stride)
			return false;
		desc.Buffer.NumElements = (UINT)min((UINT64)desc.Buffer.NumElements, bytes / stride - desc.Buffer.FirstElement);
		dx12_shim->device->CreateShaderResourceView(source, &desc, handle);
		return true;
	}
	if (game && view && view->resource->foreign && view->resource->dimension == D3D11_RESOURCE_DIMENSION_BUFFER) {
		UINT64 byte_offset, byte_size;
		auto *source = Dx12ScopeSkinInput(srv, &byte_offset, &byte_size);
		if (!source)
			return false;
		UINT16 binding = shader->srv_buffer[slot];
		if (!binding)
			return false;
		D3D12_SHADER_RESOURCE_VIEW_DESC desc = {};
		desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		desc.Format = null_buffer_format(binding);
		UINT stride = 0;
		if (binding == DX12_BUFFER_RAW) {
			desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
			stride = 4;
		} else if (desc.Format != DXGI_FORMAT_UNKNOWN) {
			if (view->format != DXGI_FORMAT_UNKNOWN && view->format != DXGI_FORMAT_R32_TYPELESS) {
				const auto type = DirectX::FormatDataType(view->format);
				if ((type == DirectX::FORMAT_TYPE_UINT) != (binding == DX12_BUFFER_UINT) ||
				    (type == DirectX::FORMAT_TYPE_SINT) != (binding == DX12_BUFFER_SINT))
					return false;
				desc.Format = view->format;
			}
			stride = dxgi_format_size(desc.Format);
		} else {
			desc.Buffer.StructureByteStride = binding;
			stride = binding;
		}
		if (!stride || byte_offset % stride || byte_size % stride || byte_size / stride > UINT_MAX)
			return false;
		desc.Buffer.FirstElement = byte_offset / stride;
		desc.Buffer.NumElements = (UINT)(byte_size / stride);
		dx12_shim->device->CreateShaderResourceView(source, &desc, handle);
		return true;
	}

	if (view && view->resource->upload_pending) {
		const auto &desc = view->desc12.srv;
		UINT stride = desc.Buffer.StructureByteStride ? desc.Buffer.StructureByteStride : dxgi_format_size(desc.Format);
		if (!ShimUploadShadow(view->resource, desc.Buffer.FirstElement * stride,
				stride ? (UINT64)desc.Buffer.NumElements * stride : UINT64_MAX))
			return false;
	}
	const auto state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
	if (game && view && view->resource->foreign) {
		auto *texture = static_cast<ShimShaderResourceView*>(srv);
		const auto &desc = texture->mDesc;
		if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || desc.Texture2D.MostDetailedMip || texture->dhash_min_mip ||
		    !texture->dhash_component_mapping || view->resource->desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)
			return false;
		auto *native = game->TransitionGameTexture(view->resource11, state);
		if (!native)
			return false;
		D3D12_SHADER_RESOURCE_VIEW_DESC read = {};
		read.Format = desc.Format;
		read.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		read.Texture2D.MipLevels = 1;
		read.Shader4ComponentMapping = texture->dhash_component_mapping;
		dx12_shim->device->CreateShaderResourceView(native, &read, handle);
		return true;
	}
	if (game && view && !game->TransitionView(view, state))
		return false;
	if (!view || (!game && !Dx12ShimTransitionView(view, state))) {
		return Dx12ShimNullSrv(shader->srv_dimension[slot], shader->srv_buffer[slot], handle)
			&& (!view || !ShimNotReady(view->resource));
	}

	dx12_shim->device->CopyDescriptorsSimple(1, handle, view->handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	return true;
}

static bool write_uav(const ShimView *view, const ShimShader *shader, UINT slot, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
	if (!view)
		return shader && Dx12ShimNullUav(shader->uav_dimension[slot], shader->uav_buffer[slot], handle);

	dx12_shim->device->CopyDescriptorsSimple(1, handle, view->handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	return true;
}

static const ShimShader* uav_shader(const ShimShader *const *shaders, UINT slot)
{
	int stage;

	for (stage = 0; stage < DX12_STAGE_COUNT; stage++) {
		if (shaders[stage] && (shaders[stage]->uav_used & (1ull << slot)))
			return shaders[stage];
	}
	return nullptr;
}

// Fills in the tables for the shaders and gives them to the root signature
// that has to be set on the list already. Records the transitions of what
// they refer to on the way. A pending write or failed rename leaves the draw
// or dispatch for later, since a null view would give different results.
static bool bind_tables(const ShimState *state, const RootKey *key, const ShimShader *const *shaders,
		UINT64 uav_used, bool compute, Dx12GameListResources *game, const ShimView *overwrite = nullptr)
{
	ID3D12GraphicsCommandList *list = game ? game->list->mOrig : Dx12ShimList();
	ID3D11UnorderedAccessView *const *uavs = compute ? state->cs_uavs : state->om_uavs;
	D3D12_GPU_DESCRIPTOR_HANDLE tables[DX12_STAGE_COUNT * 3 + 1];
	D3D12_CPU_DESCRIPTOR_HANDLE cpu = {}, sampler_cpu = {}, samplers[SHIM_SAMPLER_SLOTS];
	D3D12_GPU_DESCRIPTOR_HANDLE gpu = {}, sampler_gpu = {};
	ID3D12DescriptorHeap *game_heaps[2];
	UINT game_heap_count = 0;
	UINT views = 0, sampler_count = 0, count = 0, i;
	ShimView *uav_views[SHIM_UAV_SLOTS] = {};
	bool resident = true;

	for_each_table(key, [&](TableKind kind, Dx12ShaderStage stage, UINT registers) {
		if (kind == TABLE_SAMPLER)
			sampler_count += registers;
		else
			views += kind == TABLE_SRV ? shaders[stage]->srv_count : registers;
	});

	if (game) {
		if (views && !Dx12ScopeDescriptors(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
				views, &cpu, &gpu, &game_heaps[game_heap_count++]))
			return false;
		if (sampler_count && !Dx12ScopeDescriptors(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
				sampler_count, &sampler_cpu, &sampler_gpu, &game_heaps[game_heap_count++]))
			return false;
	} else {
		cpu = Dx12ShimAllocViews(views, &gpu);
		if ((views && !cpu.ptr) || !Dx12ShimReserveSamplers(sampler_count))
			return false;
	}

	UINT64 uavs_remaining = uav_used;
	while (uavs_remaining) {
		UINT uav_slot = std::countr_zero(uavs_remaining);
		uavs_remaining &= uavs_remaining - 1;
		ShimView *view = ShimViewOf(uavs[uav_slot]);
		if (!view)
			continue;
		if (view != overwrite && view->incomplete())
			return false;
		if (view == overwrite && view->resource->desc.MipLevels == 1 && view->resource->desc.DepthOrArraySize == 1) {
			auto *resource = view->resource;
			if (!(game ? game->Transition(resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true)
			           : Dx12ShimTransition(resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true)))
				return false;
			uav_views[uav_slot] = view;
			continue;
		}
		bool retry = false;
		if (game ? game->TransitionView(view, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
		         : Dx12ShimTransitionView(view, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, UINT_MAX, &retry))
			uav_views[uav_slot] = view;
		else if (game || retry || view == overwrite)
			return false;
	}

	for_each_table(key, [&](TableKind kind, Dx12ShaderStage stage, UINT registers) {
		const ShimStageState *bound = stage == DX12_STAGE_COUNT ? NULL : &state->stages[stage];
		const ShimShader *shader = stage == DX12_STAGE_COUNT ? NULL : shaders[stage];
		UINT slot;

		if (kind == TABLE_SAMPLER) {
			for (slot = 0; slot < registers; slot++) {
				samplers[slot] = bound->samplers[slot]
					? static_cast<ShimSamplerState*>(bound->samplers[slot])->mHandle : default_sampler;
			}
			if (game) {
				dx12_shim->device->CopyDescriptors(1, &sampler_cpu, &registers, registers, samplers, NULL, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
				tables[count] = sampler_gpu;
				const auto bytes = registers * dx12_shim->device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
				sampler_cpu.ptr += bytes;
				sampler_gpu.ptr += bytes;
			} else {
				tables[count] = Dx12ShimSamplerTable(samplers, registers);
			}
			resident = tables[count++].ptr && resident;
			return;
		}

		if (kind == TABLE_UAV && compute && !game && uav_used == 1 && uav_views[0]) {
			ShimView &view = *uav_views[0];
			const UINT64 generation = Dx12ShimViewHeapGeneration();
			if (view.compute_uav_heap_generation != generation) {
				dx12_shim->device->CopyDescriptorsSimple(1, cpu, view.handle, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				view.compute_uav_table = gpu;
				view.compute_uav_heap_generation = generation;
			}
			tables[count++] = view.compute_uav_table;
			return;
		}
		tables[count++] = gpu;
		if (kind == TABLE_SRV) {
			SIZE_T first = cpu.ptr;
			for_each_srv_slot(key->srv_masks[stage], [&](UINT reg) {
				if (!write_srv(shader, bound->srvs[reg], reg, cpu, game))
					resident = false;
				cpu.ptr += dx12_shim_view_increment;
			});
			gpu.ptr += cpu.ptr - first;
			return;
		}
		for (slot = 0; slot < registers; slot++) {
			// A register the shader does not use is never read,
			// so its descriptor can stay whatever it is
			switch (kind) {
			case TABLE_CBV:
				if ((shader->cbv_used & (1u << slot)) && !write_cbv(bound, slot, cpu, game))
					resident = false;
				break;
			case TABLE_UAV:
				if ((uav_used & (1ull << slot)) && !write_uav(uav_views[slot], uav_shader(shaders, slot), slot, cpu))
					resident = false;
				break;
			}
			cpu.ptr += dx12_shim_view_increment;
			gpu.ptr += dx12_shim_view_increment;
		}
	});
	if (!resident)
		return false;

	if (game && game_heap_count)
		list->SetDescriptorHeaps(game_heap_count, game_heaps);
	else if (!game)
		Dx12ShimBindHeaps();
	for (i = 0; i < count; i++) {
		if (compute)
			list->SetComputeRootDescriptorTable(i, tables[i]);
		else
			list->SetGraphicsRootDescriptorTable(i, tables[i]);
	}
	return true;
}

static void add_to_root_key(Dx12ShaderStage stage, const ShimShader *shader, RootKey *key)
{
	key->cbvs[stage] = (BYTE)shader->cbv_count;
	key->srv_masks[stage] = {shader->srv_used[0], shader->srv_used[1]};
	key->samplers[stage] = (BYTE)shader->sampler_count;
	key->uavs = max(key->uavs, (BYTE)shader->uav_count);
}

static bool root_key(const ShimState *state, const Dx12ShaderStage *stages, size_t count, bool input_assembler, RootKey *key,
		const ShimShader **shaders, UINT64 *uav_used)
{
	size_t i;

	*key = {};
	key->input_assembler = input_assembler;
	memset(shaders, 0, DX12_STAGE_COUNT * sizeof(*shaders));
	*uav_used = 0;

	for (i = 0; i < count; i++) {
		const ShimShader *shader = ShimShaderOf(state->stages[stages[i]].shader);

		shaders[stages[i]] = shader;
		if (!shader)
			continue;
		if (!Dx12ShimSupportsShaderBindings(shader))
			return false;
		add_to_root_key(stages[i], shader, key);
		*uav_used |= shader->uav_used;
	}
	return true;
}

// -----------------------------------------------------------------------------
// Graphics

static const D3D11_RENDER_TARGET_BLEND_DESC default_target_blend = {
	FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD,
	D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL,
};
static const D3D11_RASTERIZER_DESC default_rasterizer = {
	D3D11_FILL_SOLID, D3D11_CULL_BACK, FALSE, 0, 0.0f, 0.0f, TRUE, FALSE, FALSE, FALSE,
};
static const D3D11_DEPTH_STENCILOP_DESC default_stencil_op = {
	D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS,
};
static const D3D11_DEPTH_STENCIL_DESC default_depth_stencil = {
	TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS, FALSE,
	D3D11_DEFAULT_STENCIL_READ_MASK, D3D11_DEFAULT_STENCIL_WRITE_MASK, default_stencil_op, default_stencil_op,
};

// Pipeline keys are compared as bytes, and the padding of a description that
// came from the engine is not ours to rely on, so these copy member by member
// into a key that was zeroed.
static void copy_blend(D3D11_BLEND_DESC *dst, const D3D11_BLEND_DESC *src)
{
	UINT i;

	dst->AlphaToCoverageEnable = src ? src->AlphaToCoverageEnable : FALSE;
	dst->IndependentBlendEnable = src ? src->IndependentBlendEnable : FALSE;
	for (i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
		const D3D11_RENDER_TARGET_BLEND_DESC &from = src ? src->RenderTarget[i] : default_target_blend;
		D3D11_RENDER_TARGET_BLEND_DESC &to = dst->RenderTarget[i];

		to.BlendEnable = from.BlendEnable;
		to.SrcBlend = from.SrcBlend;
		to.DestBlend = from.DestBlend;
		to.BlendOp = from.BlendOp;
		to.SrcBlendAlpha = from.SrcBlendAlpha;
		to.DestBlendAlpha = from.DestBlendAlpha;
		to.BlendOpAlpha = from.BlendOpAlpha;
		to.RenderTargetWriteMask = from.RenderTargetWriteMask;
	}
}

static void copy_depth_stencil(D3D11_DEPTH_STENCIL_DESC *dst, const D3D11_DEPTH_STENCIL_DESC *src)
{
	dst->DepthEnable = src->DepthEnable;
	dst->DepthWriteMask = src->DepthWriteMask;
	dst->DepthFunc = src->DepthFunc;
	dst->StencilEnable = src->StencilEnable;
	dst->StencilReadMask = src->StencilReadMask;
	dst->StencilWriteMask = src->StencilWriteMask;
	dst->FrontFace = src->FrontFace;
	dst->BackFace = src->BackFace;
}

D3D12_PRIMITIVE_TOPOLOGY_TYPE Dx12ShimTopologyType(D3D11_PRIMITIVE_TOPOLOGY topology)
{
	switch (topology) {
	case D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED:
		return D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED;
	case D3D11_PRIMITIVE_TOPOLOGY_POINTLIST:
		return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
	case D3D11_PRIMITIVE_TOPOLOGY_LINELIST:
	case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP:
	case D3D11_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
	case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
		return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
		return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	}
	return D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
}

D3D12_INDEX_BUFFER_STRIP_CUT_VALUE Dx12ShimStripCut(D3D11_PRIMITIVE_TOPOLOGY topology, DXGI_FORMAT format)
{
	if (topology == D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP || topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP
	    || topology == D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ || topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ)
		return format == DXGI_FORMAT_R16_UINT
			? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF;
	return D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
}

static ID3D12PipelineState* get_pipeline(const ShimState *state, const PipelineKey *key,
		const ShimShader *const *shaders, ID3D12RootSignature *signature)
{
	D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
	D3D12_SHADER_BYTECODE *const bytecode[DX12_STAGE_COUNT] = { &desc.VS, &desc.PS, &desc.GS, &desc.HS, &desc.DS, NULL };
	ShimInputLayout *layout = static_cast<ShimInputLayout*>(state->input_layout);
	ID3D12PipelineState *pipeline = NULL;
	HRESULT hr;
	UINT i;

	auto found = pipelines.find(*key);
	if (found != pipelines.end())
		return found->second;

	desc.pRootSignature = signature;
	for (Dx12ShaderStage stage : graphics_stages) {
		if (shaders[stage]) {
			bytecode[stage]->pShaderBytecode = shaders[stage]->bytecode.data();
			bytecode[stage]->BytecodeLength = shaders[stage]->bytecode.size();
		}
	}

	// The members of these descriptions that both APIs have are the same
	// types with the same values
	desc.BlendState.AlphaToCoverageEnable = key->blend.AlphaToCoverageEnable;
	desc.BlendState.IndependentBlendEnable = key->blend.IndependentBlendEnable;
	for (i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
		const D3D11_RENDER_TARGET_BLEND_DESC &src = key->blend.RenderTarget[i];
		D3D12_RENDER_TARGET_BLEND_DESC &dst = desc.BlendState.RenderTarget[i];

		dst.BlendEnable = src.BlendEnable;
		dst.SrcBlend = (D3D12_BLEND)src.SrcBlend;
		dst.DestBlend = (D3D12_BLEND)src.DestBlend;
		dst.BlendOp = (D3D12_BLEND_OP)src.BlendOp;
		dst.SrcBlendAlpha = (D3D12_BLEND)src.SrcBlendAlpha;
		dst.DestBlendAlpha = (D3D12_BLEND)src.DestBlendAlpha;
		dst.BlendOpAlpha = (D3D12_BLEND_OP)src.BlendOpAlpha;
		dst.LogicOp = D3D12_LOGIC_OP_NOOP;
		dst.RenderTargetWriteMask = src.RenderTargetWriteMask;
	}
	desc.SampleMask = key->sample_mask;

	desc.RasterizerState = Dx12ShimRasterizer(key->rasterizer);

	desc.DepthStencilState.DepthEnable = key->depth_stencil.DepthEnable;
	desc.DepthStencilState.DepthWriteMask = (D3D12_DEPTH_WRITE_MASK)key->depth_stencil.DepthWriteMask;
	desc.DepthStencilState.DepthFunc = (D3D12_COMPARISON_FUNC)key->depth_stencil.DepthFunc;
	desc.DepthStencilState.StencilEnable = key->depth_stencil.StencilEnable;
	desc.DepthStencilState.StencilReadMask = key->depth_stencil.StencilReadMask;
	desc.DepthStencilState.StencilWriteMask = key->depth_stencil.StencilWriteMask;
	// D3D12_DEPTH_STENCILOP_DESC is the same struct as the D3D11 one
	memcpy(&desc.DepthStencilState.FrontFace, &key->depth_stencil.FrontFace, sizeof(D3D12_DEPTH_STENCILOP_DESC));
	memcpy(&desc.DepthStencilState.BackFace, &key->depth_stencil.BackFace, sizeof(D3D12_DEPTH_STENCILOP_DESC));

	if (layout) {
		desc.InputLayout.pInputElementDescs = layout->mElements.data();
		desc.InputLayout.NumElements = (UINT)layout->mElements.size();
	}
	desc.IBStripCutValue = key->strip_cut;
	desc.PrimitiveTopologyType = key->topology;
	desc.NumRenderTargets = key->rtv_count;
	memcpy(desc.RTVFormats, key->rtv_formats, sizeof(desc.RTVFormats));
	desc.DSVFormat = key->dsv_format;
	desc.SampleDesc = key->samples;

	{
		Profiling::Spike::Scope spike(Profiling::Spike::DX12_MOD_PIPELINE, L"for a draw of a mod, vs", key->ids[DX12_STAGE_VS]);
		Dx12ShaderTimer timer(dx12_shader_stats.pipeline);
		hr = dx12_shim->device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline));
	}
	if (FAILED(hr)) {
		Dx12LogInfo("*** Failed to create a pipeline state for a mod = 0x%x: shaders vs=%llu ps=%llu gs=%llu hs=%llu ds=%llu, "
			"input layout %llu with %u elements, %u render targets, first format %d, depth format %d, topology type %d\n",
			hr, key->ids[DX12_STAGE_VS], key->ids[DX12_STAGE_PS], key->ids[DX12_STAGE_GS], key->ids[DX12_STAGE_HS],
			key->ids[DX12_STAGE_DS], key->ids[DX12_STAGE_COUNT], desc.InputLayout.NumElements, key->rtv_count,
			key->rtv_formats[0], key->dsv_format, key->topology);
	}

	pipelines[*key] = pipeline;
	return pipeline;
}

D3D12_RASTERIZER_DESC Dx12ShimRasterizer(const D3D11_RASTERIZER_DESC &state)
{
	return { (D3D12_FILL_MODE)state.FillMode, (D3D12_CULL_MODE)state.CullMode, state.FrontCounterClockwise,
		state.DepthBias, state.DepthBiasClamp, state.SlopeScaledDepthBias, state.DepthClipEnable,
		state.MultisampleEnable, state.AntialiasedLineEnable, 0, D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF };
}

void Dx12ShimSetViewports(ID3D12GraphicsCommandList *list, const ShimState &state, const Dx12CmdState *game)
{
	const UINT count = state.viewport_count ? state.viewport_count : game->viewport_count;
	list->RSSetViewports(count, state.viewport_count ? (const D3D12_VIEWPORT*)state.viewports : game->viewports);
	const bool clip = state.rasterizer ? static_cast<ShimRasterizerState*>(state.rasterizer)->mDesc.ScissorEnable : game != nullptr;
	D3D12_RECT scissors[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
	for (UINT i = 0; i < count; i++) {
		if (!clip)
			scissors[i] = { 0, 0, D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX };
		else if (state.scissor_count)
			scissors[i] = i < state.scissor_count ? state.scissors[i] : D3D12_RECT{ 0, 0, 0, 1 };
		else
			scissors[i] = game && i < game->scissor_count ? game->scissors[i] : D3D12_RECT{ 0, 0, 0, 1 };
	}
	list->RSSetScissorRects(count, scissors);
}

bool Dx12ShimPrepareDraw(const ShimState *state, bool indexed, Dx12GameListResources *game)
{
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_PREPARE_DRAW);
	static bool no_vs, no_topology, no_viewport, no_target, no_ib;
	ID3D12GraphicsCommandList *list;
	const ShimShader *shaders[DX12_STAGE_COUNT];
	D3D12_CPU_DESCRIPTOR_HANDLE rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
	D3D12_VERTEX_BUFFER_VIEW vbs[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
	D3D12_INDEX_BUFFER_VIEW ib = {};
	ID3D12RootSignature *signature;
	ID3D12PipelineState *pipeline;
	ShimView *dsv = ShimViewOf(state->dsv), *view;
	ShimResourceDesc buffer;
	PipelineKey key;
	RootKey root;
	UINT64 uav_used;
	UINT i, vb_count = 0;

	if (!state->stages[DX12_STAGE_VS].shader) {
		log_once(&no_vs, "A mod draws without a vertex shader of its own, which needs the draw of the game it belongs to. Dropped.");
		return false;
	}
	if (state->topology == D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED) {
		log_once(&no_topology, "A mod draws without a primitive topology. Dropped.");
		return false;
	}
	if (!state->viewport_count && (!game || !game->list->mState.viewport_count)) {
		log_once(&no_viewport, "A mod draws without a viewport, which needs the draw of the game it belongs to. Dropped.");
		return false;
	}

	memset(&key, 0, sizeof(key));
	if (!root_key(state, graphics_stages, ARRAYSIZE(graphics_stages), true, &root, shaders, &uav_used))
		return false;
	for (Dx12ShaderStage stage : graphics_stages)
		key.ids[stage] = shaders[stage] ? shaders[stage]->id : 0;
	key.ids[DX12_STAGE_COUNT] = state->input_layout ? static_cast<ShimInputLayout*>(state->input_layout)->mId : 0;

	for (i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
		view = ShimViewOf(state->rtvs[i]);
		rtvs[i] = null_rtv;
		if (!view)
			continue;
		if (view->incomplete() && (Dx12DrawColorWrites(*state, false) & (1u << i)))
			return false;
		if (!view->resource->resource && !(game && view->resource->foreign))
			return false;
		rtvs[i] = view->handle;
		key.rtv_formats[i] = view->format;
		key.rtv_count = i + 1;
		key.samples = view->resource->desc.SampleDesc;
	}
	if (dsv) {
		if (!dsv->resource->resource && !(game && dsv->resource->foreign))
			return false;
		key.dsv_format = dsv->format;
		key.samples = dsv->resource->desc.SampleDesc;
	}
	if (!key.rtv_count && !dsv) {
		// A pixel shader may write to a UAV alone
		if (!uav_used) {
			log_once(&no_target, "A mod draws without a render target of its own, which needs the draw of the game it belongs to. Dropped.");
			return false;
		}
		key.samples.Count = 1;
	}

	copy_blend(&key.blend, state->blend ? &static_cast<ShimBlendState*>(state->blend)->mDesc : NULL);
	key.sample_mask = state->sample_mask;
	key.rasterizer = state->rasterizer ? static_cast<ShimRasterizerState*>(state->rasterizer)->mDesc : default_rasterizer;
	copy_depth_stencil(&key.depth_stencil, state->depth_stencil
		? &static_cast<ShimDepthStencilState*>(state->depth_stencil)->mDesc : &default_depth_stencil);
	if (!dsv) {
		// D3D11 does no depth or stencil test without a depth buffer
		key.depth_stencil.DepthEnable = FALSE;
		key.depth_stencil.StencilEnable = FALSE;
	} else {
		if (dsv->incomplete(Dx12DrawDepthStencilAccess(*state, false).tests))
			return false;
		if (dsv->read_only_planes & D3D11_DSV_READ_ONLY_DEPTH)
			key.depth_stencil.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		if (dsv->read_only_planes & D3D11_DSV_READ_ONLY_STENCIL)
			key.depth_stencil.StencilWriteMask = 0;
	}
	// The members D3D12 does not have in its pipeline description
	key.rasterizer.ScissorEnable = FALSE;
	key.topology = Dx12ShimTopologyType(state->topology);
	key.strip_cut = Dx12ShimStripCut(state->topology, state->ib_format);

	{
		Profiling::Spike::SelfTime pipeline_time(Profiling::Spike::CL_PREPARE_DRAW_PIPELINE);
		signature = get_root_signature(&root);
		pipeline = signature ? get_pipeline(state, &key, shaders, signature) : NULL;
	}
	if (!pipeline)
		return false;

	{
		Profiling::Spike::SelfTime resources_time(Profiling::Spike::CL_PREPARE_DRAW_RESOURCES);
		// Everything up to here was able to bail out without leaving half a
		// draw on the list
		auto address = [&](ID3D11Buffer *source, D3D12_RESOURCE_STATES usage) {
			UINT size;
			return game ? Dx12ShimGameBufferAddress(source, game->list, &size) : Dx12ShimBufferAddress(source, usage);
		};
		if (indexed) {
			if (!state->ib || !(ib.BufferLocation = address(state->ib, D3D12_RESOURCE_STATE_INDEX_BUFFER))) {
				log_once(&no_ib, "A mod draws indexed without an index buffer of its own, which needs the draw of the game it belongs to. Dropped.");
				return false;
			}
			ShimGetResourceDesc(state->ib, &buffer);
			if (state->ib_offset >= buffer.byte_width)
				return false;
			ib.BufferLocation += state->ib_offset;
			ib.SizeInBytes = buffer.byte_width - state->ib_offset;
			ib.Format = state->ib_format;
		}

		for (i = 0; i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; i++) {
			if (!state->vbs[i])
				continue;
			ShimGetResourceDesc(state->vbs[i], &buffer);
			if (state->vb_offsets[i] >= buffer.byte_width)
				continue;
			vbs[i].BufferLocation = address(state->vbs[i], D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			if (!vbs[i].BufferLocation && (ShimNotReady(ShimResourceOf(state->vbs[i])) || ShimResourceOf(state->vbs[i])->upload_pending))
				return false;
			if (!vbs[i].BufferLocation)
				continue;
			vbs[i].BufferLocation += state->vb_offsets[i];
			vbs[i].SizeInBytes = buffer.byte_width - state->vb_offsets[i];
			vbs[i].StrideInBytes = state->vb_strides[i];
			vb_count = i + 1;
		}

		for (i = 0; i < key.rtv_count; i++) {
			auto *target = ShimViewOf(state->rtvs[i]);
			if (!target)
				continue;
			if (!(game ? game->TransitionView(target, D3D12_RESOURCE_STATE_RENDER_TARGET)
			           : Dx12ShimTransitionView(target, D3D12_RESOURCE_STATE_RENDER_TARGET)))
				return false;
		}
		if (dsv && !(game ? !dsv->read_only_planes && game->TransitionView(dsv, D3D12_RESOURCE_STATE_DEPTH_WRITE)
		                 : Dx12ShimTransitionDepthStencil(dsv)))
			return false;
	}

	list = game ? game->list->mOrig : Dx12ShimList();
	if (game)
		Dx12ShimPin(game->list, signature);
	list->SetGraphicsRootSignature(signature);
	{
		Profiling::Spike::SelfTime tables_time(Profiling::Spike::CL_PREPARE_DRAW_TABLES);
		if (!bind_tables(state, &root, shaders, uav_used, false, game))
			return false;
	}
	if (game) {
		Dx12ShimPin(game->list, pipeline);
		list->SetPipelineState(pipeline);
	} else
		Dx12ShimSetPipelineState(pipeline);

	list->OMSetRenderTargets(key.rtv_count, rtvs, FALSE, dsv ? &dsv->handle : NULL);
	list->OMSetBlendFactor(state->blend_factor);
	list->OMSetStencilRef(state->stencil_ref);
	Dx12ShimSetViewports(list, *state, game ? &game->list->mState : nullptr);

	// The values of D3D11_PRIMITIVE_TOPOLOGY are those of D3D12's
	list->IASetPrimitiveTopology((D3D12_PRIMITIVE_TOPOLOGY)state->topology);
	list->IASetVertexBuffers(0, vb_count, vbs);
	if (indexed)
		list->IASetIndexBuffer(&ib);
	return true;
}

// -----------------------------------------------------------------------------
// Compute

// Compute pipelines of the CustomShader sections, made on a thread of their
// own once a config is loaded. One made at its first dispatch held the shim
// lock, and with it the game's threads that draw, for 5-60 ms (EFMI on
// Vulkan, NVIDIA). By the hash of the bytecode: the shim shader of a section
// is only made at its first use. Kept for the life of the process.
struct AheadPipeline {
	std::vector<BYTE> bytecode;
	ID3D12RootSignature *signature;
	// NULL if it could not be made
	ID3D12PipelineState *pipeline;
	bool made;
};
static std::mutex ahead_lock;
static std::condition_variable ahead_made;
static std::unordered_map<UINT64, AheadPipeline> ahead_pipelines;
static std::deque<ID3DBlob*> ahead_queue;
static bool ahead_worker;
static unsigned ahead_generation;

static void make_ahead(ID3DBlob *blob)
{
	const BYTE *data = (const BYTE*)blob->GetBufferPointer();
	size_t size = blob->GetBufferSize();
	ID3D12RootSignature *signature = NULL;
	ID3D12PipelineState *pipeline = NULL;
	ID3D12Device *device = NULL;
	ShimShader shader{};
	RootKey key = {};

	// DXIL reflection goes through dxcompiler, which the presenting thread
	// uses without a lock of its own
	if (Dx12BytecodeIsDxil(data, size))
		return;
	shader.stage = DX12_STAGE_CS;
	shader.hash = fnv_64_buf(data, size);
	{
		std::lock_guard<std::mutex> lock(ahead_lock);
		if (ahead_pipelines.count(shader.hash))
			return;
	}
	shader.bytecode.assign(data, data + size);
	ShimReflectShader(&shader);

	Dx12ShimLock();
	if (dx12_shim && Dx12ShimSupportsShaderBindings(&shader)) {
		add_to_root_key(DX12_STAGE_CS, &shader, &key);
		signature = get_root_signature(&key);
		device = dx12_shim->device;
	}
	Dx12ShimUnlock();
	if (!signature)
		return;

	AheadPipeline *entry;
	{
		std::lock_guard<std::mutex> lock(ahead_lock);
		auto inserted = ahead_pipelines.try_emplace(shader.hash);
		if (!inserted.second)
			return;
		entry = &inserted.first->second;
		entry->bytecode = std::move(shader.bytecode);
		entry->signature = signature;
		entry->pipeline = NULL;
		entry->made = false;
	}

	D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
	desc.pRootSignature = signature;
	desc.CS.pShaderBytecode = entry->bytecode.data();
	desc.CS.BytecodeLength = entry->bytecode.size();
	{
		Profiling::Spike::Scope spike(Profiling::Spike::DX12_MOD_PIPELINE, L"for a dispatch of a mod, made ahead");
		Dx12ShaderTimer timer(dx12_shader_stats.pipeline);
		if (FAILED(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline))))
			pipeline = NULL;
	}
	{
		std::lock_guard<std::mutex> lock(ahead_lock);
		entry->pipeline = pipeline;
		entry->made = true;
	}
	ahead_made.notify_all();
}

static DWORD WINAPI ahead_thread(LPVOID module)
{
	for (;;) {
		ID3DBlob *blob;
		{
			std::lock_guard<std::mutex> lock(ahead_lock);
			if (ahead_queue.empty() || dx12_unloading) {
				ahead_worker = false;
				break;
			}
			blob = ahead_queue.front();
			ahead_queue.pop_front();
		}
		make_ahead(blob);
		blob->Release();
	}
	FreeLibraryAndExitThread(static_cast<HMODULE>(module), 0);
}

void Dx12ShimMakeComputePipelinesAhead()
{
	unsigned generation = custom_shaders_generation.load();
	std::vector<ID3DBlob*> blobs;
	HMODULE module;
	HANDLE thread;

	if (generation == ahead_generation)
		return;
	ahead_generation = generation;

	// A section gives its bytecode up when its shaders are made, which
	// happens while a command list runs under the shim lock, as this does
	for (auto &entry : customShaders) {
		if (ID3DBlob *blob = entry.second.cs_bytecode) {
			blob->AddRef();
			blobs.push_back(blob);
		}
	}
	if (blobs.empty())
		return;

	std::lock_guard<std::mutex> lock(ahead_lock);
	ahead_queue.insert(ahead_queue.end(), blobs.begin(), blobs.end());
	if (ahead_worker)
		return;
	// The thread holds a reference on this DLL until it exits, so an
	// unload cannot unmap the code it is running
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&ahead_thread, &module))
		return;
	thread = CreateThread(NULL, 0, ahead_thread, module, 0, NULL);
	if (!thread) {
		FreeLibrary(module);
		return;
	}
	CloseHandle(thread);
	ahead_worker = true;
}

// The pipeline made ahead for a shader, with a reference for the caller,
// waiting for it if it is being made. NULL if there is none to take.
static ID3D12PipelineState* take_made_ahead(const ShimShader *shader, ID3D12RootSignature *signature)
{
	std::unique_lock<std::mutex> lock(ahead_lock);
	auto found = ahead_pipelines.find(shader->hash);
	if (found == ahead_pipelines.end())
		return NULL;
	AheadPipeline &entry = found->second;
	if (entry.signature != signature || entry.bytecode != shader->bytecode)
		return NULL;
	if (!entry.made) {
		Profiling::Spike::Scope spike(Profiling::Spike::DX12_MOD_PIPELINE, L"for a dispatch of a mod, waiting for the one made ahead", shader->id);
		ShaderStats::Timer timer(ShaderStats::draw_wait);
		ahead_made.wait(lock, [&] { return entry.made; });
	}
	if (entry.pipeline)
		entry.pipeline->AddRef();
	return entry.pipeline;
}

// So that the thread making them ahead skips one made at its dispatch
static void note_made(const ShimShader *shader, ID3D12RootSignature *signature, ID3D12PipelineState *pipeline)
{
	std::lock_guard<std::mutex> lock(ahead_lock);
	auto inserted = ahead_pipelines.try_emplace(shader->hash);
	if (!inserted.second)
		return;
	AheadPipeline &entry = inserted.first->second;
	entry.bytecode = shader->bytecode;
	entry.signature = signature;
	entry.pipeline = pipeline;
	if (pipeline)
		pipeline->AddRef();
	entry.made = true;
}

bool Dx12ShimPrepareDispatch(const ShimState *state, Dx12GameListResources *game, const ShimView *overwrite)
{
	Profiling::Spike::SelfTime self_time(Profiling::Spike::CL_PREPARE_DISPATCH);
	const ShimShader *shader = ShimShaderOf(state->stages[DX12_STAGE_CS].shader);
	if (!shader)
		return false;

	auto found = compute_pipelines.find(shader->id);
	if (found == compute_pipelines.end()) {
		if (!Dx12ShimSupportsShaderBindings(shader))
			return false;
		ComputePipeline entry = {};
		add_to_root_key(DX12_STAGE_CS, shader, &entry.root);
		entry.signature = get_root_signature(&entry.root);
		if (!entry.signature)
			return false;

		entry.pipeline = take_made_ahead(shader, entry.signature);
		if (!entry.pipeline) {
			D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
			desc.pRootSignature = entry.signature;
			desc.CS.pShaderBytecode = shader->bytecode.data();
			desc.CS.BytecodeLength = shader->bytecode.size();
			Profiling::Spike::Scope spike(Profiling::Spike::DX12_MOD_PIPELINE, L"for a dispatch of a mod, cs", shader->id);
			Dx12ShaderTimer timer(dx12_shader_stats.pipeline);
			if (FAILED(dx12_shim->device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&entry.pipeline))))
				Dx12LogInfo("*** Failed to create a compute pipeline state for shader %llu of a mod\n", shader->id);
			note_made(shader, entry.signature, entry.pipeline);
		}
		found = compute_pipelines.emplace_hint(found, shader->id, entry);
	}
	const ComputePipeline &entry = found->second;
	if (!entry.pipeline)
		return false;

	if (game) {
		Dx12ShimPin(game->list, entry.signature);
		game->list->mOrig->SetComputeRootSignature(entry.signature);
	} else {
		Dx12ShimList();
		Dx12ShimSetComputeRootSignature(entry.signature);
	}
	const ShimShader *shaders[DX12_STAGE_COUNT] = {};
	shaders[DX12_STAGE_CS] = shader;
	if (!bind_tables(state, &entry.root, shaders, shader->uav_used, true, game, overwrite))
		return false;
	if (game) {
		Dx12ShimPin(game->list, entry.pipeline);
		game->list->mOrig->SetPipelineState(entry.pipeline);
	} else {
		Dx12ShimSetPipelineState(entry.pipeline);
	}
	return true;
}
