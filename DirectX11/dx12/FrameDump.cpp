#include "FrameDump.h"
#include "../desktop/Analysis.h"
#include "../FrameCapture.h"
#include <bit>
#include <DirectXTex.h>
#include <atomic>
#include <format>

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <d3d11.h>

#include "util.h"
#include "../globals.h"
#include "../Overlay.h"
#include "../ResourceHash.h"

#include "Bridge.h"
#include "CmdState.h"
#include "DrawPath.h"
#include "Dx12CommandList.h"
#include "ResourceTracker.h"
#include "PresentPass.h"
#include "ShimObjects.h"

struct DumpedTexture {
	// Referenced, to be there to copy from when the frame is presented
	ID3D12Resource *resource;
	uint32_t hash;
	// Of the view the first draw read it through, which unlike the
	// resource's is never typeless
	DXGI_FORMAT view_format;
	// The files of the draws that read it
	std::vector<std::wstring> names;
};

struct TextureCopy {
	size_t texture;
	ID3D12Resource *readback;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
	UINT rows;
	UINT64 row_bytes;
	DXGI_FORMAT format;
};

// As much as is copied before waiting for the GPU and writing it out
const UINT64 BATCH_BYTES = 256ull << 20;

static const unsigned CAPTURE_WAIT_PRESENTS = 5;
static constexpr int dhash_field_size = sizeof(" dhash_status=no_initialized_mip") - 1;

static FILE *log_file;
static std::unordered_map<std::shared_ptr<Dx12DHashResult>, std::vector<fpos_t>> pending_hashes;
static UINT hash_presents;
static std::vector<DumpedTexture> textures;
static std::unordered_map<ID3D12Resource*, size_t> texture_index;
static UINT textures_written, textures_failed;
static bool links_failed;

void Dx12FinishCaptureLog(bool allow_pending)
{
	if (!log_file)
		return;
	const bool finish = !allow_pending || ++hash_presents >= CAPTURE_WAIT_PRESENTS;
	bool timed_out = false;
	std::erase_if(pending_hashes, [&](const auto &entry) {
		bool pending;
		auto field = Dx12CaptureHashField(*entry.first, pending);
		if (pending && !finish)
			return false;
		timed_out |= pending;
		for (const auto &pos : entry.second)
			if (fsetpos(log_file, &pos) == 0)
				fputs(field.c_str(), log_file);
		return true;
	});
	if (!pending_hashes.empty())
		return;
	if (timed_out)
		DesktopAnalysis::Missing("texture fingerprints did not complete");
	bool saved = !ferror(log_file);
	saved = fclose(log_file) == 0 && saved;
	log_file = nullptr;
	DesktopAnalysis::LogClosed(saved);
}

void Dx12EndCaptureLog(FILE *file)
{
	log_file = file;
	hash_presents = 0;
	Dx12FinishCaptureLog(true);
}

static uint32_t hash_of(ID3D11Resource *resource)
{
	return resource ? GetResourceHash(resource) : 0;
}

using Microsoft::WRL::ComPtr;
using Options = FrameAnalysisOptions;
using Kind = CapturedBuffer::Kind;

struct Dx12CaptureFence {
	ComPtr<ID3D12Fence> fence;
	std::atomic<UINT64> submitted = 0;
	bool timed_out = false;
	ComPtr<ID3D12Resource> page;
	UINT64 capacity = 0, used = 0;
};

void Dx12CaptureSubmitted(ID3D12CommandQueue *queue, Dx12CaptureFence &capture)
{
	auto value = capture.submitted.load() + 1;
	if (SUCCEEDED(queue->Signal(capture.fence.Get(), value)))
		capture.submitted.store(value);
}

struct Dx12Readback final : CaptureReadback {
	ComPtr<ID3D12Resource> buffer;
	std::shared_ptr<Dx12CaptureFence> completion;
	size_t offset = 0, bytes;
	BYTE *mapped = nullptr;

	~Dx12Readback()
	{
		if (mapped) {
			D3D12_RANGE nothing{};
			buffer->Unmap(0, &nothing);
		}
	}

	std::span<BYTE> Map() override
	{
		if (!mapped) {
			auto value = completion->submitted.load();
			auto *fence = completion->fence.Get();
			if (!value || completion->timed_out)
				return {};
			if (fence->GetCompletedValue() < value) {
				HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
				if (!event)
					return {};
				bool done = SUCCEEDED(fence->SetEventOnCompletion(value, event))
					&& WaitForSingleObject(event, 5000) == WAIT_OBJECT_0;
				CloseHandle(event);
				if (!done) {
					completion->timed_out = true;
					return {};
				}
			}
			D3D12_RANGE range{offset, offset + bytes};
			if (fence->GetCompletedValue() == UINT64_MAX || FAILED(buffer->Map(0, &range, reinterpret_cast<void**>(&mapped))))
				return {};
		}
		return {mapped + offset, bytes};
	}
};

