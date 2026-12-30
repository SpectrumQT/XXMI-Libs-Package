#include "../Globals.h"
#include "../FrameCapture.h"
#include "Dx12CommandList.h"

#include <algorithm>
#include <bit>
#include <vector>

#include "Bridge.h"
#include "BufferHash.h"
#include "DrawPath.h"
#include "Dx12Device.h"
#include "FrameDump.h"
#include "HashDump.h"
#include "ResourceTracker.h"
#include "TextureHash.h"

// {E46EEB85-36B9-497A-947E-E9BA3B8724B4}
const GUID Dx12GraphicsCommandList::ProxyIID = { 0xe46eeb85, 0x36b9, 0x497a, { 0x94, 0x7e, 0xe9, 0xba, 0x3b, 0x87, 0x24, 0xb4 } };
void *Dx12GraphicsCommandList::sVtbl;

static const IID *const list_iids[] = {
	&__uuidof(ID3D12GraphicsCommandList), &__uuidof(ID3D12GraphicsCommandList1),
	&__uuidof(ID3D12GraphicsCommandList2), &__uuidof(ID3D12GraphicsCommandList3),
	&__uuidof(ID3D12GraphicsCommandList4), &__uuidof(ID3D12GraphicsCommandList5),
	&__uuidof(ID3D12GraphicsCommandList6), &__uuidof(ID3D12GraphicsCommandList7),
	&__uuidof(ID3D12GraphicsCommandList8), &__uuidof(ID3D12GraphicsCommandList9),
	&__uuidof(ID3D12GraphicsCommandList10),
};

Dx12GraphicsCommandList::Dx12GraphicsCommandList(Dx12Device *device, ID3D12GraphicsCommandList *orig) :
	mDevice(device),
	mRef(1),
	mDraws(0),
	mDispatches(0),
	mFastDraws(0),
	mResets(0),
	mWantedPipeline(NULL),
	mWantedGeneration(0),
	mWanted(false),
	mPinned(),
	mExecuted(false),
	mShimFence(0),
	mQueue(NULL),
	mPipelineMemo(),
	mMemoEpoch(0)
{
	mVersion = Dx12QueryNewest(orig, list_iids, ARRAYSIZE(list_iids), (void**)&mOrig);
	auto type = orig->GetType();
	mBundle = type == D3D12_COMMAND_LIST_TYPE_BUNDLE;
	mCopyList = type == D3D12_COMMAND_LIST_TYPE_COPY;
	mDevice->AddRef();
	Dx12ResetCmdState(&mState, NULL);
	ForgetInfo();
	sVtbl = *(void**)this;
}

bool Dx12GraphicsCommandList::Usable(REFIID riid)
{
	int version;

	if (IsEqualIID(riid, ProxyIID)
	    || IsEqualIID(riid, __uuidof(IUnknown))
	    || IsEqualIID(riid, __uuidof(ID3D12Object))
	    || IsEqualIID(riid, __uuidof(ID3D12DeviceChild))
	    || IsEqualIID(riid, __uuidof(ID3D12CommandList)))
		return true;

	version = Dx12FindIID(list_iids, ARRAYSIZE(list_iids), riid);
	return version >= 0 && version <= mVersion;
}

void Dx12GraphicsCommandList::Abandon()
{
	mOrig->Release();
	mDevice->Release();
	delete this;
}

HRESULT STDMETHODCALLTYPE Dx12GraphicsCommandList::QueryInterface(REFIID riid, void **ppvObject)
{
	HRESULT hr;

	if (!ppvObject)
		return E_POINTER;

	if (Usable(riid)) {
		AddRef();
		*ppvObject = this;
		return S_OK;
	}

	hr = mOrig->QueryInterface(riid, ppvObject);
	Dx12LogForwardedQuery("Dx12GraphicsCommandList", riid, hr);
	return hr;
}

ULONG STDMETHODCALLTYPE Dx12GraphicsCommandList::AddRef()
{
	mOrig->AddRef();
	return InterlockedIncrement(&mRef);
}

ULONG STDMETHODCALLTYPE Dx12GraphicsCommandList::Release()
{
	// Read first: once our reference is gone, so may be this object.
	ID3D12GraphicsCommandList10 *orig = mOrig;
	Dx12Device *device = mDevice;
	ULONG ref;

	ref = InterlockedDecrement(&mRef);
	if (ref) {
		orig->Release();
		return ref;
	}

	DiscardWrites();
	Dx12ShimPinsAbandoned(&mPins, mExecuted);
	if (!mExecuted) {
		Dx12AbandonTextureUploads(&mTextureUploads);
		Dx12AbandonBufferWrites(&mBufferWrites);
	}
	delete this;
	orig->Release();
	device->Release();
	return 0;
}

HRESULT STDMETHODCALLTYPE Dx12GraphicsCommandList::GetDevice(REFIID riid, void **ppvDevice)
{
	return mDevice->QueryInterface(riid, ppvDevice);
}

HRESULT STDMETHODCALLTYPE Dx12GraphicsCommandList::Close()
{
	if (mDraws)
		InterlockedAdd64(&dx12_stats.draws, mDraws);
	if (mDispatches)
		InterlockedAdd64(&dx12_stats.dispatches, mDispatches);
	InterlockedIncrement64(&dx12_stats.lists_closed);
	Dx12FlushFastDraws(this);

	HRESULT hr = mOrig->Close();
	if (mRays.Captured() && SUCCEEDED(hr))
		QueryPerformanceCounter(&mRays.closed);
	if (SUCCEEDED(hr))
		mRecordedDraws = mDraws + mBundleDraws;
	mDraws = mDispatches = 0;
	Dx12LogCloseFailure(mOrig, hr);
	return hr;
}

void Dx12GraphicsCommandList::ForgetInfo()
{
	// No object is at these addresses, so that none set is looked up too
	mInfoPipeline = (ID3D12PipelineState*)(uintptr_t)-1;
	mInfoSignature[0] = mInfoSignature[1] = (ID3D12RootSignature*)(uintptr_t)-1;
	mInfo = NULL;
	mSignatureInfo[0] = mSignatureInfo[1] = NULL;
	if (!++mMemoEpoch) {
		memset(mPipelineMemo, 0, sizeof(mPipelineMemo));
		memset(mTextureStates, 0, sizeof(mTextureStates));
		mMemoEpoch = 1;
	}
}