static bool allocate_readback(UINT64 bytes, ID3D12Resource **out)
{
	D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK};
	D3D12_RESOURCE_DESC buffer{};
	buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	buffer.Width = bytes;
	buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
	buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	return SUCCEEDED(dx12_shim->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
		D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(out)));
}

bool Dx12ReadPresentImage(ShimResource *image, BYTE *pixels, size_t pitch, size_t size)
{
	D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
	UINT64 bytes, row;
	UINT rows;
	dx12_shim->device->GetCopyableFootprints(&image->desc, 0, 1, 0, &dst.PlacedFootprint, &rows, &row, &bytes);
	ComPtr<ID3D12Resource> buffer;
	if (!bytes || bytes == UINT64_MAX || row > pitch || rows > size / pitch ||
			!allocate_readback(bytes, &buffer) || !Dx12ShimTransition(image, D3D12_RESOURCE_STATE_COPY_SOURCE))
		return false;
	src.pResource = image->resource;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	dst.pResource = buffer.Get();
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	Dx12ShimList()->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	Dx12ShimDeferRelease(buffer.Get());
	auto fence = Dx12ShimPendingFence();
	if (!Dx12ShimTransition(image, D3D12_RESOURCE_STATE_PRESENT) || FAILED(Dx12ShimSubmitAndWait()) ||
			!Dx12ShimFenceReached(fence) || Dx12ShimSubmissionDiscarded(fence))
		return false;
	void *mapped;
	D3D12_RANGE range{0, bytes}, none{};
	if (FAILED(buffer->Map(0, &range, &mapped)))
		return false;
	for (size_t y = 0; y < rows; ++y)
		memcpy(pixels + pitch * y, static_cast<BYTE*>(mapped) + dst.PlacedFootprint.Footprint.RowPitch * y, row);
	buffer->Unmap(0, &none);
	return true;
}

static std::shared_ptr<Dx12Readback> readback(Dx12GraphicsCommandList *list, UINT64 bytes)
{
	if (!bytes || list->mBundle || list->mInRenderPass)
		return {};
	if (!list->mCaptureFence) {
		auto completion = std::make_shared<Dx12CaptureFence>();
		if (FAILED(dx12_shim->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&completion->fence))))
			return {};
		list->mCaptureFence = std::move(completion);
	}
	auto &pool = *list->mCaptureFence;
	constexpr UINT64 alignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
	if (bytes > UINT_MAX)
		return {};
	UINT64 padded = (bytes + alignment - 1) & ~(alignment - 1);
	auto data = std::make_shared<Dx12Readback>();
	data->completion = list->mCaptureFence;
	data->bytes = bytes;
	if (padded > pool.capacity - pool.used) {
		UINT64 capacity = (std::max)(padded, UINT64(1 << 20));
		ComPtr<ID3D12Resource> page;
		if (!FrameCapture::Current()->Reserve(capacity) || !allocate_readback(capacity, &page))
			return {};
		Dx12ShimPin(list, page.Get());
		if (padded == capacity) {
			data->buffer = std::move(page);
			return data;
		}
		pool.page = std::move(page);
		pool.capacity = capacity;
		pool.used = 0;
	}
	data->buffer = pool.page;
	data->offset = pool.used;
	pool.used += padded;
	return data;
}

static std::shared_ptr<CaptureReadback> copy_buffer(Dx12GraphicsCommandList *list, UINT64 address, UINT64 bytes,
		D3D12_RESOURCE_STATES usage)
{
	ID3D12Resource *source;
	UINT64 offset;
	Dx12ResourceInfo info;
	if (!address || !Dx12FindBuffer(address, &source, &offset) || !Dx12GetResourceInfo(source, &info)
			|| offset > info.desc.Width || bytes > info.desc.Width - offset)
		return {};
	const auto &transitions = list->TextureTransitions(source, 1, false);
	LONG state = transitions.recorded ? transitions.states[0] : D3D12_RESOURCE_STATE_COMMON;
	if (state < 0)
		return {};
	auto data = readback(list, bytes);
	if (!data)
		return {};
	// A buffer promoted to a read-only state can also promote to COPY_SOURCE.
	// An explicit transition, or UAV access, must be restored on the same list.
	bool transition = info.heap_type != D3D12_HEAP_TYPE_UPLOAD && !(state & D3D12_RESOURCE_STATE_COPY_SOURCE)
		&& (state != D3D12_RESOURCE_STATE_COMMON || usage == D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	D3D12_RESOURCE_BARRIER barrier{};
	barrier.Transition = {source, 0, state ? D3D12_RESOURCE_STATES(state) : usage, D3D12_RESOURCE_STATE_COPY_SOURCE};
	if (transition)
		list->mOrig->ResourceBarrier(1, &barrier);
	list->mOrig->CopyBufferRegion(data->buffer.Get(), data->offset, source, offset, bytes);
	if (transition) {
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		list->mOrig->ResourceBarrier(1, &barrier);
	}
	return data;
}

static DXGI_FORMAT plane_format(DXGI_FORMAT format);

static bool copy_image(FrameCapture &session, Dx12GraphicsCommandList *list, ID3D11Resource *image,
		DXGI_FORMAT format, const std::wstring &name)
{
	if (list->mBundle || list->mInRenderPass)
		return false;
	Dx12GameListResources resources(list);
	auto *native = resources.TransitionGameTexture(image, D3D12_RESOURCE_STATE_COPY_SOURCE);
	if (!native)
		return false;
	auto desc = native->GetDesc();
	if (desc.SampleDesc.Count != 1)
		return false;
	D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
	UINT64 bytes;
	dx12_shim->device->GetCopyableFootprints(&desc, 0, 1, 0, &dst.PlacedFootprint, nullptr, nullptr, &bytes);
	auto copy = readback(list, bytes);
	if (!copy)
		return false;
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dst.pResource = copy->buffer.Get();
	dst.PlacedFootprint.Offset = copy->offset;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	src.pResource = native;
	list->mOrig->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
	auto &fp = dst.PlacedFootprint.Footprint;
	if (fp.Format != desc.Format || format == DXGI_FORMAT_UNKNOWN)
		format = plane_format(fp.Format);
	session.Image(name, {format, fp.Width, fp.Height, fp.RowPitch}, std::move(copy));
	return true;
}

void Dx12DumpResource(FrameCapture &session, ID3D11Resource *resource, const std::wstring &name,
		DXGI_FORMAT format, UINT stride, UINT offset)
{
	auto *list = Dx12ScopeCommandList();
	auto *binding = ShimResourceOf(resource);
	if (list && binding->dimension == D3D11_RESOURCE_DIMENSION_BUFFER && offset < binding->desc.Width) {
		UINT64 va = binding->game_va ? binding->game_va : binding->foreign_va;
		if (va)
			return session.Buffer(name, {Kind::Resource, -1, stride}, copy_buffer(list, va + offset,
				binding->desc.Width - offset, D3D12_RESOURCE_STATE_GENERIC_READ));
	}
	if (list && binding->dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D && binding->foreign &&
			copy_image(session, list, resource, format, name))
		return;
	session.Missing(name, "no readable resource in this command list");
}

static void remember(ID3D12Resource *resource, uint32_t hash, DXGI_FORMAT view_format, const wchar_t *name)
{
	auto found = texture_index.find(resource);

	if (found == texture_index.end()) {
		resource->AddRef();
		found = texture_index.emplace(resource, textures.size()).first;
		textures.push_back({ resource, hash, view_format });
	}
	textures[found->second].names.push_back(name);
}

static void capture_view(FrameCapture &session, Dx12GraphicsCommandList *list, const std::wstring &name,
		const Dx12ResourceInfo &info, const Dx12DescriptorSlot &view, UINT binding, D3D12_RESOURCE_STATES usage)
{
	UINT stride = view.format ? UINT(DirectX::BitsPerPixel(DXGI_FORMAT(view.format)) / 8)
		: binding < DX12_BUFFER_FLOAT ? binding : 4;
	if (!stride || !view.size || !info.va || view.offset >= info.desc.Width / stride ||
			view.size > info.desc.Width / stride - view.offset)
		return session.Missing(name, "unknown buffer view range");
	if (!DesktopAnalysis::ReserveResource())
		return;
	session.Buffer(name, {Kind::Resource, -1, stride}, copy_buffer(list, info.va + view.offset * stride,
		UINT64(view.size) * stride, usage));
}

static void pass_view(DesktopAnalysis::PassDraw &draw, std::string slot, const Dx12DescriptorSlot &view,
		const Dx12ResourceInfo &info, UINT binding = 0)
{
	const auto &desc = info.desc;
	if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
		UINT64 stride = view.format ? DirectX::BitsPerPixel(DXGI_FORMAT(view.format)) / 8
			: binding < DX12_BUFFER_FLOAT ? binding : 4;
		if (!stride || view.offset > desc.Width / stride || view.size > desc.Width / stride - view.offset) {
			draw.partial = true;
			return;
		}
		draw.Buffer(std::move(slot), info.serial, view.offset * stride, view.size * stride);
		return;
	}
	bool input = view.kind == DX12_VIEW_SRV;
	UINT mip = input ? view.texture.first_mip : view.target.mip;
	if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || mip >= 32 ||
			(desc.MipLevels && mip >= desc.MipLevels) || (desc.DepthOrArraySize > 1 && (input || view.target.slices != 1)) ||
			(input && (view.dimension == D3D12_SRV_DIMENSION_TEXTURE2DARRAY ||
				(view.dimension == D3D12_SRV_DIMENSION_TEXTURE2D && !view.texture.component_mapping))) ||
			(view.kind == DX12_VIEW_UAV && view.dimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY)) {
		draw.partial = true;
		return;
	}
	draw.views.push_back({std::move(slot), info.serial, (std::max)(1u, UINT(desc.Width >> mip)),
		(std::max)(1u, desc.Height >> mip), view.format ? UINT(view.format) : UINT(desc.Format),
		desc.SampleDesc.Count, mip, input ? 0u : view.target.slice, input ? 0u : view.target.plane});
}