HRESULT STDMETHODCALLTYPE Dx12GraphicsCommandList::Reset(ID3D12CommandAllocator *pAllocator, ID3D12PipelineState *pInitialState)
{
	// A failed Reset leaves the list as it was, which may still be executed
	HRESULT hr = mOrig->Reset(pAllocator, pInitialState);

	if (FAILED(hr))
		return hr;

	mDraws = mDispatches = mFastDraws = 0;
	mRecordedDraws = mBundleDraws = 0;
	mBundleWrites.clear();
	mBundleWritesUnknown = false;
	mResets++;
	mSkinObservations.clear();
	mLod.entries.clear();
	mLod.truncated = false;
	mLodProgram.reset();
	mSkinChecks.clear();
	mSkinPredicates = nullptr;
	mSkinPredicateData = nullptr;
	mSkinPredicateCount = 0;
	auto commands = std::move(mRays.meshes.commands);
	auto triangles = std::move(mRays.meshes.triangles);
	commands.clear();
	triangles.clear();
	mRays = {};
	if (mRays.session && commands.capacity() * sizeof(Dx12Ray::Recording::Entry) +
			triangles.capacity() * sizeof(Dx12Ray::Triangle) <= 512 * 1024) {
		mRays.meshes.commands = std::move(commands);
		mRays.meshes.triangles = std::move(triangles);
	}
	Dx12ResetCmdState(&mState, pInitialState);
	mInRenderPass = false;
	mDepthCopy.source = nullptr;
	mShimReads.clear();
	DiscardWrites();
	ForgetInfo();
	mTransitions.clear();
	mAfterAliasing = 0;
	mDHashWrites.clear();
	mDHashRequests.clear();
	mCaptureFence.reset();
	mDHashBarriers.clear();
	if (!mExecuted) {
		Dx12AbandonTextureUploads(&mTextureUploads);
		Dx12AbandonBufferWrites(&mBufferWrites);
	}
	mBufferWrites.clear();
	mTextureUploads.clear();
	if (!mPins.empty())
		Dx12ShimPinsAbandoned(&mPins, mExecuted);
	memset(mPinned, 0, sizeof(mPinned));
	mLastDescriptorSpan = nullptr;
	mExecuted = false;
	mShimFence = 0;

	return hr;
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::ClearState(ID3D12PipelineState *pPipelineState)
{
	mDepthCopy.source = nullptr;
	mRays.pipeline = nullptr;
	mRays.predicated = false;
	Dx12ResetCmdState(&mState, pPipelineState);
	ForgetInfo();
	mOrig->ClearState(pPipelineState);
}

void Dx12GraphicsCommandList::CheckDepthWrite()
{
	const auto *pipeline = Dx12ListPipeline(this);
	if (!pipeline || pipeline->creation.empty() || !pipeline->shaders_known ||
	    Dx12DepthStencilAccess::From(pipeline->DepthStencil()).writes)
		mDepthCopy.source = nullptr;
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::DrawInstanced(UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation)
{
	if (mRays.TracksScene())
		mRays.Graphics(this);
	if (dx12_dump_draws)
		Dx12DumpDraw(this, "draw", VertexCountPerInstance, InstanceCount, StartVertexLocation, 0);
	mDraws++;
	if (Dx12DrawWanted(this) && Dx12Draw(this, false, VertexCountPerInstance, InstanceCount, StartVertexLocation, 0, StartInstanceLocation))
		return;
	if (mDepthCopy.source)
		CheckDepthWrite();
	mOrig->DrawInstanced(VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::DrawIndexedInstanced(UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation, INT BaseVertexLocation, UINT StartInstanceLocation)
{
	if (mRays.TracksCommands())
		mRays.Draw(this, Dx12RayRecording::DrawKind::Original, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
	if (dx12_dump_draws)
		Dx12DumpDraw(this, "indexed", IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation);
	mDraws++;
	if (Dx12DrawWanted(this) && Dx12Draw(this, true, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation))
		return;
	if (mDepthCopy.source)
		CheckDepthWrite();
	if (!mRays.TracksCommands() || !mRays.DrawRaster(this, IndexCountPerInstance, StartIndexLocation))
		mOrig->DrawIndexedInstanced(IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
	if (mRays.TracksCommands())
		mRays.Draw(this, Dx12RayRecording::DrawKind::Native, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::Dispatch(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ)
{
	if (dx12_dump_draws)
		Dx12DumpDraw(this, "dispatch", ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ, 0);
	mDispatches++;
	if (Dx12DrawWanted(this) && Dx12Dispatch(this, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ))
		return;
	if (mRays.TracksCommands())
		mRays.Dispatch(this, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
	else
		mOrig->Dispatch(ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
	if (!ThreadGroupCountX || !ThreadGroupCountY || !ThreadGroupCountZ)
		return;
	// A bundle's writes are when it is executed, see ExecuteBundle
	if (mBundle)
		Dx12BundleDispatched(this);
	else if (Dx12TrackGameWrites())
		Dx12GameDispatched(this);
}

void Dx12IndirectCommand::Issue(Dx12GraphicsCommandList *list, bool modified) const
{
	bool redirected = false;
	if (list->mRays.TracksCommands()) {
		if (modified)
			list->mRays.Unsupported(list, "modified indirect dispatch");
		else
			redirected = list->mRays.Indirect(list, info, signature, maximum, arguments, offset, count, count_offset);
	}
	if (!redirected)
		list->mOrig->ExecuteIndirect(signature, maximum, arguments, offset, count, count_offset);

	// ExecuteIndirect resets every root argument supplied by the argument buffer.
	if (info.constants || info.descriptors) {
		const bool compute = info.action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH ||
			info.action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
		auto &root = compute ? list->mState.compute : list->mState.graphics;
		root.constants_set |= info.constants;
		for (auto mask = info.constants; mask; mask &= mask - 1)
			root.constants[std::countr_zero(mask)] = 0;
		root.set |= info.descriptors;
		for (auto mask = info.descriptors; mask; mask &= mask - 1)
			root.values[std::countr_zero(mask)] = 0;
	}
}

void Dx12IndirectCommand::Log(FILE *file) const
{
	if (file)
		fprintf(file, "       maximum commands=%u stride=%u argument offset=%llu\n", maximum, info.stride, offset);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::ExecuteIndirect(ID3D12CommandSignature *pCommandSignature, UINT MaxCommandCount, ID3D12Resource *pArgumentBuffer, UINT64 ArgumentBufferOffset, ID3D12Resource *pCountBuffer, UINT64 CountBufferOffset)
{
	mDepthCopy.source = nullptr;
	if (dx12_dump_draws)
		Dx12DumpDraw(this, "indirect", MaxCommandCount, 0, 0, 0);
	mDraws++;
	Dx12IndirectSignature info;
	UINT size = sizeof(info);
	if (FAILED(pCommandSignature->GetPrivateData(Dx12IndirectSignature::key, &size, &info)) || size != sizeof(info))
		info = {};
	const bool dispatch = info.action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
	const Dx12IndirectCommand command{info, pCommandSignature, MaxCommandCount, pArgumentBuffer,
		ArgumentBufferOffset, pCountBuffer, CountBufferOffset};
	const bool handled = dispatch && MaxCommandCount && Dx12DrawWanted(this) && Dx12Dispatch(this, 0, 0, 0, &command);
	if (!handled && G->analyse_frame && MaxCommandCount && info.arguments && (info.action == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW ||
			info.action == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED || info.action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH)) {
		Dx12ShimLock();
		DrawCallInfo call;
		call.type = info.action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH ? DrawCall::DispatchIndirect :
			info.action == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ? DrawCall::DrawIndexedInstancedIndirect : DrawCall::DrawInstancedIndirect;
		UINT64 hashes[DX12_STAGE_COUNT]{};
		auto *pipeline = Dx12ListPipeline(this);
		if (pipeline)
			for (UINT i = 0; i < DX12_STAGE_COUNT; ++i)
				if (pipeline->shaders[i])
					hashes[i] = pipeline->shaders[i]->hash;
		if (auto *session = FrameCapture::RecordIssued("D3D12", this, call, hashes)) {
			if (pipeline)
				Dx12RecordPass(this, pipeline, true);
			command.Log(session->log);
		}
		Dx12ShimUnlock();
	}
	if (MaxCommandCount && info.action == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS)
		mRays.RecordDXR();
	if (!handled)
		command.Issue(this);
	if (!handled && MaxCommandCount && (dispatch || !info.arguments)) {
		const bool unknown = !info.arguments || info.writes_uav;
		if (mBundle) {
			if (unknown)
				mBundleWritesUnknown = true;
			else
				Dx12BundleDispatched(this);
		} else if (Dx12TrackGameWrites())
			Dx12GameDispatched(this, unknown);
	}
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::DispatchMesh(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ)
{
	mDepthCopy.source = nullptr;
	mDraws++;
	mOrig->DispatchMesh(ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
	if (mRays.TracksCommands())
		mRays.Unsupported(this, "mesh");
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetPredication(ID3D12Resource *buffer, UINT64 offset, D3D12_PREDICATION_OP operation)
{
	mDepthCopy.source = nullptr;
	mRays.predicated = buffer != nullptr;
	mOrig->SetPredication(buffer, offset, operation);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::CopyRaytracingAccelerationStructure(UINT64 dst, UINT64 src, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE mode)
{
	if (mRays.Active())
		mRays.CopyAS(this, dst, src, mode);
	mOrig->CopyRaytracingAccelerationStructure(dst, src, mode);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::DispatchRays(const D3D12_DISPATCH_RAYS_DESC *pDesc)
{
	mDispatches++;
	mRays.RecordDXR();
	InterlockedIncrement64(&dx12_stats.dispatch_rays);
	if (mRays.TracksScene() && pDesc)
		mRays.Trace(this, *pDesc);
	mOrig->DispatchRays(pDesc);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::BuildRaytracingAccelerationStructure(const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC *pDesc, UINT NumPostbuildInfoDescs, const D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC *pPostbuildInfoDescs)
{
	mRays.RecordDXR();
	InterlockedIncrement64(&dx12_stats.blas_builds);
	if (mRays.Active() && pDesc)
		mRays.Build(this, *pDesc);
	mOrig->BuildRaytracingAccelerationStructure(pDesc, NumPostbuildInfoDescs, pPostbuildInfoDescs);
}

static inline void set_root_signature(Dx12RootArguments *arguments, ID3D12RootSignature *signature);

static void merge_root_arguments(Dx12RootArguments *list, const Dx12RootArguments *bundle)
{
	UINT64 set = bundle->set;
	unsigned long i;

	// A bundle starts with the list's signature, which it has as none
	if (bundle->signature == list->signature && !bundle->switched)
		set |= bundle->inherited;
	else if (bundle->signature == list->signature) {
		list->set = 0;
		list->constants_set = 0;
	} else if (bundle->signature)
		set_root_signature(list, bundle->signature);
	list->constants_set |= bundle->constants_set;
	for (auto mask = bundle->constants_set; mask; mask &= mask - 1) {
		const auto word = std::countr_zero(mask);
		list->constants[word] = bundle->constants[word];
	}
	list->set |= set;
	while (_BitScanForward64(&i, set)) {
		set &= set - 1;
		list->values[i] = bundle->values[i];
	}
}

// What a bundle sets is set on the list that executes it, once it has
static void merge_bundle_state(Dx12CmdState *list, const Dx12CmdState *bundle)
{
	UINT slots = bundle->vertex_buffers_set;
	unsigned long slot;

	merge_root_arguments(&list->graphics, &bundle->graphics);
	merge_root_arguments(&list->compute, &bundle->compute);
	// Also the one it was created or reset with, which it executes with
	if ((bundle->sets & DX12_SET_PIPELINE) || bundle->pipeline)
		list->pipeline = bundle->pipeline;
	while (_BitScanForward(&slot, slots)) {
		slots &= slots - 1;
		list->vertex_buffers[slot] = bundle->vertex_buffers[slot];
	}
	if (bundle->sets & DX12_SET_INDEX_BUFFER)
		list->index_buffer = bundle->index_buffer;
	if (bundle->sets & DX12_SET_TOPOLOGY)
		list->topology = bundle->topology;
	if (bundle->sets & DX12_SET_BLEND_FACTOR)
		memcpy(list->blend_factor, bundle->blend_factor, sizeof(list->blend_factor));
	if (bundle->sets & DX12_SET_STENCIL_REF) {
		list->stencil_ref = bundle->stencil_ref;
		list->back_stencil_ref = bundle->back_stencil_ref;
	}
	list->vertex_buffers_set |= bundle->vertex_buffers_set;
	list->sets |= bundle->sets;
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::ExecuteBundle(ID3D12GraphicsCommandList *pCommandList)
{
	mDepthCopy.source = nullptr;
	ID3D12GraphicsCommandList *orig = Dx12Unwrap<Dx12GraphicsCommandList>(pCommandList);

	// What the bundle uses of the mods is used by this list's executions
	if (orig != pCommandList) {
		Dx12GraphicsCommandList *bundle = static_cast<Dx12GraphicsCommandList*>(pCommandList);

		mBundleDraws += bundle->mRecordedDraws;
		mRays.has_dxr |= bundle->mRays.has_dxr;
		if (!bundle->mPins.empty())
			Dx12ShimPinsInherited(this, bundle);
		bundle->mQueue = mQueue;
		merge_bundle_state(&mState, &bundle->mState);
		if (Dx12TrackGameWrites() && (bundle->mBundleWritesUnknown || !bundle->mBundleWrites.empty()))
			Dx12BundleExecuted(this, bundle);
	}
	mOrig->ExecuteBundle(orig);
	mRays.pipeline = nullptr;
	mRays.graphics_tables = mRays.graphics_view_tables = mRays.compute_tables = 0;
	if (mRays.TracksCommands())
		mRays.Unsupported(this, "bundle");
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetDescriptorHeaps(UINT NumDescriptorHeaps, ID3D12DescriptorHeap *const *ppDescriptorHeaps)
{
	auto *previous = mState.view_heap;
	auto *samplers = mState.sampler_heap;
	// D3D12 accepts one heap per shader visible type
	ID3D12DescriptorHeap *stack[4], **heaps = stack;
	std::vector<ID3D12DescriptorHeap*> large;
	UINT i;

	mState.view_heap = mState.sampler_heap = NULL;
	mState.heap_count = 0;

	if (!ppDescriptorHeaps) {
		mRays.graphics_tables = mRays.graphics_view_tables = mRays.compute_tables = 0;
		mOrig->SetDescriptorHeaps(NumDescriptorHeaps, ppDescriptorHeaps);
		return;
	}

	if (NumDescriptorHeaps > ARRAYSIZE(stack)) {
		large.resize(NumDescriptorHeaps);
		heaps = large.data();
	}

	for (i = 0; i < NumDescriptorHeaps; i++) {
		heaps[i] = Dx12Unwrap<Dx12DescriptorHeap>(ppDescriptorHeaps[i]);
		if (heaps[i] == ppDescriptorHeaps[i])
			continue;

		Dx12DescriptorHeap *proxy = static_cast<Dx12DescriptorHeap*>(ppDescriptorHeaps[i]);
		if (proxy->mType == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)
			mState.sampler_heap = proxy;
		else
			mState.view_heap = proxy;
	}

	if (NumDescriptorHeaps <= ARRAYSIZE(mState.heaps)) {
		mState.heap_count = NumDescriptorHeaps;
		for (i = 0; i < NumDescriptorHeaps; i++)
			mState.heaps[i] = heaps[i];
	}

	// A sampler-only switch leaves the application's vertex SRV handles
	// in the same view heap. Compute replay still requires both heaps.
	if (previous != mState.view_heap)
		mRays.graphics_view_tables = 0;
	if (previous != mState.view_heap || samplers != mState.sampler_heap)
		mRays.graphics_tables = mRays.compute_tables = 0;
	mOrig->SetDescriptorHeaps(NumDescriptorHeaps, heaps);
}

static Dx12DescriptorSlot target_descriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
	const auto *slot = Dx12SlotsFromCpuHandle(handle, 1);
	return slot ? *slot : Dx12DescriptorSlot{};
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::OMSetRenderTargets(UINT NumRenderTargetDescriptors, const D3D12_CPU_DESCRIPTOR_HANDLE *pRenderTargetDescriptors, BOOL RTsSingleHandleToDescriptorRange, const D3D12_CPU_DESCRIPTOR_HANDLE *pDepthStencilDescriptor)
{
	D3D12_CPU_DESCRIPTOR_HANDLE targets[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT], depth_stencil;

	mState.render_target_count = 0;
	mState.targets_aliased = false;
	if (pRenderTargetDescriptors && NumRenderTargetDescriptors && NumRenderTargetDescriptors <= ARRAYSIZE(targets)) {
		mState.render_target_count = NumRenderTargetDescriptors;
		if (RTsSingleHandleToDescriptorRange) {
			const auto *slots = Dx12SlotsFromCpuHandle(*pRenderTargetDescriptors, NumRenderTargetDescriptors);
			if (slots)
				std::copy_n(slots, NumRenderTargetDescriptors, mState.render_targets);
			else
				std::fill_n(mState.render_targets, NumRenderTargetDescriptors, Dx12DescriptorSlot{});
			targets[0] = Dx12OrigCpuHandle(*pRenderTargetDescriptors);
		} else {
			for (UINT i = 0; i < NumRenderTargetDescriptors; i++) {
				mState.render_targets[i] = target_descriptor(pRenderTargetDescriptors[i]);
				targets[i] = Dx12OrigCpuHandle(pRenderTargetDescriptors[i]);
			}
		}
		pRenderTargetDescriptors = targets;
	}
	mState.has_depth_stencil = !!pDepthStencilDescriptor;
	if (pDepthStencilDescriptor) {
		mState.depth_stencil = target_descriptor(*pDepthStencilDescriptor);
		depth_stencil = Dx12OrigCpuHandle(*pDepthStencilDescriptor);
		pDepthStencilDescriptor = &depth_stencil;
	}

	if (!mState.has_depth_stencil || mState.depth_stencil.resource != mDepthCopy.source)
		mDepthCopy.source = nullptr;
	mOrig->OMSetRenderTargets(NumRenderTargetDescriptors, pRenderTargetDescriptors, RTsSingleHandleToDescriptorRange, pDepthStencilDescriptor);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::BeginRenderPass(UINT NumRenderTargets, const D3D12_RENDER_PASS_RENDER_TARGET_DESC *pRenderTargets, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC *pDepthStencil, D3D12_RENDER_PASS_FLAGS Flags)
{
	D3D12_RENDER_PASS_RENDER_TARGET_DESC targets[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT];
	D3D12_RENDER_PASS_DEPTH_STENCIL_DESC depth_stencil;
	mDepthCopy.source = nullptr;
	UINT i;

	mState.render_target_count = 0;
	mState.has_depth_stencil = !!pDepthStencil;
	if (pDepthStencil)
		mState.depth_stencil = target_descriptor(pDepthStencil->cpuDescriptor);

	if (pRenderTargets && NumRenderTargets <= ARRAYSIZE(targets)) {
		mState.render_target_count = NumRenderTargets;
		for (i = 0; i < NumRenderTargets; i++) {
			mState.render_targets[i] = target_descriptor(pRenderTargets[i].cpuDescriptor);
			if (G->track_texture_subresources) {
				const auto &view = mState.render_targets[i];
				const auto &target = pRenderTargets[i];
				if (target.BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR ||
				    target.BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_DISCARD ||
				    target.EndingAccess.Type != D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE)
					RecordTextureOutput(view.resource, view.target.mip,
						target.BeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR &&
						target.EndingAccess.Type == D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE);
			}
			targets[i] = pRenderTargets[i];
			targets[i].cpuDescriptor = Dx12OrigCpuHandle(targets[i].cpuDescriptor);
		}
		pRenderTargets = targets;
	}

	if (pDepthStencil) {
		depth_stencil = *pDepthStencil;
		depth_stencil.cpuDescriptor = Dx12OrigCpuHandle(depth_stencil.cpuDescriptor);
		pDepthStencil = &depth_stencil;
	}

	++mCapturePass;
	mOrig->BeginRenderPass(NumRenderTargets, pRenderTargets, pDepthStencil, Flags);
	mInRenderPass = true;
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::EndRenderPass()
{
	mOrig->EndRenderPass();
	mState.render_target_count = 0;
	mState.has_depth_stencil = false;
	mInRenderPass = false;
}

// -----------------------------------------------------------------------------
// State the game sets, see CmdState.h

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetProgram(const D3D12_SET_PROGRAM_DESC *desc)
{
	mState.pipeline = nullptr;
	mState.sets |= DX12_SET_PIPELINE;
	mRays.pipeline = nullptr;
	mOrig->SetProgram(desc);
	if (mRays.TracksCommands())
		mRays.Unsupported(this, "set_program");
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetPipelineState(ID3D12PipelineState *pPipelineState)
{
	mState.pipeline = pPipelineState;
	mRays.pipeline = nullptr;
	mState.sets |= DX12_SET_PIPELINE;
	mOrig->SetPipelineState(pPipelineState);
}

// A raytracing state object replaces the pipeline for DispatchRays
void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetPipelineState1(ID3D12StateObject *pStateObject)
{
	mState.pipeline = NULL;
	mRays.pipeline = pStateObject;
	mState.sets |= DX12_SET_PIPELINE;
	mOrig->SetPipelineState1(pStateObject);
}

// Setting the signature that is already set keeps the arguments, any other
// one invalidates them all.
static inline void set_root_signature(Dx12RootArguments *arguments, ID3D12RootSignature *signature)
{
	if (arguments->signature == signature)
		return;
	arguments->inherited = arguments->signature ? 0 : arguments->set;
	arguments->switched |= !!arguments->signature;
	arguments->signature = signature;
	arguments->set = 0;
	arguments->constants_set = 0;
}

static inline void set_root_argument(Dx12RootArguments *arguments, UINT index, UINT64 value)
{
	if (index >= DX12_MAX_ROOT_ARGUMENTS)
		return;
	arguments->values[index] = value;
	arguments->set |= 1ull << index;
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetGraphicsRootSignature(ID3D12RootSignature *pRootSignature)
{
	set_root_signature(&mState.graphics, pRootSignature);
	mOrig->SetGraphicsRootSignature(pRootSignature);
}

static void set_root_constants(Dx12GraphicsCommandList *list, bool compute, UINT index, UINT offset, UINT count, const void *data)
{
	const auto *signature = Dx12ListRootSignature(list, compute);
	if (!signature || index >= signature->parameters.size())
		return;
	const auto &parameter = signature->parameters[index];
	const auto mask = parameter.constant_mask(offset, count);
	if (!mask)
		return;
	auto &arguments = compute ? list->mState.compute : list->mState.graphics;
	memcpy(arguments.constants + parameter.constant_offset + offset, data, count * sizeof(UINT));
	arguments.constants_set |= mask;
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetGraphicsRoot32BitConstant(UINT RootParameterIndex, UINT SrcData, UINT DestOffsetIn32BitValues)
{
	set_root_constants(this, false, RootParameterIndex, DestOffsetIn32BitValues, 1, &SrcData);
	mOrig->SetGraphicsRoot32BitConstant(RootParameterIndex, SrcData, DestOffsetIn32BitValues);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetGraphicsRoot32BitConstants(UINT RootParameterIndex, UINT Num32BitValuesToSet,
		const void *pSrcData, UINT DestOffsetIn32BitValues)
{
	set_root_constants(this, false, RootParameterIndex, DestOffsetIn32BitValues, Num32BitValuesToSet, pSrcData);
	mOrig->SetGraphicsRoot32BitConstants(RootParameterIndex, Num32BitValuesToSet, pSrcData, DestOffsetIn32BitValues);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetGraphicsRootDescriptorTable(UINT RootParameterIndex, D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor)
{
	set_root_argument(&mState.graphics, RootParameterIndex, BaseDescriptor.ptr);
	if (RootParameterIndex < DX12_MAX_ROOT_ARGUMENTS) {
		mRays.graphics_tables |= 1ull << RootParameterIndex;
		mRays.graphics_view_tables |= 1ull << RootParameterIndex;
	}
	mOrig->SetGraphicsRootDescriptorTable(RootParameterIndex, BaseDescriptor);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetGraphicsRootConstantBufferView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
	set_root_argument(&mState.graphics, RootParameterIndex, BufferLocation);
	mOrig->SetGraphicsRootConstantBufferView(RootParameterIndex, BufferLocation);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetGraphicsRootShaderResourceView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
	set_root_argument(&mState.graphics, RootParameterIndex, BufferLocation);
	mOrig->SetGraphicsRootShaderResourceView(RootParameterIndex, BufferLocation);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetGraphicsRootUnorderedAccessView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
	set_root_argument(&mState.graphics, RootParameterIndex, BufferLocation);
	mOrig->SetGraphicsRootUnorderedAccessView(RootParameterIndex, BufferLocation);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetComputeRootSignature(ID3D12RootSignature *pRootSignature)
{
	set_root_signature(&mState.compute, pRootSignature);
	mOrig->SetComputeRootSignature(pRootSignature);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetComputeRoot32BitConstant(UINT RootParameterIndex, UINT SrcData, UINT DestOffsetIn32BitValues)
{
	set_root_constants(this, true, RootParameterIndex, DestOffsetIn32BitValues, 1, &SrcData);
	mOrig->SetComputeRoot32BitConstant(RootParameterIndex, SrcData, DestOffsetIn32BitValues);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetComputeRoot32BitConstants(UINT RootParameterIndex, UINT Num32BitValuesToSet,
		const void *pSrcData, UINT DestOffsetIn32BitValues)
{
	set_root_constants(this, true, RootParameterIndex, DestOffsetIn32BitValues, Num32BitValuesToSet, pSrcData);
	mOrig->SetComputeRoot32BitConstants(RootParameterIndex, Num32BitValuesToSet, pSrcData, DestOffsetIn32BitValues);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetComputeRootDescriptorTable(UINT RootParameterIndex, D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor)
{
	set_root_argument(&mState.compute, RootParameterIndex, BaseDescriptor.ptr);
	if (RootParameterIndex < DX12_MAX_ROOT_ARGUMENTS)
		mRays.compute_tables |= 1ull << RootParameterIndex;
	mOrig->SetComputeRootDescriptorTable(RootParameterIndex, BaseDescriptor);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetComputeRootConstantBufferView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
	set_root_argument(&mState.compute, RootParameterIndex, BufferLocation);
	mOrig->SetComputeRootConstantBufferView(RootParameterIndex, BufferLocation);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetComputeRootShaderResourceView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
	set_root_argument(&mState.compute, RootParameterIndex, BufferLocation);
	mOrig->SetComputeRootShaderResourceView(RootParameterIndex, BufferLocation);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::SetComputeRootUnorderedAccessView(UINT RootParameterIndex, D3D12_GPU_VIRTUAL_ADDRESS BufferLocation)
{
	set_root_argument(&mState.compute, RootParameterIndex, BufferLocation);
	mOrig->SetComputeRootUnorderedAccessView(RootParameterIndex, BufferLocation);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::IASetVertexBuffers(UINT StartSlot, UINT NumViews, const D3D12_VERTEX_BUFFER_VIEW *pViews)
{
	UINT i;

	for (i = 0; i < NumViews && StartSlot + i < ARRAYSIZE(mState.vertex_buffers); i++) {
		if (pViews)
			mState.vertex_buffers[StartSlot + i] = pViews[i];
		else
			mState.vertex_buffers[StartSlot + i] = {};
		mState.vertex_buffers_set |= 1u << (StartSlot + i);
	}

	mOrig->IASetVertexBuffers(StartSlot, NumViews, pViews);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW *pView)
{
	if (pView)
		mState.index_buffer = *pView;
	else
		mState.index_buffer = {};
	mState.sets |= DX12_SET_INDEX_BUFFER;

	mOrig->IASetIndexBuffer(pView);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY PrimitiveTopology)
{
	mState.topology = PrimitiveTopology;
	mState.sets |= DX12_SET_TOPOLOGY;
	mOrig->IASetPrimitiveTopology(PrimitiveTopology);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::RSSetViewports(UINT NumViewports, const D3D12_VIEWPORT *pViewports)
{
	if (pViewports && NumViewports <= ARRAYSIZE(mState.viewports)) {
		mState.viewport_count = NumViewports;
		memcpy(mState.viewports, pViewports, NumViewports * sizeof(D3D12_VIEWPORT));
	}

	mOrig->RSSetViewports(NumViewports, pViewports);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::RSSetScissorRects(UINT NumRects, const D3D12_RECT *pRects)
{
	if (pRects && NumRects <= ARRAYSIZE(mState.scissors)) {
		mState.scissor_count = NumRects;
		memcpy(mState.scissors, pRects, NumRects * sizeof(D3D12_RECT));
	}

	mOrig->RSSetScissorRects(NumRects, pRects);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::OMSetBlendFactor(const FLOAT BlendFactor[ 4 ])
{
	UINT i;

	// No factor stands for all ones
	for (i = 0; i < 4; i++)
		mState.blend_factor[i] = BlendFactor ? BlendFactor[i] : 1.0f;
	mState.sets |= DX12_SET_BLEND_FACTOR;

	mOrig->OMSetBlendFactor(BlendFactor);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::OMSetStencilRef(UINT StencilRef)
{
	mState.stencil_ref = mState.back_stencil_ref = StencilRef;
	mState.sets |= DX12_SET_STENCIL_REF;
	mOrig->OMSetStencilRef(StencilRef);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::OMSetFrontAndBackStencilRef(UINT FrontStencilRef, UINT BackStencilRef)
{
	mState.stencil_ref = FrontStencilRef;
	mState.back_stencil_ref = BackStencilRef;
	mState.sets |= DX12_SET_STENCIL_REF;
	mOrig->OMSetFrontAndBackStencilRef(FrontStencilRef, BackStencilRef);
}

// -----------------------------------------------------------------------------
// Resource states and contents

void Dx12GraphicsCommandList::RecordTextureWrite(const TextureWrite &write)
{
	Dx12DHashWrite(mDHashRequests, write.resource, write.mip);
	mDHashWrites.push_back(write);
}

void Dx12GraphicsCommandList::RecordTextureOutput(ID3D12Resource *resource, UINT mip, bool cleared)
{
	if (!resource)
		return;
	TextureWrite write{resource, mip, {}};
	write.kind = cleared ? TextureWrite::Kind::Clear : TextureWrite::Kind::Discard;
	RecordTextureWrite(write);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::DiscardResource(ID3D12Resource *resource, const D3D12_DISCARD_REGION *region)
{
	mDepthCopy.Invalidate(resource);
	if (G->track_texture_subresources)
		RecordTextureOutput(resource, region && region->NumSubresources == 1 ? region->FirstSubresource :
			D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, false);
	mOrig->DiscardResource(resource, region);
	if (dx12_tracked_skins_live)
		Dx12GameBufferWritten(this, resource);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE handle,
	const FLOAT color[4], UINT count, const D3D12_RECT *rects)
{
	if (G->track_texture_subresources) {
		const auto view = target_descriptor(handle);
		RecordTextureOutput(view.resource, view.target.mip, !count);
	}
	mOrig->ClearRenderTargetView(Dx12OrigCpuHandle(handle), color, count, rects);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE gpu,
	D3D12_CPU_DESCRIPTOR_HANDLE cpu, ID3D12Resource *resource, const UINT values[4], UINT count, const D3D12_RECT *rects)
{
	if (G->track_texture_subresources)
		RecordUavClear(cpu, resource, count);
	mOrig->ClearUnorderedAccessViewUint(gpu, Dx12OrigCpuHandle(cpu), resource, values, count, rects);
	if (Dx12TrackGameWrites() || mRays.TracksCommands())
		Dx12GameBufferCleared(this, resource, target_descriptor(cpu));
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::ClearUnorderedAccessViewFloat(D3D12_GPU_DESCRIPTOR_HANDLE gpu,
	D3D12_CPU_DESCRIPTOR_HANDLE cpu, ID3D12Resource *resource, const FLOAT values[4], UINT count, const D3D12_RECT *rects)
{
	if (G->track_texture_subresources)
		RecordUavClear(cpu, resource, count);
	mOrig->ClearUnorderedAccessViewFloat(gpu, Dx12OrigCpuHandle(cpu), resource, values, count, rects);
	if (Dx12TrackGameWrites() || mRays.TracksCommands())
		Dx12GameBufferCleared(this, resource, target_descriptor(cpu));
}

void Dx12GraphicsCommandList::RecordUavClear(D3D12_CPU_DESCRIPTOR_HANDLE handle, ID3D12Resource *resource, UINT count)
{
	const auto view = target_descriptor(handle);
	if (view.resource == resource && (!view.dimension || view.dimension == D3D12_UAV_DIMENSION_TEXTURE2D))
		RecordTextureOutput(resource, view.target.mip, !count && !view.target.plane);
}

const Dx12GraphicsCommandList::TextureStates &Dx12GraphicsCommandList::TextureTransitions(ID3D12Resource *resource, UINT planes, bool placed)
{
	constexpr UINT bits = std::countr_zero((UINT)ARRAYSIZE(mTextureStates));
	auto &memo = mTextureStates[((UINT64)(uintptr_t)resource * 0x9e3779b97f4a7c15ull) >> (64 - bits)];
	if (memo.epoch != mMemoEpoch || memo.resource != resource || (placed && memo.scanned <= mAfterAliasing))
		memo = {resource, placed ? mAfterAliasing : 0, mMemoEpoch};
	if (memo.scanned == mTransitions.size())
		return memo;

	UINT pending = (1u << planes) - 1;
	for (size_t i = mTransitions.size(); pending && i > memo.scanned; ) {
		const auto &transition = mTransitions[--i];
		if (transition.resource != resource)
			continue;
		for (UINT plane = 0; plane < planes; plane++) {
			const UINT bit = 1u << plane;
			if ((pending & bit) && (transition.subresource == plane || transition.subresource == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)) {
				memo.states[plane] = transition.state;
				memo.recorded |= bit;
				pending &= ~bit;
			}
		}
	}
	memo.scanned = mTransitions.size();
	return memo;
}

void Dx12GraphicsCommandList::DHashAliasingBarrier(const D3D12_RESOURCE_ALIASING_BARRIER *alias)
{
	Dx12DHashBarrier barrier;
	barrier.enhanced = !alias;
	Dx12ResourceInfo before, after;
	const bool have_before = alias && Dx12GetResourceInfo(alias->pResourceBefore, &before);
	const bool have_after = alias && Dx12GetResourceInfo(alias->pResourceAfter, &after);
	if (have_before && have_after && before.placement == after.placement)
		barrier.heap = before.placement;

	// A global barrier covers all requests from earlier lists, but not later draws on this list.
	if (mDHashBarriers.empty() || mDHashBarriers.back().heap)
		mDHashBarriers.push_back(barrier);
	std::erase_if(mDHashRequests, [&](const auto &request) { return request.cancelBarrier(barrier); });

	// Independently mapped reserved resources can share heap pages without CopyTileMappings.
	if (have_before && before.reserved)
		RecordTextureOutput(alias->pResourceBefore, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, false);
	if (have_after && after.reserved)
		RecordTextureOutput(alias->pResourceAfter, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, false);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::ResourceBarrier(UINT NumBarriers, const D3D12_RESOURCE_BARRIER *pBarriers)
{
	UINT i;

	for (i = 0; pBarriers && i < NumBarriers; i++) {
		const auto &barrier = pBarriers[i];
		if (mRays.TracksCommands())
			mRays.Barrier(this, barrier);
		if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
			mDepthCopy.source = nullptr;
			if (mRays.Active())
				mRays.TrackGeometry({});
			mAfterAliasing = mTransitions.size();
			mState.targets_aliased = true;
			if (G->track_texture_subresources)
				DHashAliasingBarrier(&barrier.Aliasing);
		}
		if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
			const auto &change = barrier.Transition;
			mDepthCopy.Invalidate(change.pResource);
			if (G->track_texture_subresources && !(barrier.Flags & D3D12_RESOURCE_BARRIER_FLAG_END_ONLY) &&
			    (change.StateAfter & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
				D3D12_RESOURCE_STATE_RESOLVE_DEST)))
				RecordTextureOutput(change.pResource, change.Subresource, false);
			LONG state = (barrier.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)
				? DX12_STATE_UNKNOWN : (LONG)barrier.Transition.StateAfter;
			mTransitions.push_back({barrier.Transition.pResource, barrier.Transition.Subresource, state});
		}
	}

	mOrig->ResourceBarrier(NumBarriers, pBarriers);
	if (dx12_sample_rays && mRays.Active() && pBarriers) {
		for (const auto &barrier : std::span(pBarriers, NumBarriers))
			if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && !barrier.Flags &&
					(barrier.Transition.StateAfter & D3D12_RESOURCE_STATE_COPY_SOURCE))
				mRays.IndexRead(this, barrier.Transition.pResource);
	}
}

// Enhanced barriers work with layouts, which are not followed
void STDMETHODCALLTYPE Dx12GraphicsCommandList::Barrier(UINT32 NumBarrierGroups, const D3D12_BARRIER_GROUP *pBarrierGroups)
{
	mDepthCopy.source = nullptr;
	if (mRays.TracksCommands())
		mRays.Unsupported(this, "enhanced_barriers");
	UINT32 i, j;

	for (i = 0; pBarrierGroups && i < NumBarrierGroups; i++) {
		const D3D12_BARRIER_GROUP *group = &pBarrierGroups[i];
		if (group->NumBarriers && G->track_texture_subresources)
			DHashAliasingBarrier(nullptr);

		for (j = 0; j < group->NumBarriers; j++) {
			if (group->Type == D3D12_BARRIER_TYPE_TEXTURE) {
				mTransitions.push_back({ group->pTextureBarriers[j].pResource,
					D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, DX12_STATE_UNKNOWN });
			} else if (group->Type == D3D12_BARRIER_TYPE_BUFFER) {
				mTransitions.push_back({ group->pBufferBarriers[j].pResource,
					D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, DX12_STATE_UNKNOWN });
			}
		}
	}

	mOrig->Barrier(NumBarrierGroups, pBarrierGroups);
}

// The copies below are where the contents of textures and buffers come from,
// so this is where they are hashed: see TextureHash.h and BufferHash.h.
void STDMETHODCALLTYPE Dx12GraphicsCommandList::CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION *pDst, UINT DstX, UINT DstY, UINT DstZ, const D3D12_TEXTURE_COPY_LOCATION *pSrc, const D3D12_BOX *pSrcBox)
{
	if (pDst)
		mDepthCopy.Invalidate(pDst->pResource);
	if (G->track_texture_subresources && pDst && pSrc && pDst->pResource && pSrc->pResource &&
	    pDst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
		auto desc = pDst->pResource->GetDesc();
		UINT mip = pDst->SubresourceIndex;
		if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && mip < UINT(desc.MipLevels) * desc.DepthOrArraySize) {
			UINT64 width;
			UINT height;
			if (pSrcBox) {
				width = pSrcBox->right - pSrcBox->left;
				height = pSrcBox->bottom - pSrcBox->top;
			} else if (pSrc->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
				width = pSrc->PlacedFootprint.Footprint.Width;
				height = pSrc->PlacedFootprint.Footprint.Height;
			} else {
				auto src = pSrc->pResource->GetDesc();
				UINT level = pSrc->SubresourceIndex % (std::max)(1u, UINT(src.MipLevels));
				width = (std::max)(1ull, src.Width >> level);
				height = (std::max)(1u, src.Height >> level);
			}
			UINT x = pSrcBox ? pSrcBox->left : 0, y = pSrcBox ? pSrcBox->top : 0;
			bool from_texture = pSrc->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			RecordTextureWrite({pDst->pResource, mip, {DstX, DstY, DstX + UINT(width), DstY + height},
				from_texture ? pSrc->pResource : nullptr, from_texture ? pSrc->SubresourceIndex : 0,
				{x, y, x + UINT(width), y + height}});
		}
	}
	if (mCopyList && pDst && pSrc) {
		for (auto *loc : {pSrc, pDst})
			if (loc->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX)
				mTransitions.push_back({loc->pResource, loc->SubresourceIndex, DX12_STATE_COPY_ACCESS});
	}
	Dx12CopyTextureRegion(&mTextureUploads, pDst, DstX, DstY, DstZ, pSrc, pSrcBox);
	if (mRays.TracksCommands() && pDst && pSrc)
		mRays.Copy(this, pDst->pResource, pSrc->pResource);
	mOrig->CopyTextureRegion(pDst, DstX, DstY, DstZ, pSrc, pSrcBox);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::CopyResource(ID3D12Resource *pDstResource, ID3D12Resource *pSrcResource)
{
	mDepthCopy.Invalidate(pDstResource);
	Dx12CopyBuffer(&mBufferWrites, pDstResource, pSrcResource, dx12_sample_rays && mRays.Active() && dx12_track_ray_meshes && !mRays.predicated);
	if (G->track_texture_subresources && pDstResource->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D)
		RecordTextureWrite({pDstResource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, {}, pSrcResource});
	if (mCopyList) {
		for (auto *resource : {pSrcResource, pDstResource})
			mTransitions.push_back({resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, DX12_STATE_COPY_ACCESS});
	}
	Dx12CopyResource(pDstResource, pSrcResource);
	if (mRays.TracksCommands())
		mRays.Copy(this, pDstResource, pSrcResource);
	mOrig->CopyResource(pDstResource, pSrcResource);
	if (Dx12TrackGameWrites())
		Dx12GameBufferWritten(this, pDstResource);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::CopyBufferRegion(ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT64 NumBytes)
{
	Dx12CopyBufferRegion(&mBufferWrites, pDstBuffer, DstOffset, pSrcBuffer, SrcOffset, NumBytes, dx12_sample_rays && mRays.Active() && dx12_track_ray_meshes && !mRays.predicated);
	if (mRays.TracksCommands())
		mRays.Copy(this, pDstBuffer, pSrcBuffer, DstOffset, SrcOffset, NumBytes);
	mOrig->CopyBufferRegion(pDstBuffer, DstOffset, pSrcBuffer, SrcOffset, NumBytes);
	if (Dx12TrackGameWrites() && NumBytes)
		Dx12GameBufferWritten(this, pDstBuffer, DstOffset, NumBytes);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE handle,
	D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil, UINT count, const D3D12_RECT *rects)
{
	mDepthCopy.source = nullptr;
	mOrig->ClearDepthStencilView(Dx12OrigCpuHandle(handle), flags, depth, stencil, count, rects);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::CopyTiles(ID3D12Resource *resource, const D3D12_TILED_RESOURCE_COORDINATE *start,
	const D3D12_TILE_REGION_SIZE *size, ID3D12Resource *buffer, UINT64 offset, D3D12_TILE_COPY_FLAGS flags)
{
	mDepthCopy.Invalidate(resource);
	if (G->track_texture_subresources && !(flags & D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER)) {
		for (UINT mask = Dx12DHashTileMips(mDevice->mOrig, resource, *start, *size); mask; mask &= mask - 1)
			RecordTextureOutput(resource, std::countr_zero(mask), false);
	}
	mOrig->CopyTiles(resource, start, size, buffer, offset, flags);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::ResolveSubresource(ID3D12Resource *dst, UINT dstIndex,
	ID3D12Resource *src, UINT srcIndex, DXGI_FORMAT format)
{
	mDepthCopy.Invalidate(dst);
	mOrig->ResolveSubresource(dst, dstIndex, src, srcIndex, format);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::ResolveSubresourceRegion(ID3D12Resource *dst, UINT dstIndex, UINT x, UINT y,
	ID3D12Resource *src, UINT srcIndex, D3D12_RECT *rect, DXGI_FORMAT format, D3D12_RESOLVE_MODE mode)
{
	mDepthCopy.Invalidate(dst);
	mOrig->ResolveSubresourceRegion(dst, dstIndex, x, y, src, srcIndex, rect, format, mode);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::InitializeMetaCommand(ID3D12MetaCommand *command, const void *data, SIZE_T size)
{
	mDepthCopy.source = nullptr;
	mOrig->InitializeMetaCommand(command, data, size);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::ExecuteMetaCommand(ID3D12MetaCommand *command, const void *data, SIZE_T size)
{
	mDepthCopy.source = nullptr;
	mOrig->ExecuteMetaCommand(command, data, size);
}

void STDMETHODCALLTYPE Dx12GraphicsCommandList::DispatchGraph(const D3D12_DISPATCH_GRAPH_DESC *desc)
{
	mDepthCopy.source = nullptr;
	mOrig->DispatchGraph(desc);
}

#include "generated/Dx12GraphicsCommandList.fwd.inl"