void Dx12RecordPass(Dx12GraphicsCommandList *list, const Dx12PipelineInfo *pipeline, bool targets_only,
		const Dx12SkinCapture *skin)
{
	auto *passes = DesktopAnalysis::Passes();
	auto *row = passes ? passes->Current() : nullptr;
	if (!row)
		return;
	auto &draw = *row;
	const auto &state = list->mState;
	draw.partial = targets_only;
	draw.blended = pipeline->blended;
	draw.boundary = (UINT64(list->mResets) << 32) | list->mCapturePass;
	auto buffer = [&](std::string slot, UINT64 va, UINT64 bytes) {
		ID3D12Resource *resource;
		UINT64 offset, id;
		if (Dx12FindBuffer(va, &resource, &offset, &id))
			draw.Buffer(std::move(slot), id, offset, bytes);
		else
			draw.partial = true;
	};
	auto target = [&](std::string slot, const Dx12DescriptorSlot &view, UINT binding = 0) {
		Dx12ResourceInfo info{};
		if (view.resource && Dx12GetResourceInfo(view.resource, &info)) {
			pass_view(draw, std::move(slot), view, info, binding);
			return;
		}
		// Swap-chain buffers do not go through CreateCommittedResource.
		if (view.kind == DX12_VIEW_RTV && view.resource) {
			Microsoft::WRL::ComPtr<ID3D11Resource> buffer;
			buffer.Attach(Dx12ShimBackBuffer());
			if (buffer && ShimResourceOf(buffer.Get())->resource == view.resource) {
				info.desc = ShimResourceOf(buffer.Get())->desc;
				info.serial = UINT64(view.resource) | (1ull << 63);
				pass_view(draw, std::move(slot), view, info, binding);
				return;
			}
		}
		draw.partial = true;
	};
	bool compute = pipeline->shaders[DX12_STAGE_CS] != nullptr;
	if (!compute) {
		for (UINT i = 0; i < state.render_target_count; ++i)
			target("o" + std::to_string(i), state.render_targets[i]);
		if (state.has_depth_stencil)
			target("oD", state.depth_stencil);
		if (targets_only)
			return;
		for (auto mask = pipeline->vb_slots; mask; mask &= mask - 1) {
			UINT i = std::countr_zero(mask);
			auto &vb = state.vertex_buffers[i];
			if (vb.BufferLocation)
				buffer("vb" + std::to_string(i), vb.BufferLocation, vb.SizeInBytes);
		}
	}
	if (targets_only)
		return;
	if (skin && skin->output_va)
		buffer("skin", skin->output_va, UINT64(skin->vertex_count) * skin->vertex_stride);
	auto stage = compute ? DX12_STAGE_CS : DX12_STAGE_PS;
	auto *shader = pipeline->shaders[stage];
	auto *signature = Dx12ListRootSignature(list, compute);
	if (!shader || !signature || skin)
		return;
	for (auto mask = shader->uav; mask; mask &= mask - 1) {
		UINT i = std::countr_zero(mask);
		Dx12DescriptorSlot view{};
		if (Dx12ResolveRegister(&state, signature, stage, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, i, &view))
			target((compute ? "cs-u" : "ps-u") + std::to_string(i), view, shader->uav_buffer[i]);
		else
			draw.partial = true;
	}
}

static void dump_textures(Dx12GraphicsCommandList *list, const Dx12PipelineInfo *pipeline, Dx12ShaderStage stage,
		FrameCapture &session)
{
	auto *log_file = session.log;
	const Dx12RootSignatureInfo *signature = Dx12ListRootSignature(list, stage == DX12_STAGE_CS);
	const Dx12ShaderInfo *shader = pipeline->shaders[stage];
	ID3D11ShaderResourceView *srv;
	Dx12DescriptorSlot view;
	Dx12ResourceInfo info;
	wchar_t binding[32];
	uint32_t hash;
	UINT reg;

	auto *passes = DesktopAnalysis::Passes();
	auto *draw = passes ? passes->Current() : nullptr;
	if (!shader || !shader->reflected || !signature) {
		if (draw)
			draw->partial = true;
		return;
	}

	for (reg = 0; reg < 128; reg++) {
		if (!(shader->srv[reg / 64] & (1ull << (reg % 64))))
			continue;
		// Has the texture hashed the way the mods get to see it
		srv = Dx12ScopeShaderResource(stage, reg);
		if ((!srv && !draw) || !Dx12ResolveRegister(&list->mState, signature, stage, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, reg, &view)
		    || !view.resource || !Dx12GetResourceInfo(view.resource, &info)) {
			if (draw)
				draw->partial = true;
			continue;
		}
		if (draw)
			pass_view(*draw, std::string(dx12_stage_names[stage]) + "-t" + std::to_string(reg), view, info, shader->srv_buffer[reg]);
		if (!srv)
			continue;
		hash = hash_of(ShimViewOf(srv)->resource11);

		if (log_file) {
			if (info.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				fprintf(log_file, "       %s-t%u=%08x buffer of %llu bytes\n", dx12_stage_names[stage], reg, hash, info.desc.Width);
			} else {
				fprintf(log_file, "       %s-t%u=%08x %llux%u format=%u mips=%u%s", dx12_stage_names[stage], reg, hash,
					info.desc.Width, info.desc.Height, view.format ? view.format : info.desc.Format, info.desc.MipLevels,
					info.has_data_hash ? "" : " (hash of the description alone)");
				if (G->analyse_fingerprints && info.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
					fprintf(log_file, " fp_resource=%llu", info.serial);
					const auto *shim = static_cast<ShimShaderResourceView*>(srv);
					if (shim->mDesc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D) {
						fprintf(log_file, " fp_view=%u,%u,%u,%u", shim->mDesc.Texture2D.MostDetailedMip,
							shim->Texture2DMipCount(info.desc.MipLevels), shim->dhash_min_mip, shim->dhash_component_mapping);
					}
				}
				for (int kind = 0; kind <= int(G->analyse_fingerprints); ++kind) {
					TextureHashQuery query{ShimViewOf(srv)->resource11, srv};
					if (kind)
						query.hash.value = TextureFingerprint{};
					Dx12HashCapture capture;
					if (Dx12GetTextureDHash(query, G->dhash_mip_size, G->dhash_allow_rehash, &capture)) {
						fputs(query.hash.log_field(query.sample.mip).c_str(), log_file);
					} else if (capture.result) {
						// Reserve the field until the GPU has executed this draw's list.
						fpos_t pos;
						if (fgetpos(log_file, &pos) == 0) {
							pending_hashes[capture.result].push_back(pos);
							fprintf(log_file, "%*s", kind ? TextureHash::fingerprint_field_size : dhash_field_size, "");
						}
					} else
						fprintf(log_file, " %s_status=%s", kind ? "fp" : "dhash", capture.failure);
				}
				fputc('\n', log_file);
			}
		}

		if (!(session.options & Options::DUMP_SRV))
			continue;
		swprintf_s(binding, L"%S-t%u", dx12_stage_names[stage], reg);
		auto name = session.Name(binding, hash);
		if (info.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
			if (session.options & Options::FMT_BUF_MASK)
				capture_view(session, list, name, info, view, shader->srv_buffer[reg], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		} else if (info.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && info.desc.SampleDesc.Count == 1) {
			if (DesktopAnalysis::ReserveResource() && !copy_image(session, list, ShimViewOf(srv)->resource11, (DXGI_FORMAT)view.format, name))
				remember(view.resource, hash, (DXGI_FORMAT)view.format, (name + L".dds").c_str());
		} else
			session.Missing(name, "unsupported SRV dimension or sample count");
	}
}

void Dx12FrameDumpDraw(Dx12GraphicsCommandList *list, const Dx12PipelineInfo *pipeline, DrawCallInfo &call,
		const Dx12SkinCapture *skin, const Dx12IndirectCommand *indirect)
{
	UINT64 hashes[DX12_STAGE_COUNT]{};
	for (UINT stage = 0; stage < DX12_STAGE_COUNT; ++stage)
		if (pipeline->shaders[stage])
			hashes[stage] = pipeline->shaders[stage]->hash;
	auto &session = FrameCapture::Begin("D3D12", list, call, hashes);
	if (indirect)
		indirect->Log(session.log);
	// The GPU supplies root values from the argument buffer after recording.
	if (indirect && indirect->info.changes_root) {
		Dx12RecordPass(list, pipeline, true);
		return;
	}
	Dx12RecordPass(list, pipeline, false, skin);
	if (skin && session.log) {
		fprintf(session.log, "       skinning vertex_count=%u vertex_stride=%u", skin->vertex_count, skin->vertex_stride);
		if (skin->vlr)
			fprintf(session.log, " virtual_vlr_hash=%08x", skin->vlr);
		if (skin->blend)
			fprintf(session.log, " virtual_blend_hash=%08x", skin->blend);
		if (skin->position)
			fprintf(session.log, " virtual_position_hash=%08x", skin->position);
		if (skin->original_position && skin->original_position != skin->position)
			fprintf(session.log, " original_position_hash=%08x", skin->original_position);
		fputc('\n', session.log);
	}
	auto *batch = DesktopAnalysis::Bindings();
	const auto &state = list->mState;
	bool compute = pipeline->shaders[DX12_STAGE_CS] != nullptr;
	if (!compute) {
		std::vector<D3D11_INPUT_ELEMENT_DESC> elements;
		if (session.options & Options::DUMP_VB) {
			for (const auto &e : pipeline->input_layout)
				elements.push_back({e.semantic.c_str(), e.index, e.format, e.slot, e.offset,
					e.per_instance ? D3D11_INPUT_PER_INSTANCE_DATA : D3D11_INPUT_PER_VERTEX_DATA, e.step_rate});
		}
		auto layout = batch ? batch->Layout(elements) : 0;
		session.Mesh(call, pipeline->vb_slots, D3D11_PRIMITIVE_TOPOLOGY(state.topology), elements,
			[&](const CapturedBuffer &desc) {
				if (desc.kind == Kind::Index) {
					const auto &ib = state.index_buffer;
					if (batch)
						batch->Add({session.frame, session.number, "ib", "ib", ib.SizeInBytes, 0, 0, 0, 0,
							unsigned(ib.Format), unsigned(state.topology)});
					return copy_buffer(list, ib.BufferLocation, ib.SizeInBytes, D3D12_RESOURCE_STATE_INDEX_BUFFER);
				}
				const auto &vb = state.vertex_buffers[desc.slot];
				if (batch)
					batch->Add({session.frame, session.number, "vb" + std::to_string(desc.slot), "vb",
						vb.SizeInBytes, 0, 0, vb.StrideInBytes, layout, 0, unsigned(state.topology)});
				return copy_buffer(list, vb.BufferLocation, vb.SizeInBytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
			});
	}
	const auto *signature = Dx12ListRootSignature(list, compute);
	for (UINT i = 0; i < DX12_STAGE_COUNT; ++i) {
		auto stage = Dx12ShaderStage(i);
		const auto *shader = pipeline->shaders[stage];
		if (!shader || !signature)
			continue;
		if (session.options & Options::DUMP_CB) {
			for (auto slots = shader->cbv; slots; slots &= slots - 1) {
				int slot = std::countr_zero(slots);
				Dx12DescriptorSlot view{};
				if (!Dx12ResolveRegister(&state, signature, stage, D3D12_DESCRIPTOR_RANGE_TYPE_CBV, slot, &view)
						|| !DesktopAnalysis::ReserveResource())
					continue;
				UINT bytes = slot < DX12_CB_SIZES ? shader->cb_bytes[slot] : 0;
				if (!bytes || (view.size && view.size < bytes))
					bytes = view.size;
				wchar_t name[32];
				swprintf_s(name, L"%S-cb%d", dx12_stage_names[stage], slot);
				if (batch) {
					DesktopAnalysis::BufferBinding row{session.frame, session.number,
						std::string(dx12_stage_names[stage]) + "-cb" + std::to_string(slot), "cb", bytes};
					row.space = 0;
					row.binding = slot;
					row.stride = 16;
					batch->Add(std::move(row));
				}
				session.Buffer(session.Name(name), {Kind::Constant, slot},
					copy_buffer(list, view.offset, bytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER));
			}
		}
		dump_textures(list, pipeline, stage, session);
	}
}

void Dx12FrameDumpOutputs(Dx12GraphicsCommandList *list, const Dx12PipelineInfo *pipeline)
{
	auto *session = FrameCapture::Current();
	if (!session)
		return;
	auto target = [&](ID3D11View *view, const std::wstring &binding) {
		if (!view || !DesktopAnalysis::ReserveResource())
			return;
		auto *v = ShimViewOf(view);
		auto name = session->Name(binding, hash_of(v->resource11));
		if (!copy_image(*session, list, v->resource11, v->format, name))
			session->Missing(name, "attachment state or layout unavailable");
	};
	bool compute = pipeline->shaders[DX12_STAGE_CS] != nullptr;
	if (!compute && (session->options & Options::DUMP_DEPTH))
		target(Dx12ScopeDepthStencil(), L"oD");
	if (!(session->options & Options::DUMP_RT))
		return;
	if (!compute) {
		for (UINT i = 0; i < list->mState.render_target_count; ++i)
			target(Dx12ScopeRenderTarget(i), L"o" + std::to_wstring(i));
	}
	auto stage = compute ? DX12_STAGE_CS : DX12_STAGE_PS;
	auto *shader = pipeline->shaders[stage];
	auto *signature = Dx12ListRootSignature(list, compute);
	if (!shader || !signature)
		return;
	for (auto slots = shader->uav; slots; slots &= slots - 1) {
		int slot = std::countr_zero(slots);
		auto name = (compute ? L"cs-u" : L"ps-u") + std::to_wstring(slot);
		Dx12DescriptorSlot view{};
		Dx12ResourceInfo info;
		if (!Dx12ResolveRegister(&list->mState, signature, stage, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, slot, &view)
				|| !view.resource || !Dx12GetResourceInfo(view.resource, &info))
			continue;
		if (info.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
			if (session->options & Options::FMT_BUF_MASK)
				capture_view(*session, list, session->Name(name), info, view, shader->uav_buffer[slot], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		} else
			target(Dx12ScopeUnorderedAccess(stage, slot), name);
	}
}

// What a copy of one plane of a depth stencil texture comes as
static DXGI_FORMAT plane_format(DXGI_FORMAT format)
{
	switch (format) {
	case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
	case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
	case DXGI_FORMAT_R8_TYPELESS: return DXGI_FORMAT_R8_UNORM;
	}
	return format;
}

static void note(const DumpedTexture *texture, const char *text)
{
	DesktopAnalysis::Missing(text);
	if (log_file)
		fprintf(log_file, "%08x at 0x%p not written: %s\n", texture->hash, texture->resource, text);
	textures_failed++;
}

// Records the copy of the texture to a buffer that can be read. 0 if there is
// nothing to wait for, otherwise the size of the buffer.
static UINT64 record_copy(size_t index, TextureCopy *copy)
{
	const DumpedTexture *texture = &textures[index];
	D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
	D3D12_RESOURCE_BARRIER barrier = {};
	Dx12ResourceInfo info;
	UINT64 bytes = 0;

	if (!Dx12GetResourceInfo(texture->resource, &info)) {
		note(texture, "no longer known");
		return 0;
	}
	// A copy needs the state of what it reads, and a barrier the state
	// that is left: without it there is nothing to record
	if (info.top_state == DX12_STATE_UNKNOWN) {
		note(texture, "the state the game has it in is not known");
		return 0;
	}
	if (!Dx12ShimReadGameResource(texture->resource)) {
		note(texture, "the game has it evicted");
		return 0;
	}

	dx12_shim->device->GetCopyableFootprints(&info.desc, 0, 1, 0, &copy->footprint, &copy->rows, &copy->row_bytes, &bytes);
	if (!bytes || bytes == UINT64_MAX) {
		note(texture, "no layout to copy it in");
		return 0;
	}

	if (!DesktopAnalysis::Reserve(bytes))
		return 0;
	if (!allocate_readback(bytes, &copy->readback)) {
		note(texture, "no memory to copy it to");
		return 0;
	}

	copy->texture = index;
	if (copy->footprint.Footprint.Format != info.desc.Format)
		copy->format = plane_format(copy->footprint.Footprint.Format);
	else
		copy->format = texture->view_format ? texture->view_format : info.desc.Format;

	// Of the subresource that is copied alone: the others may be in
	// states of their own
	barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	barrier.Transition.pResource = texture->resource;
	barrier.Transition.Subresource = 0;
	barrier.Transition.StateBefore = (D3D12_RESOURCE_STATES)info.top_state;
	barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
	if (barrier.Transition.StateBefore != barrier.Transition.StateAfter)
		Dx12ShimList()->ResourceBarrier(1, &barrier);

	dst.pResource = copy->readback;
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dst.PlacedFootprint = copy->footprint;
	src.pResource = texture->resource;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	Dx12ShimList()->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);

	if (barrier.Transition.StateBefore != barrier.Transition.StateAfter) {
		std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
		Dx12ShimList()->ResourceBarrier(1, &barrier);
	}

	// Both outlive the copy, whatever becomes of waiting for it
	Dx12ShimDeferRelease(copy->readback);
	Dx12ShimDeferRelease(texture->resource);
	return bytes;
}

static bool write_dds(const wchar_t *path, const TextureCopy *copy)
{
	// DDS_HEADER and DDS_HEADER_DXT10, after the magic number
	struct {
		UINT32 magic, size, flags, height, width, linear_size, depth, mips, reserved[11];
		UINT32 pf_size, pf_flags, pf_four_cc, pf_bits[5];
		UINT32 caps[4], reserved2;
		UINT32 format, dimension, misc, array_size, misc2;
	} header = {};
	// The buffer ends with the last row, without the padding of the others
	D3D12_RANGE range = { (SIZE_T)copy->footprint.Offset, (SIZE_T)(copy->footprint.Offset
		+ (UINT64)copy->footprint.Footprint.RowPitch * (copy->rows - 1) + copy->row_bytes) }, nothing = {};
	FILE *file = NULL;
	void *data;
	UINT row;
	bool ok = true;

	if (FAILED(copy->readback->Map(0, &range, &data)))
		return false;

	header.magic = 0x20534444;
	header.size = 124;
	// CAPS, HEIGHT, WIDTH, PIXELFORMAT, LINEARSIZE
	header.flags = 0x81007;
	header.height = copy->footprint.Footprint.Height;
	header.width = copy->footprint.Footprint.Width;
	header.linear_size = (UINT32)(copy->row_bytes * copy->rows);
	header.mips = 1;
	header.pf_size = 32;
	// FOURCC "DX10"
	header.pf_flags = 4;
	header.pf_four_cc = 0x30315844;
	// TEXTURE
	header.caps[0] = 0x1000;
	header.format = copy->format;
	header.dimension = D3D11_RESOURCE_DIMENSION_TEXTURE2D;
	header.array_size = 1;

	wfopen_ensuring_access(&file, path, L"wb");
	if (file) {
		ok = fwrite(&header, sizeof(header), 1, file) == 1;
		for (row = 0; ok && row < copy->rows; row++) {
			ok = fwrite((const BYTE*)data + copy->footprint.Offset + (UINT64)row * copy->footprint.Footprint.RowPitch,
				(size_t)copy->row_bytes, 1, file) == 1;
		}
		fclose(file);
	}
	copy->readback->Unmap(0, &nothing);
	return file && ok;
}

// One file per texture, and a name for it per draw that read it
static void link_names(const DumpedTexture *texture, const std::wstring &base)
{
	std::wstring target = base + L".dds", link, another;
	UINT copies = 0;

	for (const std::wstring &name : texture->names) {
		link = FrameCapture::Current()->path + L"\\" + name;
		if (CreateHardLinkW(link.c_str(), target.c_str(), NULL))
			continue;
		// A file only takes so many names
		if (GetLastError() == ERROR_TOO_MANY_LINKS) {
			another = base + L"." + std::to_wstring(++copies) + L".dds";
			if (CopyFileW(target.c_str(), another.c_str(), FALSE) && CreateHardLinkW(link.c_str(), another.c_str(), NULL)) {
				target = another;
				continue;
			}
		}
		if (!links_failed && log_file)
			fprintf(log_file, "Unable to link %S to %S (error %lu): the files are in the deduped folder alone\n",
				link.c_str(), target.c_str(), GetLastError());
		DesktopAnalysis::Missing("texture link failed");
		links_failed = true;
		return;
	}
}

static void write_batch(std::vector<TextureCopy> *batch, const FrameCapture &session)
{
	UINT64 fence;
	bool done;

	if (batch->empty())
		return;
	fence = Dx12ShimPendingFence();
	done = SUCCEEDED(Dx12ShimSubmitAndWait()) && Dx12ShimFenceReached(fence) && !Dx12ShimSubmissionDiscarded(fence);

	for (TextureCopy &copy : *batch) {
		const DumpedTexture *texture = &textures[copy.texture];

		if (!done) {
			note(texture, "the GPU did not get to copying it");
			copy.readback->Release();
			continue;
		}

		// The textures a hash stands for are not always one: the ones
		// the game fills in later are hashed by their description
		auto name = std::format(L"{:08x}-{:04}", texture->hash, copy.texture);
		if (session.frame)
			name = std::format(L"{}.{}", session.frame, name);
		auto base = session.path + L"\\deduped\\" + name;
		if (DesktopAnalysis::Active()) {
			const auto &footprint = copy.footprint.Footprint;
			const auto offset = copy.footprint.Offset;
			const size_t bytes = size_t(footprint.RowPitch) * (copy.rows - 1) + copy.row_bytes;
			D3D12_RANGE range{size_t(offset), size_t(offset) + bytes}, nothing{};
			void *data;
			if (SUCCEEDED(copy.readback->Map(0, &range, &data))) {
				auto &names = textures[copy.texture].names;
				for (auto &entry : names)
					entry = session.path + L"\\" + entry;
				FrameCapture::QueueImage(base, {copy.format, footprint.Width, footprint.Height, footprint.RowPitch},
					{static_cast<BYTE*>(data) + offset, bytes}, std::move(names));
				copy.readback->Unmap(0, &nothing);
			} else {
				note(texture, "texture readback failed");
			}
		} else if (write_dds((base + L".dds").c_str(), &copy)) {
			textures_written++;
			if (log_file) {
				fprintf(log_file, "%08x at 0x%p: deduped\\%S.dds, %ux%u format=%u, read by %Iu draws\n",
					texture->hash, texture->resource, name.c_str(), copy.footprint.Footprint.Width,
					copy.footprint.Footprint.Height, copy.format, texture->names.size());
			}
			if (!links_failed)
				link_names(texture, base);
		} else {
			note(texture, "the file could not be written");
		}
		copy.readback->Release();
	}
	batch->clear();
}

void Dx12FlushCapture(FrameCapture &session)
{
	if (textures.empty())
		return;
	log_file = session.log;
	textures_written = textures_failed = 0;
	links_failed = false;
	std::vector<TextureCopy> batch;
	TextureCopy copy;
	UINT64 bytes, batched = 0;
	size_t i;

	CreateDirectoryEnsuringAccess((session.path + L"\\deduped").c_str());
	if (log_file)
		fprintf(log_file, "\nTextures available only at presentation:\n");

	for (i = 0; i < textures.size(); i++) {
		copy = {};
		bytes = record_copy(i, &copy);
		if (!bytes)
			continue;
		batch.push_back(copy);
		batched += bytes;
		if (batched >= BATCH_BYTES) {
			write_batch(&batch, session);
			batched = 0;
		}
	}
	write_batch(&batch, session);

	for (DumpedTexture &texture : textures)
		texture.resource->Release();
	textures.clear();
	texture_index.clear();

	if (log_file && !DesktopAnalysis::Active())
		fprintf(log_file, "%u textures written at presentation, %u unavailable\n", textures_written, textures_failed);
	log_file = nullptr;
}
