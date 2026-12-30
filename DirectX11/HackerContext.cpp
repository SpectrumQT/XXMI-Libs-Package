// Wrapper for the ID3D11DeviceContext1.
//
// Object				OS				D3D11 version	Feature level
// ID3D11DeviceContext	Win7			11.0			11.0
// ID3D11DeviceContext1	Platform update	11.1			11.1
// ID3D11DeviceContext2	Win8.1			11.2
// ID3D11DeviceContext3					11.3

// This gives us access to every D3D11 call for a Context, and override the pieces needed.
// Hierarchy:
//  HackerContext <- ID3D11DeviceContext1 <- ID3D11DeviceContext <- ID3D11DeviceChild <- IUnknown

#include "ShaderRecords.h"
#include "Hunting.h"
#include "ShaderStats.h"

#include "log.h"
#include "Globals.h"

#include "HackerDevice.h"
#include "D3D11Wrapper.h"
//#include "ResourceHash.h"
//#include "Override.h"
#include "ShaderRegex.h"
#include "FrameAnalysis.h"
#include "profiling.h"
#include "GpuWatch.h"
#include "BindingProxy.h"
#include "desktop/Channel.h"
#include "desktop/Commands.h"
#include "lod/Program.h"

#include <algorithm>
#include <immintrin.h>
#include <wrl/implements.h>
#include <d3d11_4.h>

// -----------------------------------------------------------------------------------------------

HackerContext* HackerContextFactory(ID3D11Device1 *pDevice1, ID3D11DeviceContext1 *pContext1)
{
	// We can either create a straight HackerContext, or a souped up
	// FrameAnalysisContext that provides more functionality, at the cost
	// of a slight performance penalty that may marginally (1fps) reduces
	// the framerate in CPU bound games. We can't change this decision
	// later, so we need to decide here and now which it will be, and a
	// game restart will be required to change this.
	//
	// FrameAnalysisContext provides two similar, but separate features -
	// it provides the frame analysis log activated with the F8 key, and
	// can log all calls on the context to the debug log. Therefore, if
	// debug logging is enabled we clearly need the FrameAnalysisContext.
	//
	// Without the debug log we use hunting to decide whether to use the
	// FrameAnalysisContext or not - generally speaking we aim to allow
	// most of the d3dx.ini options to be changed live (where possible) if
	// hunting is enabled (=1 or 2), and that includes enabling and
	// disabling frame analysis on the fly, so if we keyed this off
	// analyse_frame instead of hunting we would be preventing that for no
	// good reason.
	//
	// It's also worth remembering that the frame_analysis key binding only
	// works when hunting=1 (partially as a safety measure, partially
	// because frame analysis resource dumping still has some dependencies
	// on stat collection), so G->hunting is already a pre-requisite for
	// frame analysis:
	if (G->hunting || gLogDebug) {
		LogInfo("  Creating FrameAnalysisContext\n");
		return new FrameAnalysisContext(pDevice1, pContext1);
	}

	LogInfo("  Creating HackerContext - frame analysis log will not be available\n");
	return new HackerContext(pDevice1, pContext1);
}

void HackerContext::FrameAnalysisLog(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vLogDebug(fmt, ap);
	va_end(ap);
}

HackerContext::HackerContext(ID3D11Device1 *pDevice1, ID3D11DeviceContext1 *pContext1)
{
	mOrigDevice1 = pDevice1;
	mOrigContext1 = pContext1;
	mRealOrigContext1 = pContext1;
	mImmediateContext = pContext1 && pContext1->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
	mHackerDevice = NULL;
	if (pDevice1 && pDevice1->GetFeatureLevel() < D3D_FEATURE_LEVEL_10_1)
		mVertexInputSlots = 16;

	ResetTrackedPipelineState();
	mDeferredShaderGeneration = G->deferred_shader_generation;
	memset(mShaderOverrideCache, 0, sizeof(mShaderOverrideCache));
	memset(mShaderHandleCache, 0, sizeof(mShaderHandleCache));
	memset(mDivertSpares, 0, sizeof(mDivertSpares));
	mCheckTextureOverrideResultCount = 0;
	mCheckTextureOverrideResultHint = 0;
	mCheckTextureOverrideResultsDraw = NULL;
	memset(mShaderResourceViewCache, 0, sizeof(mShaderResourceViewCache));
	mShaderResourceViewCacheCount = 0;
	mShaderResourceViewCacheFrame = 0;
}

HackerContext::~HackerContext()
{
	mReadbackBuffers.for_each([](UINT, ID3D11Buffer* buffer)
	{
		if (buffer)
			buffer->Release();
	});

	for (ShaderResourceViewCacheEntry &entry : mShaderResourceViewCache) {
		if (entry.view)
			entry.view->Release();
	}

	for (void *spare : mDivertSpares)
		free(spare);

	FreeBindingProxy(mBindingProxy);
}

void HackerContext::ForgetGameBindings(ResourceCopyTargetType type, wchar_t shader_type, unsigned first, unsigned count)
{
	uint32_t *known;
	switch (type) {
		case ResourceCopyTargetType::VERTEX_BUFFER:
			known = &mGameVertexBuffersKnown;
			break;
		case ResourceCopyTargetType::SHADER_RESOURCE: {
			unsigned stage;
			switch (shader_type) {
				case L'v': stage = 0; break;
				case L'h': stage = 1; break;
				case L'd': stage = 2; break;
				case L'g': stage = 3; break;
				case L'p': stage = 4; break;
				case L'c': stage = 5; break;
				default:
					ForgetGameBindings();
					return;
			}
			known = &mGameSrvsKnown[stage];
			break;
		}
		default:
			return;
	}
	for (unsigned i = first; i < GAME_BINDING_SLOTS && i - first < count; i++)
		*known &= ~(1u << i);
}

void HackerContext::ResetTrackedPipelineState()
{
	ForgetDrawOutputViews();
	ForgetGameBindings();
	memset(mCurrentVertexBuffers, 0, sizeof(mCurrentVertexBuffers));
	mCurrentIndexBuffer = 0;
	memset(mCurrentVertexBuffersBindings, 0, sizeof(mCurrentVertexBuffersBindings));
	memset(&mCurrentIndexBufferBinding, 0, sizeof(mCurrentIndexBufferBinding));
	mCurrentVertexShader = 0;
	mCurrentVertexShaderHandle.Reset();
	mCurrentPixelShader = 0;
	mCurrentPixelShaderHandle.Reset();
	mCurrentComputeShader = 0;
	mCurrentComputeShaderHandle.Reset();
	mCurrentGeometryShader = 0;
	mCurrentGeometryShaderHandle.Reset();
	mCurrentDomainShader = 0;
	mCurrentDomainShaderHandle.Reset();
	mCurrentHullShader = 0;
	mCurrentHullShaderHandle.Reset();
	mVertexShaderDeferredPending = false;
	mHullShaderDeferredPending = false;
	mDomainShaderDeferredPending = false;
	mGeometryShaderDeferredPending = false;
	mPixelShaderDeferredPending = false;
	mComputeShaderDeferredPending = false;
	mCurrentRenderTargets.clear();
	mCurrentDepthTarget = nullptr;
	mCurrentPSUAVStartSlot = 0;
	mCurrentPSNumUAVs = 0;
	mCurrentInputLayout.Reset();
	lod_target = nullptr;
	mOriginalInputLayout.Reset();
	mOverrideInputLayout.Reset();
	mInputLayoutOverridden = false;
	memset(mCommandListSrvSlots, 0, sizeof(mCommandListSrvSlots));
	ForgetCheckTextureOverrideResults();
}

void* HackerContext::AllocDiverted(size_t size)
{
	if (size <= DIVERT_REUSE_MAX && !(size % 16) && mDivertSpares[size / 16]) {
		void *data = mDivertSpares[size / 16];
		mDivertSpares[size / 16] = NULL;
		return data;
	}
	return malloc(size);
}

void HackerContext::FreeDiverted(void *data, size_t size)
{
	if (data && size <= DIVERT_REUSE_MAX && !(size % 16) && !mDivertSpares[size / 16])
		mDivertSpares[size / 16] = data;
	else
		free(data);
}

// Save the corresponding HackerDevice, as we need to use it periodically to get
// access to the StereoParams.

void HackerContext::SetHackerDevice(HackerDevice *pDevice)
{
	mHackerDevice = pDevice;
}

HackerDevice* HackerContext::GetHackerDevice()
{
	return mHackerDevice;
}

ID3D11DeviceContext1* HackerContext::GetPossiblyHookedOrigContext1(void)
{
	return mRealOrigContext1;
}

ID3D11DeviceContext1* HackerContext::GetPassThroughOrigContext1(void)
{
	return mOrigContext1;
}

// -----------------------------------------------------------------------------


// Records the hash of this shader resource view for later lookup. Returns the
// handle to the resource, but be aware that it no longer has a reference and
// should only be used for map lookups.
ID3D11Resource* HackerContext::RecordResourceViewStats(ID3D11View *view, std::set<uint32_t> *resource_info)
{
	ID3D11Resource *resource = NULL;
	uint32_t orig_hash = 0;

	if (!view)
		return NULL;

	view->GetResource(&resource);
	if (!resource)
		return NULL;

	EnterCriticalSectionPretty(&G->mCriticalSection);

		// We are using the original resource hash for stat collection - things
		// get tricky otherwise
		orig_hash = GetOrigResourceHash(resource);

		resource->Release();

		if (orig_hash)
			resource_info->insert(orig_hash);

	LeaveCriticalSection(&G->mCriticalSection);

	return resource;
}

static ResourceSnapshot SnapshotResource(ID3D11Resource *handle)
{
	uint32_t hash = 0, orig_hash = 0;

	ResourceHandleInfo *info = GetResourceHandleInfo(handle);
	if (info) {
		hash = info->hash;
		orig_hash = info->orig_hash;
	}

	return ResourceSnapshot(handle, hash, orig_hash);
}

void HackerContext::_RecordShaderResourceUsage(ShaderInfoData *shader_info, ID3D11ShaderResourceView *views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT])
{
	ID3D11Resource *resource;
	int i;

	for (i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; i++) {
		if (views[i]) {
			resource = RecordResourceViewStats(views[i], &G->mShaderResourceInfo);
			if (resource)
				shader_info->ResourceRegisters[i].insert(SnapshotResource(resource));
			views[i]->Release();
		}
	}
}

void HackerContext::RecordPeerShaders(std::set<UINT64> *PeerShaders, UINT64 this_shader_hash)
{
	if (mCurrentVertexShader && mCurrentVertexShader != this_shader_hash)
		PeerShaders->insert(mCurrentVertexShader);

	if (mCurrentHullShader && mCurrentHullShader != this_shader_hash)
		PeerShaders->insert(mCurrentHullShader);

	if (mCurrentDomainShader && mCurrentDomainShader != this_shader_hash)
		PeerShaders->insert(mCurrentDomainShader);

	if (mCurrentGeometryShader && mCurrentGeometryShader != this_shader_hash)
		PeerShaders->insert(mCurrentGeometryShader);

	if (mCurrentPixelShader && mCurrentPixelShader != this_shader_hash)
		PeerShaders->insert(mCurrentPixelShader);
}


template <void (__stdcall ID3D11DeviceContext::*GetShaderResources)(THIS_
		UINT StartSlot,
		UINT NumViews,
		ID3D11ShaderResourceView **ppShaderResourceViews)>
void HackerContext::RecordShaderResourceUsage(std::map<UINT64, ShaderInfoData> &ShaderInfo, UINT64 currentShader)
{
	ID3D11ShaderResourceView *views[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
	ShaderInfoData *info;

	(mOrigContext1->*GetShaderResources)(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, views);

	EnterCriticalSectionPretty(&G->mCriticalSection);

		info = &ShaderInfo[currentShader];
		_RecordShaderResourceUsage(info, views);
		RecordPeerShaders(&info->PeerShaders, currentShader);

	LeaveCriticalSection(&G->mCriticalSection);
}

void HackerContext::RecordGraphicsShaderStats()
{
	ID3D11UnorderedAccessView *uavs[D3D11_1_UAV_SLOT_COUNT]; // DX11: 8, DX11.1: 64
	UINT selectedRenderTargetPos;
	ShaderInfoData *info;
	ID3D11Resource *resource;
	UINT i;
	Profiling::State profiling_state;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	if (mCurrentVertexShader) {
		RecordShaderResourceUsage<&ID3D11DeviceContext::VSGetShaderResources>
			(G->mVertexShaderInfo, mCurrentVertexShader);
	}

	if (mCurrentHullShader) {
		RecordShaderResourceUsage<&ID3D11DeviceContext::HSGetShaderResources>
			(G->mHullShaderInfo, mCurrentHullShader);
	}

	if (mCurrentDomainShader) {
		RecordShaderResourceUsage<&ID3D11DeviceContext::DSGetShaderResources>
			(G->mDomainShaderInfo, mCurrentDomainShader);
	}

	if (mCurrentGeometryShader) {
		RecordShaderResourceUsage<&ID3D11DeviceContext::GSGetShaderResources>
			(G->mGeometryShaderInfo, mCurrentGeometryShader);
	}

	if (mCurrentPixelShader) {
		// This API is poorly designed, because we have to know the
		// current UAV start slot.
		OMGetRenderTargetsAndUnorderedAccessViews(0, NULL, NULL, mCurrentPSUAVStartSlot, mCurrentPSNumUAVs, uavs);

		RecordShaderResourceUsage<&ID3D11DeviceContext::PSGetShaderResources>
			(G->mPixelShaderInfo, mCurrentPixelShader);

		EnterCriticalSectionPretty(&G->mCriticalSection);
			info = &G->mPixelShaderInfo[mCurrentPixelShader];

			for (selectedRenderTargetPos = 0; selectedRenderTargetPos < mCurrentRenderTargets.size(); ++selectedRenderTargetPos) {
				if (selectedRenderTargetPos >= info->RenderTargets.size())
					info->RenderTargets.push_back(std::set<ResourceSnapshot>());

				info->RenderTargets[selectedRenderTargetPos].insert(SnapshotResource(mCurrentRenderTargets[selectedRenderTargetPos]));
			}

			if (mCurrentDepthTarget)
				info->DepthTargets.insert(SnapshotResource(mCurrentDepthTarget));

			if (mCurrentPSNumUAVs) {
				for (i = 0; i < mCurrentPSNumUAVs; i++) {
					if (uavs[i]) {
						resource = RecordResourceViewStats(uavs[i], &G->mUnorderedAccessInfo);
						if (resource)
							info->UAVs[i + mCurrentPSUAVStartSlot].insert(SnapshotResource(resource));

						uavs[i]->Release();
					}
				}
			}
		LeaveCriticalSection(&G->mCriticalSection);
	}

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::stat_overhead);
}

void HackerContext::RecordComputeShaderStats()
{
	ID3D11ShaderResourceView *srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT];
	ID3D11UnorderedAccessView *uavs[D3D11_1_UAV_SLOT_COUNT]; // DX11: 8, DX11.1: 64
	ShaderInfoData *info;
	D3D_FEATURE_LEVEL level = mOrigDevice1->GetFeatureLevel();
	UINT num_uavs = (level >= D3D_FEATURE_LEVEL_11_1 ? D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT);
	ID3D11Resource *resource;
	UINT i;
	Profiling::State profiling_state;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	mOrigContext1->CSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, srvs);
	mOrigContext1->CSGetUnorderedAccessViews(0, num_uavs, uavs);

	EnterCriticalSectionPretty(&G->mCriticalSection);

		info = &G->mComputeShaderInfo[mCurrentComputeShader];
		_RecordShaderResourceUsage(info, srvs);

		for (i = 0; i < num_uavs; i++) {
			if (uavs[i]) {
				resource = RecordResourceViewStats(uavs[i], &G->mUnorderedAccessInfo);
				if (resource)
					info->UAVs[i].insert(SnapshotResource(resource));

				uavs[i]->Release();
			}
		}

		if (Profiling::mode == Profiling::Mode::SUMMARY)
			Profiling::end(&profiling_state, &Profiling::stat_overhead);

	LeaveCriticalSection(&G->mCriticalSection);
}

void HackerContext::RecordRenderTargetInfo(ID3D11RenderTargetView *target, UINT view_num)
{
	D3D11_RENDER_TARGET_VIEW_DESC desc;
	ID3D11Resource *resource = NULL;
	uint32_t orig_hash = 0;

	target->GetDesc(&desc);

	LogDebug("  View #%d, Format = %d, Is2D = %d\n",
		view_num, desc.Format, D3D11_RTV_DIMENSION_TEXTURE2D == desc.ViewDimension);

	target->GetResource(&resource);
	if (!resource)
		return;

	EnterCriticalSectionPretty(&G->mCriticalSection);

		// We are using the original resource hash for stat collection - things
		// get tricky otherwise
		orig_hash = GetOrigResourceHash((ID3D11Texture2D *)resource);

		resource->Release();

		if (!resource)
			goto out_unlock;

		mCurrentRenderTargets.push_back(resource);
		G->mVisitedRenderTargets.insert(resource);
		G->mRenderTargetInfo.insert(orig_hash);

out_unlock:
	LeaveCriticalSection(&G->mCriticalSection);
}

void HackerContext::RecordDepthStencil(ID3D11DepthStencilView *target)
{
	D3D11_DEPTH_STENCIL_VIEW_DESC desc;
	ID3D11Resource *resource = NULL;
	uint32_t orig_hash = 0;

	if (!target)
		return;

	target->GetResource(&resource);
	if (!resource)
		return;

	target->GetDesc(&desc);

	EnterCriticalSectionPretty(&G->mCriticalSection);

		// We are using the original resource hash for stat collection - things
		// get tricky otherwise
		orig_hash = GetOrigResourceHash(resource);

		resource->Release();

		mCurrentDepthTarget = resource;
		G->mDepthTargetInfo.insert(orig_hash);

	LeaveCriticalSection(&G->mCriticalSection);
}

ID3D11VertexShader* HackerContext::SwitchVSShader(ID3D11VertexShader *shader)
{

	ID3D11VertexShader *pVertexShader;
	ID3D11ClassInstance *pClassInstances;
	UINT NumClassInstances = 0, i;

	// We can possibly save the need to get the current shader by saving the ClassInstances
	mOrigContext1->VSGetShader(&pVertexShader, &pClassInstances, &NumClassInstances);
	mOrigContext1->VSSetShader(shader, &pClassInstances, NumClassInstances);

	for (i = 0; i < NumClassInstances; i++)
		pClassInstances[i].Release();

	return pVertexShader;
}

ID3D11PixelShader* HackerContext::SwitchPSShader(ID3D11PixelShader *shader)
{

	ID3D11PixelShader *pPixelShader;
	ID3D11ClassInstance *pClassInstances;
	UINT NumClassInstances = 0, i;

	// We can possibly save the need to get the current shader by saving the ClassInstances
	mOrigContext1->PSGetShader(&pPixelShader, &pClassInstances, &NumClassInstances);
	mOrigContext1->PSSetShader(shader, &pClassInstances, NumClassInstances);

	for (i = 0; i < NumClassInstances; i++)
		pClassInstances[i].Release();

	return pPixelShader;
}

#define ENABLE_LEGACY_FILTERS 1
void HackerContext::ProcessShaderOverride(ShaderOverride *shaderOverride, bool isPixelShader, DrawContext *data)
{
	bool use_orig = false;

	LogDebug("  override found for shader\n");
	if (desktop_channel_enabled && !shaderOverride->desktop_ini_ids.empty()) {
		for (uint32_t ini_id : shaderOverride->desktop_ini_ids)
			DesktopChannelRecordIniHit(ini_id);
		if (shaderOverride->desktop_ini_ids.size() >= 2 && !shaderOverride->allow_duplicate_hashes) {
			DesktopChannelRecordConflict(DesktopProtocol::OVERRIDE_SHADER, shaderOverride->desktop_hash,
				shaderOverride->desktop_ini_ids.data(), shaderOverride->desktop_ini_ids.size());
		}
	}

	// We really want to start deprecating all the old filters and switch
	// to using the command list for much greater flexibility. This if()
	// will be optimised out by the compiler, but is here to remind anyone
	// looking at this that we don't want to extend this code further.
	if (ENABLE_LEGACY_FILTERS) {
		// Deprecated: The texture filtering support in the command
		// list can match oD for the depth buffer, which will return
		// negative zero -0.0 if no depth buffer is assigned.
		if (shaderOverride->depth_filter != DepthBufferFilter::NONE) {
			ID3D11DepthStencilView *pDepthStencilView = NULL;

			mOrigContext1->OMGetRenderTargets(0, NULL, &pDepthStencilView);

			// Remember - we are NOT switching to the original shader when the condition is true
			if (shaderOverride->depth_filter == DepthBufferFilter::DEPTH_ACTIVE && !pDepthStencilView) {
				use_orig = true;
			}
			else if (shaderOverride->depth_filter == DepthBufferFilter::DEPTH_INACTIVE && pDepthStencilView) {
				use_orig = true;
			}

			if (pDepthStencilView)
				pDepthStencilView->Release();

			// TODO: Add alternate filter type where the depth
			// buffer state is passed as an input to the shader
		}
	}

	RunCommandListInScope(mHackerDevice, this, &shaderOverride->command_list, &data->call_info, false);

	if (ENABLE_LEGACY_FILTERS) {
		// Deprecated since the logic can be moved into the shaders with far more flexibility
		if (use_orig) {
			ID3D11DeviceChild *orig = NULL;

			EnterCriticalSectionPretty(&G->mCriticalSection);
			ShaderReplacementMap::iterator i = lookup_original_shader(isPixelShader ?
				(ID3D11DeviceChild*)mCurrentPixelShaderHandle.Get() : (ID3D11DeviceChild*)mCurrentVertexShaderHandle.Get());
			if (i != G->mOriginalShaders.end())
				orig = i->second;
			LeaveCriticalSection(&G->mCriticalSection);

			if (orig && isPixelShader)
				data->oldPixelShader = SwitchPSShader((ID3D11PixelShader*)orig);
			else if (orig)
				data->oldVertexShader = SwitchVSShader((ID3D11VertexShader*)orig);
		}
	}
}

// This function will run the ShaderRegex engine to automatically patch shaders
// on the fly and/or insert command lists on the fly. This may seem like a
// slightly unusual place to run this, but the reason is because of another
// upcoming feature that may decide to patch shaders at the last possible
// moment once the pipeline state is known, and this is the best point to do
// that. Later we can look into running the ShaderRegex engine earlier (at
// least on initial load when not hunting), but for now to keep things simpler
// we will do all the auto patching from one place.
//
// We do want to avoid replacing a shader that has already been replaced from
// ShaderFixes, either at shader creation time, or dynamically by the
// mReloadedShaders map - user replaced shaders should always take priority
// over automatically replaced shaders.
template <class ID3D11Shader,
	void (__stdcall ID3D11DeviceContext::*GetShaderVS2013BUGWORKAROUND)(ID3D11Shader**, ID3D11ClassInstance**, UINT*),
	void (__stdcall ID3D11DeviceContext::*SetShaderVS2013BUGWORKAROUND)(ID3D11Shader*, ID3D11ClassInstance*const*, UINT)
>
bool HackerContext::DeferredShaderReplacement(ID3D11DeviceChild *shader, UINT64 hash, const wchar_t *shader_type)
{
	ID3D11Shader *bound_shader = NULL, *replacement = NULL;
	ID3D11ClassInstance *class_instances[256];
	ShaderReloadMap::iterator orig_info_i;
	OriginalShaderInfo *orig_info = NULL;
	UINT num_instances = 0;
	bool pending = false;
	unsigned i;
	Profiling::Spike::Scope spike(Profiling::Spike::SHADER_REGEX, shader_type, hash);

	EnterCriticalSectionPretty(&G->mCriticalSection);

	// Faster than catching an out_of_range exception from .at():
	orig_info_i = lookup_reloaded_shader(shader);
	if (orig_info_i == G->mReloadedShaders.end())
		goto out_drop;
	orig_info = &orig_info_i->second;

	if (!orig_info->deferred_replacement_candidate)
		goto out_drop;

	if (!orig_info->deferred_replacement_processed) {
		// Remember that we have analysed this one so we don't check it
		// again (until config reload) regardless of whether we patch it
		// or not. The exception is a shader the background ShaderRegex
		// threads are still working on, which is drawn as it is for now
		// and checked again on the next draw:
		apply_shader_regex_to_shader(mOrigDevice1, orig_info, &pending);
		orig_info->deferred_replacement_processed = !pending;
	}

	// A config reload may have put a new replacement in place without
	// the game binding the shader again since, so make sure the one
	// bound is the current one. Held across the unlock below so that a
	// reload on another thread cannot release it under us:
	if (orig_info->replacement && (orig_info->replacement_from_regex || orig_info->replacement_from_fingerprint))
		replacement = (ID3D11Shader*)orig_info->replacement;
	else if (orig_info->restore_original && !orig_info->replacement && !orig_info->linkage)
		replacement = (ID3D11Shader*)shader;
	if (replacement)
		replacement->AddRef();

	// Now that we've finished updating our data structures we can drop the
	// critical section before calling into DirectX to bind the replacement
	// shader. This was necessary to avoid a deadlock with the resource
	// release tracker, but that now uses a different lock.
	LeaveCriticalSection(&G->mCriticalSection);

	if (!replacement)
		return pending;

	// And bind the replaced shader in time for this draw call:
	// VSBUGWORKAROUND: VS2013 toolchain has a bug that mistakes a member
	// pointer called "SetShader" for the SetShader we have in
	// HackerContext, even though the member pointer we were passed very
	// clearly points to a member function of ID3D11DeviceContext. VS2015
	// toolchain does not suffer from this bug.
	(mOrigContext1->*GetShaderVS2013BUGWORKAROUND)(&bound_shader, class_instances, &num_instances);
	if (bound_shader != replacement)
		(mOrigContext1->*SetShaderVS2013BUGWORKAROUND)(replacement, class_instances, num_instances);
	if (bound_shader)
		bound_shader->Release();
	for (i = 0; i < num_instances; i++) {
		if (class_instances[i])
			class_instances[i]->Release();
	}
	replacement->Release();
	return pending;

out_drop:
	LeaveCriticalSection(&G->mCriticalSection);
	return false;
}

void HackerContext::UpdateDeferredShaderGeneration()
{
	if (mDeferredShaderGeneration == G->deferred_shader_generation)
		return;

	// Shaders that were already analysed may be candidates again, and the
	// game need not bind them again before its next draw, so recheck
	// whatever is bound to every stage. DeferredShaderReplacement() is
	// still the one to decide under the lock:
	mDeferredShaderGeneration = G->deferred_shader_generation;
	if (ShaderRecords::enabled.load(std::memory_order_relaxed) && !IsDx12ShimContext()) {
		auto restore = [&](const auto &handle, UINT64 &hash) {
			if (handle && !hash)
				hash = LookupShaderHandle(handle.Get())->hash;
		};
		restore(mCurrentVertexShaderHandle, mCurrentVertexShader);
		restore(mCurrentHullShaderHandle, mCurrentHullShader);
		restore(mCurrentDomainShaderHandle, mCurrentDomainShader);
		restore(mCurrentGeometryShaderHandle, mCurrentGeometryShader);
		restore(mCurrentPixelShaderHandle, mCurrentPixelShader);
		restore(mCurrentComputeShaderHandle, mCurrentComputeShader);
	}
	mVertexShaderDeferredPending = true;
	mHullShaderDeferredPending = true;
	mDomainShaderDeferredPending = true;
	mGeometryShaderDeferredPending = true;
	mPixelShaderDeferredPending = true;
	mComputeShaderDeferredPending = true;
}

ShaderOverride* HackerContext::LookupShaderOverride(UINT64 hash)
{
	ShaderOverrideCacheEntry *entry = &mShaderOverrideCache[
		(hash * 0x9E3779B97F4A7C15ull) >> (64 - SHADER_OVERRIDE_CACHE_BITS)];
	// Read before the lookup, so that an entry cached while another thread
	// was inserting is stale once that thread bumps the generation:
	unsigned generation = G->shader_override_generation;
	ShaderOverrideMap::iterator i;

	if (entry->hash == hash && entry->generation == generation) {
		if (Profiling::mode == Profiling::Mode::SUMMARY) {
			Profiling::shaderoverride_lookup_overhead.count++;
			if (entry->shader_override)
				Profiling::shaderoverride_lookup_overhead.hits++;
		}
		return entry->shader_override;
	}

	i = lookup_shaderoverride(hash);
	entry->hash = hash;
	entry->generation = generation;
	// Removing the last dynamic link must also clear the implicit partner filter.
	entry->shader_override = i != G->mShaderOverrideMap.end() && !i->second.command_list.ini_section.empty()
		? &i->second : nullptr;
	return entry->shader_override;
}

const HackerContext::ShaderHandleCacheEntry* HackerContext::LookupShaderHandle(ID3D11DeviceChild *shader)
{
	ShaderHandleCacheEntry *entry = &mShaderHandleCache[
		((uint64_t)(uintptr_t)shader * 0x9E3779B97F4A7C15ull) >> (64 - SHADER_HANDLE_CACHE_BITS)];
	// Read before the lookups, as LookupShaderOverride() does:
	unsigned generation = G->shader_handle_generation;

	if (entry->shader == shader && entry->generation == generation) {
		if (Profiling::mode == Profiling::Mode::SUMMARY) {
			Profiling::shader_hash_lookup_overhead.count++;
			if (entry->hash_found)
				Profiling::shader_hash_lookup_overhead.hits++;
			Profiling::shader_reload_lookup_overhead.count++;
			if (entry->reload_info)
				Profiling::shader_reload_lookup_overhead.hits++;
		}
		return entry;
	}

	// Shaders created on other threads are added to these maps
	EnterCriticalSectionPretty(&G->mCriticalSection);
	ShaderMap::iterator i = lookup_shader_hash(shader);
	ShaderReloadMap::iterator j = lookup_reloaded_shader(shader);
	entry->shader = shader;
	entry->generation = generation;
	entry->hash_found = i != G->mShaders.end();
	entry->hash = entry->hash_found ? i->second : 0;
	entry->reload_info = (j != G->mReloadedShaders.end()) ? &j->second : NULL;
	LeaveCriticalSection(&G->mCriticalSection);
	entry->buffer_srv_slots_shader = NULL;
	entry->bindings = NULL;
	return entry;
}

bool HackerContext::BoundShaderInfo(ID3D11DeviceChild *shader, ShaderOverride **shader_override,
		const ShaderBindings **bindings)
{
	ShaderHandleCacheEntry *entry = const_cast<ShaderHandleCacheEntry*>(LookupShaderHandle(shader));

	if (!entry->hash_found)
		return false;

	if (shader_override)
		*shader_override = LookupShaderOverride(entry->hash);

	if (bindings) {
		if (!entry->bindings) {
			// Shaders created on other threads insert into the cache
			CriticalSectionGuard(&G->mShaderBindingsLock);
			auto it = G->mShaderBindingsCache.find(entry->hash);
			if (it != G->mShaderBindingsCache.end())
				entry->bindings = &it->second;
		}
		*bindings = entry->bindings;
	}
	return true;
}

void HackerContext::DeferredShaderReplacementBeforeDraw()
{
	Profiling::State profiling_state;

	if (!shader_regex_d3d_groups && !ShaderRecords::fixes && mDeferredShaderGeneration == G->deferred_shader_generation)
		return;

	UpdateDeferredShaderGeneration();

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	// Each bound shader only needs to go through this once: whatever the
	// outcome, DeferredShaderReplacement() marks it processed (or it was
	// never a candidate), so further calls for it would just take the lock
	// to find that out again. Unless it reports that the outcome is still
	// being worked out in the background.
	if (mCurrentVertexShaderHandle && mVertexShaderDeferredPending) {
		mVertexShaderDeferredPending = DeferredShaderReplacement<ID3D11VertexShader,
			&ID3D11DeviceContext::VSGetShader,
			&ID3D11DeviceContext::VSSetShader>
			(mCurrentVertexShaderHandle.Get(), mCurrentVertexShader, L"vs");
	}
	if (mCurrentHullShaderHandle && mHullShaderDeferredPending) {
		mHullShaderDeferredPending = DeferredShaderReplacement<ID3D11HullShader,
			&ID3D11DeviceContext::HSGetShader,
			&ID3D11DeviceContext::HSSetShader>
			(mCurrentHullShaderHandle.Get(), mCurrentHullShader, L"hs");
	}
	if (mCurrentDomainShaderHandle && mDomainShaderDeferredPending) {
		mDomainShaderDeferredPending = DeferredShaderReplacement<ID3D11DomainShader,
			&ID3D11DeviceContext::DSGetShader,
			&ID3D11DeviceContext::DSSetShader>
			(mCurrentDomainShaderHandle.Get(), mCurrentDomainShader, L"ds");
	}
	if (mCurrentGeometryShaderHandle && mGeometryShaderDeferredPending) {
		mGeometryShaderDeferredPending = DeferredShaderReplacement<ID3D11GeometryShader,
			&ID3D11DeviceContext::GSGetShader,
			&ID3D11DeviceContext::GSSetShader>
			(mCurrentGeometryShaderHandle.Get(), mCurrentGeometryShader, L"gs");
	}
	if (mCurrentPixelShaderHandle && mPixelShaderDeferredPending) {
		mPixelShaderDeferredPending = DeferredShaderReplacement<ID3D11PixelShader,
			&ID3D11DeviceContext::PSGetShader,
			&ID3D11DeviceContext::PSSetShader>
			(mCurrentPixelShaderHandle.Get(), mCurrentPixelShader, L"ps");
	}

	if (ShaderStats::enabled.load(std::memory_order_relaxed) &&
		((mCurrentVertexShaderHandle && mVertexShaderDeferredPending) ||
		 (mCurrentHullShaderHandle && mHullShaderDeferredPending) ||
		 (mCurrentDomainShaderHandle && mDomainShaderDeferredPending) ||
		 (mCurrentGeometryShaderHandle && mGeometryShaderDeferredPending) ||
		 (mCurrentPixelShaderHandle && mPixelShaderDeferredPending)))
		ShaderStats::pending_draws.add();

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::shaderregex_overhead);
}

void HackerContext::DeferredShaderReplacementBeforeDispatch()
{
	if (!shader_regex_d3d_groups && !ShaderRecords::fixes && mDeferredShaderGeneration == G->deferred_shader_generation)
		return;

	UpdateDeferredShaderGeneration();

	if (!mCurrentComputeShaderHandle || !mComputeShaderDeferredPending)
		return;

	mComputeShaderDeferredPending = DeferredShaderReplacement<ID3D11ComputeShader,
		&ID3D11DeviceContext::CSGetShader,
		&ID3D11DeviceContext::CSSetShader>
		(mCurrentComputeShaderHandle.Get(), mCurrentComputeShader, L"cs");
	if (mComputeShaderDeferredPending)
		ShaderStats::pending_draws.add();
}

static UINT NextPow2(UINT v)
{
	// TODO: C++20
	// return v <= 1 ? 1 : std::bit_ceil(v);
	if (v <= 1)
		return 1;

	--v;
	v |= v >> 1;
	v |= v >> 2;
	v |= v >> 4;
	v |= v >> 8;
	v |= v >> 16;

	return ++v;
}

ID3D11Buffer* HackerContext::GetReadbackBuffer(UINT size)
{
	// Round the requested size up to the next power of two so buffers
	// can be reused across similarly sized requests instead of creating
	// a unique staging buffer for every size.
	UINT bucket = NextPow2(size);

	// Reuse an existing staging buffer for this size bucket if available.
	ID3D11Buffer** existing = mReadbackBuffers.find_ptr(bucket);

	if (existing && *existing)
		return *existing;

	D3D11_BUFFER_DESC desc = {};
	desc.ByteWidth = bucket;
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.MiscFlags = 0;
	desc.StructureByteStride = 0;

	ID3D11Buffer* buffer = nullptr;

	// Serialize resource creation with other device operations.
	LockResourceCreationMode();
	HRESULT hr = mOrigDevice1->CreateBuffer(&desc, nullptr, &buffer);
	UnlockResourceCreationMode();

	if (FAILED(hr))
	{
		LogInfo("GetReadbackBuffer: CreateBuffer(size=%u bucket=%u) failed hr=0x%08X\n", size, bucket, hr);
		return nullptr;
	}

	LogDebug("GetReadbackBuffer: Created %u-byte readback buffer\n", bucket);

	mReadbackBuffers.insert(bucket, buffer);

	return buffer;
}

HackerContext::ShaderResourceViewCacheEntry* HackerContext::ShaderResourceViewCacheBucket(ID3D11Resource *resource)
{
	// Fibonacci hashing, the low bits of a pointer are all alignment:
	uint64_t bucket = ((uint64_t)(uintptr_t)resource * 0x9E3779B97F4A7C15ull) >> (64 - SHADER_RESOURCE_VIEW_CACHE_BUCKET_BITS);

	return &mShaderResourceViewCache[bucket * SHADER_RESOURCE_VIEW_CACHE_WAYS];
}

ID3D11View* HackerContext::RecallShaderResourceView(ID3D11Resource *resource, UINT stride, UINT offset,
		DXGI_FORMAT format, UINT buf_size, ResourceCopyOptions options)
{
	ShaderResourceViewCacheEntry *bucket = ShaderResourceViewCacheBucket(resource);

	for (unsigned i = 0; i < SHADER_RESOURCE_VIEW_CACHE_WAYS; i++) {
		ShaderResourceViewCacheEntry *entry = &bucket[i];

		// The view holds a reference to its resource, so the address
		// cannot have passed to another resource in the meantime:
		if (!entry->view || entry->resource != resource
		 || entry->stride != stride || entry->offset != offset || entry->buf_size != buf_size
		 || entry->format != format || entry->options != options)
			continue;

		entry->frame_no = G->frame_no;
		entry->view->AddRef();
		return entry->view;
	}

	return NULL;
}

void HackerContext::NoteShaderResourceView(ID3D11View *view, ID3D11Resource *resource, UINT stride, UINT offset,
		DXGI_FORMAT format, UINT buf_size, ResourceCopyOptions options)
{
	ShaderResourceViewCacheEntry *bucket = ShaderResourceViewCacheBucket(resource);
	ShaderResourceViewCacheEntry *entry = &bucket[0];
	unsigned frame_no = G->frame_no;

	// A free entry, or else the one that has gone unused the longest:
	for (unsigned i = 0; i < SHADER_RESOURCE_VIEW_CACHE_WAYS && entry->view; i++) {
		if (!bucket[i].view || frame_no - bucket[i].frame_no > frame_no - entry->frame_no)
			entry = &bucket[i];
	}

	if (entry->view)
		entry->view->Release();
	else
		mShaderResourceViewCacheCount++;

	view->AddRef();
	entry->view = view;
	entry->resource = resource;
	entry->stride = stride;
	entry->offset = offset;
	entry->buf_size = buf_size;
	entry->format = format;
	entry->options = options;
	entry->frame_no = frame_no;
}

void HackerContext::ExpireShaderResourceViews()
{
	unsigned frame_no = G->frame_no;

	mShaderResourceViewCacheFrame = frame_no;

	for (ShaderResourceViewCacheEntry &entry : mShaderResourceViewCache) {
		// Kept while used in this frame or the one before it:
		if (!entry.view || frame_no - entry.frame_no < 2)
			continue;

		entry.view->Release();
		entry.view = NULL;
		entry.resource = NULL;
		mShaderResourceViewCacheCount--;
	}
}

void HackerContext::DeferInputLayoutOverride(HackerInputLayout* pInputLayout)
{
	LogDebug("HackerContext::DeferInputLayoutOverride(%s@%p) called pInputLayout=%p\n", type_name(this), this, pInputLayout);

	mOverrideInputLayout.Attach(pInputLayout);
}

void HackerContext::OverrideInputLayout()
{
	if (!mOverrideInputLayout)
		return;
	if (mOverrideInputLayout.Get() == mCurrentInputLayout.Get()) {
		mOverrideInputLayout.Reset();
		return;
	}

	LogDebug("HackerContext::OverrideInputLayout(%s@%p) called mOverrideInputLayout=%p\n", type_name(this), this, mOverrideInputLayout.Get());

	if (!mInputLayoutOverridden) {
		mOriginalInputLayout = mCurrentInputLayout;
		mInputLayoutOverridden = true;
	}

	IASetInputLayout(mOverrideInputLayout.Get());
}

void HackerContext::RestoreInputLayout()
{
	LogDebug("HackerContext::RestoreInputLayout(%s@%p) called mOriginalInputLayout=%p\n", type_name(this), this, mOriginalInputLayout.Get());

	IASetInputLayout(mOriginalInputLayout.Get());

	mOverrideInputLayout.Reset();
	mOriginalInputLayout.Reset();
	mInputLayoutOverridden = false;
}

HRESULT HackerContext::ComputeTextureHashes(std::span<DHash64Gpu::Job> jobs)
{
	if (mOrigContext1->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
		return E_NOTIMPL;
	ForgetGameBindings();
	return mDHasher.Compute(GetPassThroughOrigContext1(), jobs);
}

static std::optional<LodObservation> observe_indexed_draw(ID3D11DeviceContext *context,
	const DrawCallInfo &call, uint64_t shader, const HackerInputLayout &layout, const LodProgram &program)
{
	using Microsoft::WRL::ComPtr;
	if ((layout.VertexSlots() & program.common_dx11_slots) != program.common_dx11_slots)
		return {};
	ComPtr<ID3D11Buffer> ib;
	DXGI_FORMAT format;
	UINT offset;
	context->IAGetIndexBuffer(&ib, &format, &offset);
	if (!ib || offset)
		return {};
	const auto *index_info = GetResourceHandleInfo(ib.Get());
	if (!index_info || index_info->buffer_desc.Usage != D3D11_USAGE_IMMUTABLE)
		return {};
	const auto slots = program.slots_for(index_info->hash, shader, call);
	if (!slots || (slots.mask() & layout.InstanceSlots()) || (layout.VertexSlots() & slots.dx11_mask()) != slots.dx11_mask())
		return {};
	LodIndex index{index_info->hash, call.FirstIndex, call.IndexCount, call.InstanceCount,
		format == DXGI_FORMAT_R16_UINT ? 2u : format == DXGI_FORMAT_R32_UINT ? 4u : 0u};
	const auto bytes = index_info->buffer_desc.ByteWidth;
	if (!index.covers(bytes))
		return {};

	ID3D11Buffer *buffers[3];
	UINT strides[3], offsets[3];
	if (slots.uv == slots.position + 1 && slots.blend == slots.position + 2) {
		context->IAGetVertexBuffers(slots.position, 3, buffers, strides, offsets);
	} else {
		const UINT inputs[]{slots.position, slots.uv, slots.blend};
		for (unsigned i = 0; i < 3; ++i)
			context->IAGetVertexBuffers(inputs[i], 1, buffers + i, strides + i, offsets + i);
	}
	uint32_t hashes[3]{}, raw[3]{}, blend_bytes = 0;
	uint64_t serial = 0;
	for (unsigned i = 0; i < 3; ++i) {
		if (buffers[i]) {
			const auto *info = GetResourceHandleInfo(buffers[i]);
			if (info && !offsets[i] && strides[i] && info->buffer_desc.Usage == D3D11_USAGE_IMMUTABLE && info->data_hash) {
				hashes[i] = i == 2 ? info->data_hash : info->hash;
				raw[i] = info->data_hash;
				if (i == 0)
					serial = info->resource_generation;
				if (i == 2)
					blend_bytes = info->buffer_desc.ByteWidth;
			}
			buffers[i]->Release();
		}
	}
	if (!hashes[0] || !hashes[1] || !hashes[2])
		return {};
	if (program.snapshots && index_info->data_hash && index.count * index.width == bytes) {
		D3D11_PRIMITIVE_TOPOLOGY topology;
		context->IAGetPrimitiveTopology(&topology);
		if (topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST)
			index.data_hash = index_info->data_hash;
	}
	return LodObservation{program.generation, shader, index, hashes[0], hashes[1], hashes[2],
		strides[0], strides[1], strides[2], blend_bytes, serial, 0, LodBackend::Dx11, LodSubmission::Original,
		raw[0], raw[1], slots};
}

void HackerContext::CheckLodSkin(const DrawCallInfo *call, UINT slot)
{
	if (mLodDraw && &mLodDraw->call_info == call && lod_target && mCurrentInputLayout &&
	    slot == (mCurrentInputLayout->VertexSlots() == 3 ? 1u : 2u))
		mLodDraw->pending_skin = true;
}

void HackerContext::FinishLodReadback()
{
	auto &read = lod_readback;
	D3D11_MAPPED_SUBRESOURCE mapped;
	const HRESULT hr = mOrigContext1->Map(read.buffer.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
	if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
		return;
	if (SUCCEEDED(hr)) {
		const auto *data = static_cast<const uint8_t *>(mapped.pData);
		const auto size = read.stride * read.count;
		if (crc32c_hw(0, data, size) == read.position && crc32c_hw(0, data + size, read.count * 32) == read.blend)
			G->lod_program->skin_mesh(read.position, read.blend, read.count, read.stride,
				{data, size}, {data + size, read.count * 32}, read.separate_uv);
		mOrigContext1->Unmap(read.buffer.Get(), 0);
	}
	read.buffer.Reset();
}

static const ResourceHandleInfo *lod_input(ID3D11Buffer *buffer)
{
	const auto *info = buffer ? GetResourceHandleInfo(buffer) : nullptr;
	if (!info || !info->data_hash)
		return nullptr;
	if (info->buffer_desc.Usage == D3D11_USAGE_IMMUTABLE)
		return info;
	return info->lod_buffer_epoch && info->lod_buffer_epoch == LodSnapshots::buffer_epoch() ? info : nullptr;
}

void HackerContext::SkinLod(UINT count)
{
	using Microsoft::WRL::ComPtr;
	ComPtr<ID3D11Buffer> target;
	mOrigContext1->SOGetTargets(1, &target);
	if (target.Get() != lod_target || !target || !mCurrentInputLayout)
		return;
	D3D11_PRIMITIVE_TOPOLOGY topology;
	mOrigContext1->IAGetPrimitiveTopology(&topology);
	if (topology != D3D11_PRIMITIVE_TOPOLOGY_POINTLIST)
		return;
	ComPtr<ID3D11GeometryShader> shader;
	mOrigContext1->GSGetShader(&shader, nullptr, nullptr);
	UINT stride = 0, size = sizeof(stride);
	if (!shader || FAILED(shader->GetPrivateData(IID_LodStreamStride, &size, &stride)))
		return;
	const auto *out = GetResourceHandleInfo(target.Get());
	if (!out || !(out->buffer_desc.BindFlags & D3D11_BIND_VERTEX_BUFFER) ||
	    (out->buffer_desc.BindFlags & D3D11_BIND_RENDER_TARGET) ||
	    out->buffer_desc.ByteWidth != uint64_t(count) * stride || G->mTextureOverrideMap.contains(out->hash))
		return;
	const bool separate_uv = mCurrentInputLayout->VertexSlots() == 3;
	const UINT weight_slot = separate_uv ? 1 : 2;
	ID3D11Buffer *original[3];
	UINT strides[3], offsets[3];
	mOrigContext1->IAGetVertexBuffers(0, weight_slot + 1, original, strides, offsets);
	ComPtr<ID3D11Buffer> inputs[3];
	for (unsigned i = 0; i <= weight_slot; ++i)
		inputs[i].Attach(original[i]);
	if (strides[0] != stride || !LodProgram::observes_skin(stride, strides[weight_slot]) ||
	    uint64_t(count) * (stride + 32) > (8u << 20))
		return;
	uint32_t hashes[3]{};
	for (unsigned i = 0; i <= weight_slot; ++i) {
		const auto *info = lod_input(original[i]);
		if (!info || offsets[i] || info->buffer_desc.ByteWidth != uint64_t(count) * strides[i] ||
		    G->mTextureOverrideMap.contains(info->hash))
			return;
		hashes[i] = info->data_hash;
	}
	const auto match = G->lod_program->skin_mesh(hashes[0], hashes[weight_slot], count, stride, {}, {}, separate_uv);
	if (!match && !lod_readback.buffer) {
		const D3D11_BUFFER_DESC desc{count * (stride + 32), D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
		auto &read = lod_readback;
		if (SUCCEEDED(mOrigDevice1->CreateBuffer(&desc, nullptr, &read.buffer))) {
			read.position = hashes[0];
			read.blend = hashes[weight_slot];
			read.separate_uv = separate_uv;
			read.stride = stride;
			read.count = count;
			mOrigContext1->CopySubresourceRegion(read.buffer.Get(), 0, 0, 0, 0, original[0], 0, nullptr);
			mOrigContext1->CopySubresourceRegion(read.buffer.Get(), 0, count * stride, 0, 0, original[weight_slot], 0, nullptr);
		}
	}
	const auto *mesh = match.value_or(nullptr);
	if (!mesh || (!separate_uv && mesh->uv_stride != strides[1]))
		return;
	ID3D11Buffer *replacement[3];
	if (!PrepareLodBuffers(*mesh, replacement))
		return;
	const UINT bytes = mesh->vertices * stride;
	auto &output = lod_outputs[target.Get()];
	if (!output.replacement || output.mesh != mesh) {
		const auto previous = output.mesh ? output.mesh->vertices * output.mesh->stride : 0;
		if (bytes > (32u << 20) - (lod_output_bytes - previous))
			return;
		const D3D11_BUFFER_DESC desc{bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_VERTEX_BUFFER};
		ComPtr<ID3D11Buffer> buffer;
		if (FAILED(mOrigDevice1->CreateBuffer(&desc, nullptr, &buffer)))
			return;
		output.replacement = std::move(buffer);
		lod_output_bytes = lod_output_bytes - previous + bytes;
	}
	output.original = target;
	output.mesh = mesh;
	output.frame = G->frame_no;
	output.position = hashes[0];
	output.uv = separate_uv ? 0 : hashes[1];
	output.blend = hashes[weight_slot];
	output.count = count;
	output.primary = {};
	output.bound = false;
	// Preserve the game's stream for consumers whose range or material doesn't match.
	mOrigContext1->SOSetTargets(1, output.replacement.GetAddressOf(), offsets);
	if (separate_uv)
		replacement[1] = replacement[2];
	mOrigContext1->IASetVertexBuffers(0, weight_slot + 1, replacement, strides, offsets);
	mOrigContext1->Draw(mesh->vertices, 0);
	mOrigContext1->IASetVertexBuffers(0, weight_slot + 1, original, strides, offsets);
	const UINT append = UINT(-1);
	mOrigContext1->SOSetTargets(1, target.GetAddressOf(), &append);
}

const LodMesh *HackerContext::FindLodSkin(const DrawCallInfo &call)
{
	using Microsoft::WRL::ComPtr;
	if (lod_outputs.empty() || (mCurrentInputLayout->InstanceSlots() & 7) ||
	    ((mGameVertexBuffersKnown & 1) && !game_has_unwrapped_context.load(std::memory_order_relaxed) &&
	     !lod_outputs.contains(mGameVertexBuffers[0])))
		return nullptr;
	ComPtr<ID3D11Buffer> position, uv, blend, ib;
	UINT stride, offset;
	mOrigContext1->IAGetVertexBuffers(0, 1, &position, &stride, &offset);
	auto found = lod_outputs.find(position.Get());
	if (found == lod_outputs.end() || offset)
		return nullptr;
	auto &output = found->second;
	if (!output.mesh || output.frame != G->frame_no || !output.count || output.mesh->stride != stride)
		return nullptr;
	const bool separate_uv = output.mesh->layout == LodMesh::Layout::SeparateUV;
	if (separate_uv) {
		const auto slots = mCurrentInputLayout->VertexSlots();
		if (slots != 3 && slots != 7)
			return nullptr;
	} else {
		mOrigContext1->IAGetVertexBuffers(2, 1, &blend, &stride, &offset);
		const auto *weights = lod_input(blend.Get());
		if (!weights || offset || stride != 32 || weights->data_hash != output.blend)
			return nullptr;
	}
	mOrigContext1->IAGetVertexBuffers(1, 1, &uv, &stride, &offset);
	const auto *texture = lod_input(uv.Get());
	if (separate_uv && mCurrentInputLayout->UVExtent() > output.mesh->uv_stride &&
	    (mCurrentInputLayout->VertexSlots() != 3 || stride != mCurrentInputLayout->UVExtent()))
		return nullptr;
	// A history-only pass needs evidence for the next frame even when its previous pose is missing.
	// Only a successful binding constrains later separate-UV passes in this frame.
	const bool provisional = separate_uv && !output.bound;
	if (!texture || offset || (!provisional && texture->data_hash != output.uv))
		return nullptr;
	DXGI_FORMAT format;
	mOrigContext1->IAGetIndexBuffer(&ib, &format, &offset);
	const auto *indices = lod_input(ib.Get());
	if (!indices || offset)
		return nullptr;
	LodIndex index{indices->hash, call.FirstIndex, call.IndexCount, call.InstanceCount,
		format == DXGI_FORMAT_R16_UINT ? 2u : format == DXGI_FORMAT_R32_UINT ? 4u : 0u};
	const bool first = provisional || !output.primary.hash;
	if ((first && index.first) || !output.mesh->matches_skin_draw(index, indices->buffer_desc.ByteWidth, texture->hash,
	    texture->buffer_desc.ByteWidth, stride, output.count, first ? index.count : output.primary.count))
		return nullptr;
	if (first) {
		output.primary = index;
		output.uv = texture->data_hash;
	} else if (index.hash != output.primary.hash || index.width != output.primary.width) {
		return nullptr;
	}
	return output.mesh;
}

bool HackerContext::BindLodSkin(const LodMesh &mesh)
{
	if (!mCurrentInputLayout || !PrepareLodMesh(mesh))
		return false;
	auto &saved = mLodBindings;
	const auto found = lod_outputs.find(saved.streams[0]);
	if (found == lod_outputs.end() || !found->second.count)
		return false;
	auto &current = found->second;
	ID3D11Buffer *third = nullptr;
	UINT third_stride = saved.strides[2], third_offset = saved.offsets[2];
	if (mesh.layout != LodMesh::Layout::SeparateUV) {
		third = static_cast<ID3D11Buffer *>(mesh.vertex_buffers[2]->resource);
	} else if (saved.previous_skin) {
		// The two stream-output buffers can have identical descriptor hashes. Follow the game's actual history binding.
		if (!lod_checks[2] || saved.offsets[2] || saved.strides[2] != mesh.stride)
			return false;
		const auto history = lod_outputs.find(saved.streams[2]);
		if (history == lod_outputs.end())
			return false;
		const auto &previous = history->second;
		if (previous.frame + 1 != current.frame || previous.mesh != &mesh || previous.count != current.count ||
		    previous.position != current.position || previous.blend != current.blend || previous.uv != current.uv ||
		    previous.primary.hash != current.primary.hash || previous.primary.width != current.primary.width ||
		    previous.primary.count != current.primary.count)
			return false;
		third = previous.replacement.Get();
	} else if (mCurrentInputLayout->UVExtent() > mesh.uv_stride) {
		auto *layout = mCurrentInputLayout->SplitBlendLayout(mOrigDevice1, mesh.uv_stride);
		third = static_cast<ID3D11Buffer *>(mesh.vertex_buffers[2]->resource);
		if (!layout || !third)
			return false;
		mOrigContext1->IASetInputLayout(layout);
		saved.split_blend = true;
		third_stride = 32;
		third_offset = 0;
	}
	mOrigContext1->IASetVertexBuffers(0, 1, current.replacement.GetAddressOf(), saved.strides, saved.offsets);
	if (third)
		mOrigContext1->IASetVertexBuffers(2, 1, &third, &third_stride, &third_offset);
	current.bound = true;
	return true;
}

void HackerContext::BeforeDraw(DrawContext &data, bool hunting_only)
{
	Profiling::Spike::Scope spike(Profiling::Spike::DRAW_PRE);

	draw_number++;

	mCheckTextureOverrideResultCount = 0;
	mCheckTextureOverrideResultsDraw = &data.call_info;
	ForgetDrawOutputViews();

	if (mShaderResourceViewCacheCount && mShaderResourceViewCacheFrame != G->frame_no)
		ExpireShaderResourceViews();

	Profiling::State profiling_state;

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	// Register index buffer if it wasn't explicitly set in current indexed draw call.
	// Required for CheckTextureOverride to work for indexed draw calls that are re-using previously set IB.
	if (G->track_implicit_index_buffers)
	{
		IndexBufferBinding& b = mCurrentIndexBufferBinding;
		if (!b.is_explicit && b.buffer && data.call_info.IndexCount) {
			mOrigContext1->IASetIndexBuffer(b.buffer, b.format, b.offset);
		}
		b.is_explicit = false;
	}

	const bool skin = mImmediateContext && !IsDx12ShimContext() && G->lod_program &&
		LodProgram::skin_layouts.load(std::memory_order_relaxed);
	if ((!lod_outputs.empty() || lod_readback.buffer) && (!skin || lod_generation != G->lod_program->generation)) {
		lod_outputs.clear();
		lod_readback.buffer.Reset();
		lod_output_bytes = 0;
	}
	if (skin) {
		lod_generation = G->lod_program->generation;
		if (lod_frame != G->frame_no) {
			lod_frame = G->frame_no;
			if (lod_readback.buffer)
				FinishLodReadback();
			std::erase_if(lod_outputs, [&](const auto &entry) {
				const auto &output = entry.second;
				if (output.mesh && lod_frame - output.frame <= 1)
					return false;
				if (output.mesh)
					lod_output_bytes -= output.mesh->vertices * output.mesh->stride;
				return true;
			});
		}
		if (lod_target)
			if (auto it = lod_outputs.find(lod_target); it != lod_outputs.end())
				it->second.count = 0;
	}
	if (G->lod_program && !IsDx12ShimContext() && data.call_info.IndexCount && !data.call_info.FirstVertex &&
	    !data.call_info.FirstInstance && data.call_info.InstanceCount <= 1 && mCurrentInputLayout) {
		if (skin) {
			data.lod_mesh = FindLodSkin(data.call_info);
			data.pending_skin = data.lod_mesh != nullptr;
		}
		if (!data.lod_mesh && (G->lod_program->indexed() || G->lod_program->has_components()))
			data.lod = observe_indexed_draw(mOrigContext1, data.call_info, mCurrentVertexShader,
				*mCurrentInputLayout.Get(), *G->lod_program);
	}
	if (data.lod && G->lod_program) {
		if (!IsDx12ShimContext())
			data.lod->pixel_shader = mCurrentPixelShader;
		if (!G->lod_program->direct.empty())
			data.lod_plan = G->lod_program->direct_blend(*data.lod, data.call_info, uintptr_t(mHackerDevice), G->frame_no);
		if (!data.lod_plan)
			data.lod_mesh = G->lod_program->indexed_mesh(*data.lod);
		if (G->lod_program->direct.empty())
			data.lod.reset();
	}
	const bool producer = skin && lod_target && data.call_info.type == DrawCall::Draw &&
		data.call_info.VertexCount >= 32 && !data.call_info.FirstVertex && mCurrentInputLayout &&
		((mCurrentInputLayout->VertexSlots() & 5) == 5 || mCurrentInputLayout->VertexSlots() == 3) &&
		!(mCurrentInputLayout->InstanceSlots() & 7);
	mLodDraw = data.lod_plan || data.lod_mesh || producer ? &data : nullptr;
	if (data.lod_mesh) {
		lod_checks = {};
		lod_posts.clear();
	}
	if (data.lod_mesh && !IsDx12ShimContext()) {
		auto &saved = mLodBindings;
		saved.previous_skin = data.lod_mesh->layout == LodMesh::Layout::SeparateUV && (mCurrentInputLayout->VertexSlots() & 4);
		saved.split_blend = false;
		mOrigContext1->IAGetVertexBuffers(0, 3, saved.streams, saved.strides, saved.offsets);
		mOrigContext1->IAGetIndexBuffer(&saved.index, &saved.format, &saved.index_offset);
	}

	// If we are not hunting shaders, we should skip all of this shader management for a performance bump.
	if (G->hunting == HUNTING_MODE_ENABLED)
	{
		// Register currently set index and vertex buffers for browsing in Shader Hunting Mode overlay.
		if (G->track_region_hashes && !IsDx12ShimContext())
		{
			// Register Index Buffer hash.
			if (G->mSelectedIndexBuffer != 0 && G->mSelectedIndexBuffer != UINT32_MAX || G->mSelectedIndexBufferPos == INT_MAX) {
				IndexBufferBinding& b = mCurrentIndexBufferBinding;
				if (b.buffer && b.offset) {
					UINT region_offset = GetIndexBufferRegionOffset(b.format, &data.call_info, b.offset);
					UINT region_size = GetIndexBufferRegionSize(b.format, &data.call_info);
					mCurrentIndexBuffer = GetRegionHash(this, b.buffer, region_offset, region_size);
					RegisterVisitedIndexBuffer(mCurrentIndexBuffer);
				}
			}
			// Update Vertex Buffers hashes.
			if (G->mSelectedVertexBuffer != 0 && G->mSelectedVertexBuffer != UINT32_MAX || G->mSelectedVertexBufferPos == INT_MAX) {
				UINT start_pos = 0, end_pos = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
				if (G->gSelectedVertexBufferSlotId >= 0) {
					start_pos = G->gSelectedVertexBufferSlotId;
					end_pos = G->gSelectedVertexBufferSlotId + 1;
				}
				for (UINT i = start_pos; i < end_pos; i++) {
					VertexBufferBinding& b = mCurrentVertexBuffersBindings[i];
					if (b.buffer && b.stride) {
						UINT region_offset = GetVertexBufferRegionOffset(b.stride, &data.call_info, b.offset);
						UINT region_size = GetVertexBufferRegionSize(b.stride, &data.call_info);
						mCurrentVertexBuffers[i] = GetRegionHash(this, b.buffer, region_offset, region_size);
					}
				}
				// Register Vertex Buffers hashes under the same lock.
				EnterCriticalSectionPretty(&G->mCriticalSection);
				for (UINT i = 0; i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; i++) {
					RegisterVisitedVertexBufferNoLock(mCurrentVertexBuffers[i], i);
				}
				LeaveCriticalSection(&G->mCriticalSection);
			}
		}

		UINT selectedVertexBufferPos = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
		UINT selectedRenderTargetPos;
		UINT i;

		// In some cases stat collection can have a significant
		// performance impact or may result in a runaway memory leak,
		// so only do it if dump_usage is enabled.
		if (G->DumpUsage)
			RecordGraphicsShaderStats();

		EnterCriticalSectionPretty(&G->mCriticalSection);
		{
			// Selection
			if (G->mSelectedVertexBuffer != 0 && G->mSelectedVertexBuffer != UINT32_MAX) {
				for (i = 0; i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; ++i) {
					if (mCurrentVertexBuffers[i] == G->mSelectedVertexBuffer) {
						G->gVisitedVertexBufferSlotIds.insert(i);
						if (G->gSelectedVertexBufferSlotId == -1 || i == G->gSelectedVertexBufferSlotId) {
							G->gSelectedVertexBufferDrawInfo = data.call_info;
							selectedVertexBufferPos = i;
						}
					}
				}
			}
			for (selectedRenderTargetPos = 0; selectedRenderTargetPos < mCurrentRenderTargets.size(); ++selectedRenderTargetPos) {
				if (mCurrentRenderTargets[selectedRenderTargetPos] == G->mSelectedRenderTarget)
					break;
			}
			if (mCurrentIndexBuffer == G->mSelectedIndexBuffer ||
				mCurrentVertexShader == G->mSelectedVertexShader ||
				mCurrentPixelShader == G->mSelectedPixelShader ||
				mCurrentGeometryShader == G->mSelectedGeometryShader ||
				mCurrentDomainShader == G->mSelectedDomainShader ||
				mCurrentHullShader == G->mSelectedHullShader ||
				selectedVertexBufferPos < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT ||
				selectedRenderTargetPos < mCurrentRenderTargets.size())
			{
				LogDebug("  Skipping selected operation. CurrentIndexBuffer = %08lx, CurrentVertexShader = %016I64x, CurrentPixelShader = %016I64x\n",
					mCurrentIndexBuffer, mCurrentVertexShader, mCurrentPixelShader);

				// Snapshot render target list.
				if (G->mSelectedRenderTargetSnapshot != G->mSelectedRenderTarget)
				{
					G->mSelectedRenderTargetSnapshotList.clear();
					G->mSelectedRenderTargetSnapshot = G->mSelectedRenderTarget;
				}
				G->mSelectedRenderTargetSnapshotList.insert(mCurrentRenderTargets.begin(), mCurrentRenderTargets.end());
				// Snapshot info.
				if (G->mSelectedVertexBuffer != 0 && G->mSelectedVertexBuffer != UINT32_MAX) {
					UINT start_pos = 0, end_pos = D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
					if (G->gSelectedVertexBufferSlotId >= 0) {
						start_pos = G->gSelectedVertexBufferSlotId;
						end_pos = G->gSelectedVertexBufferSlotId + 1;
					}
					for (i = start_pos; i < end_pos; i++) {
						if (mCurrentVertexBuffers[i] == G->mSelectedVertexBuffer) {
							G->mSelectedVertexBuffer_VertexShader.insert(mCurrentVertexShader);
							G->mSelectedVertexBuffer_PixelShader.insert(mCurrentPixelShader);
						}
					}
				}
				if (G->mSelectedIndexBuffer != 0 && G->mSelectedIndexBuffer != UINT32_MAX) {
					if (mCurrentIndexBuffer == G->mSelectedIndexBuffer) {
						G->gSelectedIndexBufferDrawInfo = data.call_info;
						G->mSelectedIndexBuffer_VertexShader.insert(mCurrentVertexShader);
						G->mSelectedIndexBuffer_PixelShader.insert(mCurrentPixelShader);
					}
				}
				if (mCurrentVertexShader == G->mSelectedVertexShader) {
					for (i = 0; i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; i++) {
						if (mCurrentVertexBuffers[i])
							G->mSelectedVertexShader_VertexBuffer.insert(mCurrentVertexBuffers[i]);
					}
					if (mCurrentIndexBuffer)
						G->mSelectedVertexShader_IndexBuffer.insert(mCurrentIndexBuffer);
				}
				if (mCurrentPixelShader == G->mSelectedPixelShader) {
					for (i = 0; i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; i++) {
						if (mCurrentVertexBuffers[i])
							G->mSelectedPixelShader_VertexBuffer.insert(mCurrentVertexBuffers[i]);
					}
					if (mCurrentIndexBuffer)
						G->mSelectedPixelShader_IndexBuffer.insert(mCurrentIndexBuffer);
				}
				data.marking = G->marking_mode;
				if (data.marking == MarkingMode::SKIP)
				{
					data.call_info.skip = true;

					// If we have transferred the draw call to a custom shader via "handling =
					// skip" and "draw = from_caller" we still want a way to skip it for hunting.
					// We can't reuse call_info.skip for that, as that is also set by
					// "handling=skip", which may happen before the "draw=from_caller", so we
					// use a second skip flag specifically for hunting:
					data.call_info.hunting_skip = true;
				}
				else if (data.marking == MarkingMode::PINK && !IsDx12ShimContext())
				{
					if (G->mPinkingShader)
						data.oldPixelShader = SwitchPSShader(G->mPinkingShader);
				}
			}
		}
		LeaveCriticalSection(&G->mCriticalSection);
	}

	if (!G->fix_enabled || hunting_only || (data.marking == MarkingMode::ORIGINAL && IsDx12ShimContext()))
		goto out_profile;

	if (ShaderRecords::pending.load(std::memory_order_acquire) && !IsDx12ShimContext())
		ShaderRecords::LinkCommands();
	DeferredShaderReplacementBeforeDraw();

	// Override settings?
	if (!G->mShaderOverrideMap.empty()) {
		ShaderOverride *shader_override;

		shader_override = LookupShaderOverride(mCurrentVertexShader);
		if (shader_override) {
			data.post_commands[0] = &shader_override->post_command_list;
			ProcessShaderOverride(shader_override, false, &data);
		}

		if (mCurrentHullShader) {
			shader_override = LookupShaderOverride(mCurrentHullShader);
			if (shader_override) {
				data.post_commands[1] = &shader_override->post_command_list;
				ProcessShaderOverride(shader_override, false, &data);
			}
		}

		if (mCurrentDomainShader) {
			shader_override = LookupShaderOverride(mCurrentDomainShader);
			if (shader_override) {
				data.post_commands[2] = &shader_override->post_command_list;
				ProcessShaderOverride(shader_override, false, &data);
			}
		}

		if (mCurrentGeometryShader) {
			shader_override = LookupShaderOverride(mCurrentGeometryShader);
			if (shader_override) {
				data.post_commands[3] = &shader_override->post_command_list;
				ProcessShaderOverride(shader_override, false, &data);
			}
		}

		shader_override = LookupShaderOverride(mCurrentPixelShader);
		if (shader_override) {
			data.post_commands[4] = &shader_override->post_command_list;
			ProcessShaderOverride(shader_override, true, &data);
		}

		OverrideInputLayout();
	}

out_profile:
	FlushSlotCache(this);
	if (!data.call_info.skip)
		GuardShaderResources(false);

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::draw_overhead);
}

void HackerContext::GetShaderHashes(UINT64 hashes[5])
{
	hashes[0] = mCurrentVertexShader;
	hashes[1] = mCurrentHullShader;
	hashes[2] = mCurrentDomainShader;
	hashes[3] = mCurrentGeometryShader;
	hashes[4] = mCurrentPixelShader;
}

bool HackerContext::PrepareLodBlend()
{
	auto &draw = *mLodDraw;
	if (IsDx12ShimContext())
		return true;
	Microsoft::WRL::ComPtr<ID3D11Buffer> original;
	UINT stride, offset;
	mOrigContext1->IAGetVertexBuffers(draw.lod->slots.blend, 1, &original, &stride, &offset);
	auto *info = original ? GetResourceHandleInfo(original.Get()) : nullptr;
	if (!info || offset || stride != draw.lod->blend_stride || info->data_hash != draw.lod->blend ||
	    info->buffer_desc.ByteWidth != draw.lod->blend_bytes || info->buffer_desc.Usage != D3D11_USAGE_IMMUTABLE)
		return false;
	draw.original_blend = std::move(original);
	return true;
}

void HackerContext::AfterDraw(DrawContext &data)
{
	if (data.original_blend) {
		Microsoft::WRL::ComPtr<ID3D11Buffer> bound;
		UINT stride, offset;
		mOrigContext1->IAGetVertexBuffers(data.lod->slots.blend, 1, &bound, &stride, &offset);
		if (bound && bound.Get() == data.lod_plan->weights->resource && !offset && stride == data.lod->blend_stride) {
			data.lod->submission = LodSubmission::Blend;
			mOrigContext1->IASetVertexBuffers(data.lod->slots.blend, 1, data.original_blend.GetAddressOf(), &stride, &offset);
		}
	}
	if (data.lod && !IsDx12ShimContext() && !data.call_info.skip && G->lod_program) {
		const std::span<const LodObservation> observed(&*data.lod, 1);
		if (mImmediateContext)
			G->lod_program->submit(observed, uintptr_t(mHackerDevice), G->frame_no);
		else
			mDeferredLod.append(observed);
	}
	if (G->analyse_frame && DesktopAnalysis::commands && !IsDx12ShimContext())
		DesktopAnalysis::commands->Outcome(data.call_info.skip ? "skipped" : "issued");
	int i;
	Profiling::State profiling_state;
	Profiling::Spike::Scope spike(Profiling::Spike::DRAW_POST);

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	if (data.call_info.skip)
		Profiling::skipped_draw_calls++;
	else if (GpuWatch::enabled) {
		UINT64 hashes[5];
		GetShaderHashes(hashes);
		GpuWatch::mark_call(mOrigContext1, data.call_info, hashes);
	}

	for (i = 0; i < 5; i++) {
		if (data.post_commands[i]) {
			RunCommandListInScope(mHackerDevice, this, data.post_commands[i], &data.call_info, true);
		}
	}

	mLodDraw = nullptr;
	// The bindings are the game's to change again from here:
	if (data.lod_mesh && !IsDx12ShimContext()) {
		auto &saved = mLodBindings;
		if (saved.split_blend)
			mOrigContext1->IASetInputLayout(mCurrentInputLayout ? mCurrentInputLayout->GetOrigInputLayout() : nullptr);
		mOrigContext1->IASetVertexBuffers(0, 3, saved.streams, saved.strides, saved.offsets);
		mOrigContext1->IASetIndexBuffer(saved.index, saved.format, saved.index_offset);
		for (auto *stream : saved.streams)
			if (stream)
				stream->Release();
		saved.index->Release();
	}
	if (!material_slots.empty() || !effect_slots.empty() || !color_slots.empty())
		RestoreMaterial();
	mCheckTextureOverrideResultCount = 0;
	mCheckTextureOverrideResultsDraw = NULL;
	ForgetDrawOutputViews();

	if (data.oldVertexShader) {
		ID3D11VertexShader *ret;
		ret = SwitchVSShader(data.oldVertexShader);
		data.oldVertexShader->Release();
		if (ret)
			ret->Release();
	}
	if (data.oldPixelShader) {
		ID3D11PixelShader *ret;
		ret = SwitchPSShader(data.oldPixelShader);
		data.oldPixelShader->Release();
		if (ret)
			ret->Release();
	}

	if (mInputLayoutOverridden)
		RestoreInputLayout();

	EndSlotCacheScope(this);

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::draw_overhead);
}

// -----------------------------------------------------------------------------------------------

ULONG STDMETHODCALLTYPE HackerContext::AddRef(void)
{
	return mOrigContext1->AddRef();
}


// Must set the reference that the HackerDevice uses to null, because otherwise
// we see that dead reference reused in GetImmediateContext, in FC4.

STDMETHODIMP_(ULONG) HackerContext::Release(THIS)
{
	ULONG ulRef = mOrigContext1->Release();
	LogDebug("HackerContext::Release counter=%d, this=%p\n", ulRef, this);

	if (ulRef <= 0)
	{
		LogInfo("  deleting self\n");

		if (mHackerDevice != nullptr) {
			if (mHackerDevice->GetHackerContext() == this) {
				LogInfo("  clearing mHackerDevice->mHackerContext\n");
				mHackerDevice->SetHackerContext(nullptr);
			}
		} else
			LogInfo("HackerContext::Release - mHackerDevice is NULL\n");

		delete this;
		return 0L;
	}
	return ulRef;
}

// In a strange case, Mafia 3 calls this hacky interface with the request for
// the ID3D11DeviceContext.  That's right, it calls to get the exact
// same object that it is using to call.  I swear.

std::atomic<bool> game_has_unwrapped_context;

void NoteUnwrappedContext(const char *how)
{
	if (!game_has_unwrapped_context.exchange(true))
		LogInfo("The game has %s of Direct3D's own: checktextureoverride asks Direct3D for every binding\n", how);
}

bool IsBindingProxyInterface(REFIID riid, bool of_context)
{
	if (of_context)
		return riid == __uuidof(ID3D11DeviceContext2) || riid == __uuidof(ID3D11DeviceContext3)
			|| riid == __uuidof(ID3D11DeviceContext4);
	return riid == __uuidof(ID3D11Device2) || riid == __uuidof(ID3D11Device3)
		|| riid == __uuidof(ID3D11Device4) || riid == __uuidof(ID3D11Device5);
}

void NoteGameSrvsOf(HackerContext *context, int stage, UINT first, UINT count, ID3D11ShaderResourceView *const *views)
{
	context->ForgetCommandListSrvs(stage, first, count);
	context->NoteGameSrvs(stage, first, count, views);
}

void NoteGameVertexBuffersOf(HackerContext *context, UINT first, UINT count, ID3D11Buffer *const *buffers, const UINT *strides, const UINT *offsets)
{
	context->NoteGameVertexBuffers(first, count, buffers, strides, offsets);
}

ID3D11DeviceContext1 *BufferTrackingContextOf(HackerContext *context) { return context; }
void ApplyCommandListWritesOf(HackerContext *context, ID3D11CommandList *list) { context->ApplyCommandListWrites(list); }

void ForgetGameBindingsOf(HackerContext *context)
{
	context->ForgetGameBindings();
}
IUnknown* HackerContext::GetBindingProxy()
{
	if (!mBindingProxy) {
		IUnknown *proxy = MakeContextBindingProxy(mRealOrigContext1, this);
		if (proxy && InterlockedCompareExchangePointer((void**)&mBindingProxy, proxy, NULL))
			FreeBindingProxy(proxy);
	}
	return mBindingProxy;
}

HRESULT STDMETHODCALLTYPE HackerContext::QueryInterface(
	/* [in] */ REFIID riid,
	/* [iid_is][out] */ _COM_Outptr_ void __RPC_FAR *__RPC_FAR *ppvObject)
{
	LogDebug("HackerContext::QueryInterface(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(riid).c_str());

	if (ppvObject && IsEqualIID(riid, IID_HackerContext)) {
		// This is a special case - only 3DMigoto itself should know
		// this IID, so this is us checking if it has a HackerContext.
		// There's no need to call through to DX for this one.
		AddRef();
		*ppvObject = this;
		return S_OK;
	}

	HRESULT hr = mOrigContext1->QueryInterface(riid, ppvObject);
	if (FAILED(hr))
	{
		LogDebug("  failed result = %x for %p\n", hr, ppvObject);
		return hr;
	}
	if (IsBindingProxyInterface(riid, true)) {
		// The reference the call took is the stand-in's:
		if (IUnknown *proxy = GetBindingProxy()) {
			*ppvObject = proxy;
			LogDebug("  return binding stand-in %p of %p\n", proxy, mOrigContext1);
			return hr;
		}
		NoteUnwrappedContext(NameFromIID(riid).c_str());
	}

	// To avoid letting the game bypass our hooked object, we need to return the 
	// HackerContext/this in this case.
	if (riid == __uuidof(ID3D11DeviceContext))
	{
		*ppvObject = this;
		LogDebug("  return HackerContext(%s@%p) wrapper of %p\n", type_name(this), this, mOrigContext1);
	}
	else if (riid == __uuidof(ID3D11DeviceContext1))
	{
		if (!G->enable_platform_update) 
		{
			LogInfo("***  returns E_NOINTERFACE as error for ID3D11DeviceContext1 (try allow_platform_update=1 if the game refuses to run).\n");
			*ppvObject = NULL;
			return E_NOINTERFACE;
		}

		// For Batman: TellTale games, they call this to fetch the DeviceContext1.
		// We need to return a hooked version as part of fleshing it out for games like this
		// that require the evil-update to run.

		// In this case, we are already an ID3D11DeviceContext1, so just return self.
		*ppvObject = this;
		LogDebug("  return HackerContext(%s@%p) wrapper of %p\n", type_name(this), this, ppvObject);
	}

	LogDebug("  returns result = %x for %p\n", hr, ppvObject);
	return hr;
}

// -----------------------------------------------------------------------------------------------

// ******************* ID3D11DeviceChild interface

// Returns our subclassed version of the Device.
// But the method signature cannot be altered.
// Since we can't alter what the object has stored, this returns just
// the superclass call.  If the object was created correctly, that should
// be a HackerDevice object.
// The previous version of this call would fetch the HackerDevice from a list
// and thus this new approach may be broken.

STDMETHODIMP_(void) HackerContext::GetDevice(THIS_
	/* [annotation] */
	__out  ID3D11Device **ppDevice)
{
	LogDebug("HackerContext::GetDevice(%s@%p) returns %p\n", type_name(this), this, mHackerDevice);

	// Fix ref counting bug that slowly eats away at the device until we
	// crash. In FC4 this can happen after about 10 minutes, or when
	// running in windowed mode during launch.
	
	// Follow our rule of always calling the original call first to ensure that
	// any side-effects (including ref counting) are activated.
	mOrigContext1->GetDevice(ppDevice);

	// Return our wrapped device though.
	*ppDevice = mHackerDevice;
}

STDMETHODIMP HackerContext::GetPrivateData(THIS_
	/* [annotation] */
	__in  REFGUID guid,
	/* [annotation] */
	__inout  UINT *pDataSize,
	/* [annotation] */
	__out_bcount_opt(*pDataSize)  void *pData)
{
	LogDebug("HackerContext::GetPrivateData(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(guid).c_str());

	HRESULT hr = mOrigContext1->GetPrivateData(guid, pDataSize, pData);
	LogDebug("  returns result = %x, DataSize = %d\n", hr, *pDataSize);

	return hr;
}

STDMETHODIMP HackerContext::SetPrivateData(THIS_
	/* [annotation] */
	__in  REFGUID guid,
	/* [annotation] */
	__in  UINT DataSize,
	/* [annotation] */
	__in_bcount_opt(DataSize)  const void *pData)
{
	LogInfo("HackerContext::SetPrivateData(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(guid).c_str());
	LogInfo("  DataSize = %d\n", DataSize);

	HRESULT hr = mOrigContext1->SetPrivateData(guid, DataSize, pData);
	LogInfo("  returns result = %x\n", hr);

	return hr;
}

STDMETHODIMP HackerContext::SetPrivateDataInterface(THIS_
	/* [annotation] */
	__in  REFGUID guid,
	/* [annotation] */
	__in_opt  const IUnknown *pData)
{
	LogInfo("HackerContext::SetPrivateDataInterface(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(guid).c_str());

	HRESULT hr = mOrigContext1->SetPrivateDataInterface(guid, pData);
	LogInfo("  returns result = %x\n", hr);

	return hr;
}

// -----------------------------------------------------------------------------------------------

// ******************* ID3D11DeviceContext interface

// These first routines all the boilerplate ones that just pass through to the original context.
// They need to be here in order to pass along the calls, since there is no proper object where
// it would normally go to the superclass. 

STDMETHODIMP_(void) HackerContext::VSSetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers) ID3D11Buffer *const *ppConstantBuffers)
{
	mOrigContext1->VSSetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

bool HackerContext::MapDenyCPURead(
	ID3D11Resource *pResource,
	UINT Subresource,
	D3D11_MAP MapType,
	UINT MapFlags,
	D3D11_MAPPED_SUBRESOURCE *pMappedResource)
{
	uint32_t hash;
	TextureOverrideMap::iterator i;

	// Currently only replacing first subresource to simplify map type, and
	// only on read access as it is unclear how to handle a read/write access.
	if (Subresource != 0)
		return false;

	if (!G->any_deny_cpu_read)
		return false;

	EnterCriticalSectionPretty(&G->mCriticalSection);
		hash = GetResourceHash(pResource);
	LeaveCriticalSection(&G->mCriticalSection);

	i = lookup_textureoverride(hash);
	if (i == G->mTextureOverrideMap.end())
		return false;

	return i->second.begin()->deny_cpu_read;
}

void HackerContext::TrackNoOverwrite(ID3D11Resource *resource, D3D11_MAPPED_SUBRESOURCE *mapped)
{
	const uint64_t generation = BufferCacheGeneration(resource);
	ResourceHandleInfo *info = mLastNoOverwriteInfo;
	if (resource != mLastNoOverwriteResource || generation != mLastNoOverwriteGeneration) {
		CriticalSectionGuard(&G->mCriticalSection);
		info = GetBufferHashInfo(resource);
		mLastNoOverwriteResource = info ? resource : nullptr;
		mLastNoOverwriteInfo = info;
		mLastNoOverwriteGeneration = generation;
	}
	if (!info || !info->has_map_data.load(std::memory_order_acquire))
		return;

	CriticalSectionGuard(&G->mCriticalSection);
	if (info->type != D3D11_RESOURCE_DIMENSION_BUFFER ||
			!(info->buffer_desc.BindFlags & (UINT)G->cache_resource_data) || !info->cached_data)
		return;

	// A buffer nobody hashed in the last frames stops being shadowed. A
	// window of two frames tolerates frame_no rising twice per presented frame.
	const size_t size = info->buffer_desc.ByteWidth;
	const unsigned idle_frames = G->frame_no.load(std::memory_order_relaxed) - info->hash_frame.load(std::memory_order_relaxed);
	if (idle_frames > 2 || info->cached_data_block_size != size) {
		info->ClearDataCache();
		return;
	}
	if (!info->map_shadow) {
		info->map_shadow.reset(new (std::nothrow) BufferMapShadow);
		if (info->map_shadow)
			info->map_shadow->bytes.reset(new (std::nothrow) uint8_t[size]);
		if (!info->map_shadow || !info->map_shadow->bytes) {
			info->ClearDataCache();
			return;
		}
		info->map_shadow->original = info->cached_data;
		memcpy(info->map_shadow->bytes.get(), info->cached_data.get(), size);
	}
	mNoOverwriteMaps.push_back({resource, info, mapped->pData, std::move(info->map_shadow)});
	mapped->pData = mNoOverwriteMaps.back().shadow->bytes.get();
}

void HackerContext::TrackAndDivertMap(HRESULT map_hr, ID3D11Resource *pResource,
		UINT Subresource, D3D11_MAP MapType, UINT MapFlags,
		D3D11_MAPPED_SUBRESOURCE *pMappedResource)
{
	// Fast path: when nothing can track or divert this mapping there is
	// nothing to do, and everything below (GetType, GetDesc, hash lookups
	// under the global lock) is pure overhead on a call that games make very
	// frequently. The conditions mirror what the slow path would find:
	// MapTrackResourceHashUpdate() does nothing when not hunting and
	// track_texture_updates != 1, buffer data tracking needs
	// cache_resource_data and MapDenyCPURead() needs a TextureOverride
	// with deny_cpu_read (merely having TextureOverrides, as every mod
	// does, is not enough for it to do anything), and the mip upload
	// tracking needs track_texture_subresources:
	if (G->hunting == HUNTING_MODE_DISABLED
	 && G->track_texture_updates != 1
	 && G->cache_resource_data == DataCacheBindFlags::INVALID
	 && !G->any_deny_cpu_read
	 && !G->track_texture_subresources)
		return;

	D3D11_RESOURCE_DIMENSION dim;
	ID3D11Texture1D *tex1d = NULL;
	ID3D11Texture2D *tex2d = NULL;
	ID3D11Texture3D *tex3d = NULL;
	D3D11_BUFFER_DESC buf_desc = {};
	D3D11_TEXTURE1D_DESC tex1d_desc;
	D3D11_TEXTURE2D_DESC tex2d_desc;
	D3D11_TEXTURE3D_DESC tex3d_desc;
	MappedResourceInfo *map_info = NULL;
	void *replace = NULL;
	bool divertable = false, divert = false, track = false;
	bool write = false, read = false, deny = false;
	bool track_texture_state = false;
	Profiling::State profiling_state;
	Profiling::Spike::Scope spike(Profiling::Spike::MAP);

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	if (FAILED(map_hr) || !pResource || !pMappedResource || !pMappedResource->pData)
		goto out_profile;

	if (MapType == D3D11_MAP_WRITE_NO_OVERWRITE && !Subresource && mImmediateContext) {
		if (G->hunting && G->track_texture_updates != 2)
			MapTrackResourceHashUpdate(pResource, 0, D3D11_RESOURCE_DIMENSION_BUFFER);
		if (G->cache_resource_data != DataCacheBindFlags::INVALID)
			TrackNoOverwrite(pResource, pMappedResource);
		goto out_profile;
	}
	pResource->GetType(&dim);

	switch (MapType) {
		case D3D11_MAP_READ_WRITE:
			read = true;
			// Fall through
		case D3D11_MAP_WRITE_DISCARD:
			divertable = true;
			// Fall through
		case D3D11_MAP_WRITE:
		case D3D11_MAP_WRITE_NO_OVERWRITE:
			write = true;
			divert = track = MapTrackResourceHashUpdate(pResource, Subresource, dim);
			break;

		case D3D11_MAP_READ:
			read = divertable = true;
			divert = deny = MapDenyCPURead(pResource, Subresource, MapType, MapFlags, pMappedResource);
			break;
	}

	if (!mImmediateContext && write && dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
		if (G->cache_resource_data == DataCacheBindFlags::INVALID)
			goto out_profile;
		RecordCommandListBufferWrite(pResource);
		if (MapType != D3D11_MAP_WRITE_DISCARD || Subresource || !DeferredBufferHashesWanted())
			goto out_profile;
		static_cast<ID3D11Buffer*>(pResource)->GetDesc(&buf_desc);
		if (!(buf_desc.BindFlags & (UINT)G->cache_resource_data))
			goto out_profile;
		divert = true;
	} else if (dim == D3D11_RESOURCE_DIMENSION_BUFFER &&
			((divertable && divert) || (write && G->cache_resource_data != DataCacheBindFlags::INVALID))) {
		static_cast<ID3D11Buffer*>(pResource)->GetDesc(&buf_desc);
		if (write && (buf_desc.BindFlags & (UINT)G->cache_resource_data))
			divert = true;
	}

	// Track Texture2D subresource uploads (mips).
	if (G->track_texture_subresources && dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D && write)
	{
		D3D11_TEXTURE2D_DESC textureDesc = {};
		((ID3D11Texture2D*)pResource)->GetDesc(&textureDesc);

		const UINT subresource_count = textureDesc.MipLevels * textureDesc.ArraySize;

		track_texture_state = Subresource < subresource_count;
	}

	if (!track && !divert && !track_texture_state)
		goto out_profile;

	{
		size_t at = FindMappedResource(pResource, Subresource);
		if (at == mMappedResources.size()) {
			mMappedResources.push_back(pResource);
			mMappedResourceInfos.emplace_back();
		}
		map_info = &mMappedResourceInfos[at];
	}
	map_info->mapped_writable = write;
	map_info->subresource = Subresource;
	map_info->map_type = MapType;
	map_info->tracks_texture_subresource = track_texture_state;
	map_info->bind_flags = buf_desc.BindFlags;

	memcpy(&map_info->map, pMappedResource, sizeof(D3D11_MAPPED_SUBRESOURCE));

	if (!divertable || !divert)
		goto out_profile;

	switch (dim) {
		case D3D11_RESOURCE_DIMENSION_BUFFER:
			map_info->size = buf_desc.ByteWidth;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE1D:
			tex1d = (ID3D11Texture1D*)pResource;
			tex1d->GetDesc(&tex1d_desc);
			map_info->size = dxgi_format_size(tex1d_desc.Format) * tex1d_desc.Width;
			map_info->bind_flags = tex1d_desc.BindFlags;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
			tex2d = (ID3D11Texture2D*)pResource;
			tex2d->GetDesc(&tex2d_desc);
			map_info->size = pMappedResource->RowPitch * tex2d_desc.Height;
			map_info->bind_flags = tex2d_desc.BindFlags;
			break;
		case D3D11_RESOURCE_DIMENSION_TEXTURE3D:
			tex3d = (ID3D11Texture3D*)pResource;
			tex3d->GetDesc(&tex3d_desc);
			map_info->size = pMappedResource->DepthPitch * tex3d_desc.Depth;
			map_info->bind_flags = tex3d_desc.BindFlags;
			break;
		default:
			goto out_profile;
	}

	replace = AllocDiverted(map_info->size);
	if (!replace) {
		LogInfo("TrackAndDivertMap out of memory\n");
		goto out_profile;
	}

	if (read && !deny)
		memcpy(replace, pMappedResource->pData, map_info->size);

	map_info->orig_pData = pMappedResource->pData;
	map_info->map.pData = replace;
	pMappedResource->pData = replace;

out_profile:
	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::map_overhead);
}

void UpdateResourceDataCacheFromMap(ID3D11Resource* pResource, void* data, size_t size, bool* deallocate_diverted_memory, bool refresh)
{
	if (!data || !size)
		return;

	EnterCriticalSectionPretty(&G->mCriticalSection);

	ResourceHandleInfo* info = GetBufferHashInfo(pResource);

	if (!info) {
		LeaveCriticalSection(&G->mCriticalSection);
		return;
	}

	//LogInfo("UpdateResourceDataCacheFromMap size=%d, pResource=%p\n", size, pResource);
	// A buffer written over and over, as a constant buffer is for every
	// draw, has its cache written over as well rather than handed a new
	// block for the old one each time. The caller keeps data then:
	if (refresh && info->RefreshDataCache(data, size)) {
		LeaveCriticalSection(&G->mCriticalSection);
		return;
	}
	info->SetDataCache(data, size);

	if (deallocate_diverted_memory)
		*deallocate_diverted_memory = false;

	LeaveCriticalSection(&G->mCriticalSection);

	//LogInfo("Unmap CacheBufferData size=%d, hash=%08lx, data_hash=%08lx, pResource=0x%p\n", size, info->hash, info->cached_data_hash, pResource);
}

#ifdef _M_X64
static bool CanStoreMaskedBytes()
{
	if (!IsProcessorFeaturePresent(PF_AVX512F_INSTRUCTIONS_AVAILABLE))
		return false;
	int features[4];
	__cpuidex(features, 7, 0);
	return (features[1] & (1u << 30)) != 0; // AVX512BW
}

static size_t CommitMappedBlocks(const BufferMapShadow &shadow, size_t size, uint8_t *driver,
		bool update_snapshot, size_t &first_change, size_t &end_change)
{
	size_t i = 0;
	for (; size - i >= 64; i += 64) {
		__m512i before = _mm512_loadu_si512(shadow.original.get() + i);
		__m512i after = _mm512_loadu_si512(shadow.bytes.get() + i);
		__mmask64 changed = _mm512_cmpneq_epi8_mask(before, after);
		if (changed) {
			_mm512_mask_storeu_epi8(driver + i, changed, after);
			if (update_snapshot)
				_mm512_storeu_si512(shadow.original.get() + i, after);
			first_change = min(first_change, i);
			end_change = i + 64;
		}
	}
	return i;
}
#endif

// NO_OVERWRITE also protects in-flight GPU reads within the same cache line.
static void CommitMappedChanges(BufferMapShadow &shadow, size_t size, uint8_t *driver, bool update_snapshot, size_t &first_change, size_t &end_change)
{
	uint8_t *before = shadow.original.get();
	const uint8_t *after = shadow.bytes.get();
	const uint8_t *end = after + size;
#ifdef _M_X64
	static const bool masked_stores = CanStoreMaskedBytes();
	if (masked_stores) {
		const size_t processed = CommitMappedBlocks(shadow, size, driver, update_snapshot, first_change, end_change);
		before += processed;
		after += processed;
	}
#endif
	while (after != end) {
		auto mismatch = std::mismatch(after, end, before);
		if (mismatch.first == end)
			break;
		const uint8_t *first = mismatch.first;
		after = first;
		before = mismatch.second;
		while (after != end && *after != *before) {
			++after;
			++before;
		}
		const size_t count = after - first;
		memcpy(driver + (first - shadow.bytes.get()), first, count);
		if (update_snapshot)
			memcpy(before - count, first, count);
		first_change = min(first_change, size_t(first - shadow.bytes.get()));
		end_change = after - shadow.bytes.get();
	}
}

bool HackerContext::FinishNoOverwrite(ID3D11Resource *resource)
{
	for (size_t i = mNoOverwriteMaps.size(); i--;) {
		NoOverwriteMapping &mapping = mNoOverwriteMaps[i];
		if (mapping.resource != resource)
			continue;
		ResourceHandleInfo *info = mapping.info;
		CriticalSectionGuard(&G->mCriticalSection);
		const bool same = info->cached_data == mapping.shadow->original;
		const bool exclusive = same && info->cached_data.use_count() == 2;
		const size_t size = info->buffer_desc.ByteWidth;
		size_t first = size, end = 0;
		CommitMappedChanges(*mapping.shadow, size, static_cast<uint8_t*>(mapping.driver), exclusive, first, end);
		if (!same) {
			info->ClearDataCache();
		} else {
			if (end && !exclusive)
				info->cached_data = std::move(mapping.shadow->bytes);
			else
				info->map_shadow = std::move(mapping.shadow);
			if (end)
				info->region_hashes_cache->Invalidate(first, end);
		}
		if (i + 1 != mNoOverwriteMaps.size())
			mapping = std::move(mNoOverwriteMaps.back());
		mNoOverwriteMaps.pop_back();
		return true;
	}
	return false;
}

void HackerContext::TrackAndDivertUnmap(ID3D11Resource *pResource, UINT Subresource)
{
	size_t i;
	MappedResourceInfo *map_info = NULL;
	bool deallocate_diverted_memory = true;
	Profiling::State profiling_state;
	Profiling::Spike::Scope spike(Profiling::Spike::MAP);

	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::start(&profiling_state);

	if (!Subresource && !mNoOverwriteMaps.empty() && FinishNoOverwrite(pResource))
		goto out_profile;
	i = FindMappedResource(pResource, Subresource);
	if (i == mMappedResources.size())
		goto out_profile;
	map_info = &mMappedResourceInfos[i];

	if (map_info->mapped_writable && (map_info->bind_flags & (UINT)G->cache_resource_data)) {
		D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
		if (!mImmediateContext)
			pResource->GetType(&dim);
		if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
			if (map_info->orig_pData) {
				DeferredBufferData &data = mDeferredBufferData[pResource];
				if (!data.info || map_info->size > DIVERT_REUSE_MAX ||
						!data.info->RefreshDataCache(map_info->map.pData, map_info->size)) {
					auto info = std::make_unique<ResourceHandleInfo>();
					info->type = dim;
					static_cast<ID3D11Buffer*>(pResource)->GetDesc(&info->buffer_desc);
					info->SetDataCache(map_info->map.pData, map_info->size);
					deallocate_diverted_memory = false;
					data.info = std::move(info);
				}
				data.valid = true;
			}
		} else if (map_info->orig_pData) {
			UpdateResourceDataCacheFromMap(pResource, map_info->map.pData, map_info->size, &deallocate_diverted_memory,
					map_info->size <= DIVERT_REUSE_MAX);
		} else {
			ClearResourceRegionHashCache(pResource);
		}
	}

	if (G->track_texture_updates == 1 && Subresource == 0 && map_info->mapped_writable)
		UpdateResourceHashFromCPU(pResource, map_info->map.pData, map_info->map.RowPitch, map_info->map.DepthPitch, false);

	if (map_info->orig_pData) {
		if (map_info->mapped_writable)
			memcpy(map_info->orig_pData, map_info->map.pData, map_info->size);

		if (deallocate_diverted_memory) {
			FreeDiverted(map_info->map.pData, map_info->size);
		}
	}

	if (map_info->tracks_texture_subresource && map_info->mapped_writable)
		TrackTextureUpload(pResource, map_info->subresource, nullptr, map_info->map_type == D3D11_MAP_WRITE_DISCARD);

	mMappedResources[i] = mMappedResources.back();
	mMappedResources.pop_back();
	mMappedResourceInfos[i] = mMappedResourceInfos.back();
	mMappedResourceInfos.pop_back();

out_profile:
	if (Profiling::mode == Profiling::Mode::SUMMARY)
		Profiling::end(&profiling_state, &Profiling::map_overhead);
}

STDMETHODIMP HackerContext::Map(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pResource,
	/* [annotation] */
	__in  UINT Subresource,
	/* [annotation] */
	__in  D3D11_MAP MapType,
	/* [annotation] */
	__in  UINT MapFlags,
	/* [annotation] */
	__out D3D11_MAPPED_SUBRESOURCE *pMappedResource)
{
	HRESULT hr;

	hr = mOrigContext1->Map(pResource, Subresource, MapType, MapFlags, pMappedResource);
	if (SUCCEEDED(hr) && (MapType == D3D11_MAP_WRITE || MapType == D3D11_MAP_READ_WRITE))
		InvalidateLodBuffer(pResource);

	if (MapType == D3D11_MAP_WRITE_NO_OVERWRITE && !Subresource && mImmediateContext &&
			!G->hunting && Profiling::mode != Profiling::Mode::SUMMARY && !Profiling::Spike::threshold) {
		if (SUCCEEDED(hr) && pResource && pMappedResource && pMappedResource->pData && G->cache_resource_data != DataCacheBindFlags::INVALID)
			TrackNoOverwrite(pResource, pMappedResource);
	} else {
		TrackAndDivertMap(hr, pResource, Subresource, MapType, MapFlags, pMappedResource);
	}

	return hr;
}

STDMETHODIMP_(void) HackerContext::Unmap(THIS_
	/* [annotation] */
	__in ID3D11Resource *pResource,
	/* [annotation] */
	__in  UINT Subresource)
{
	if (Profiling::mode == Profiling::Mode::SUMMARY || Profiling::Spike::threshold ||
			((mNoOverwriteMaps.empty() || Subresource || !FinishNoOverwrite(pResource)) && !mMappedResources.empty()))
		TrackAndDivertUnmap(pResource, Subresource);
	mOrigContext1->Unmap(pResource, Subresource);
}

STDMETHODIMP_(void) HackerContext::PSSetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers) ID3D11Buffer *const *ppConstantBuffers)
{
	 mOrigContext1->PSSetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::IASetInputLayout(THIS_
	/* [annotation] */
	__in_opt ID3D11InputLayout *pInputLayout)
{
	LogDebug("HackerContext::IASetInputLayout(%s@%p) called pInputLayout=%p\n", type_name(this), this, pInputLayout);

	mCurrentInputLayout = static_cast<HackerInputLayout*>(pInputLayout);

	mOrigContext1->IASetInputLayout(mCurrentInputLayout ? mCurrentInputLayout->GetOrigInputLayout() : nullptr);
}

STDMETHODIMP_(void) HackerContext::IASetVertexBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers)  ID3D11Buffer *const *ppVertexBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers)  const UINT *pStrides,
	/* [annotation] */
	__in_ecount(NumBuffers)  const UINT *pOffsets)
{
	 mOrigContext1->IASetVertexBuffers(StartSlot, NumBuffers, ppVertexBuffers, pStrides, pOffsets);
	 NoteGameVertexBuffers(StartSlot, NumBuffers, ppVertexBuffers, pStrides, pOffsets);

	 // Register hashes of vertex buffers for browsing in Shader Hunting Mode.
	 if (G->hunting == HUNTING_MODE_ENABLED) {
		 EnterCriticalSectionPretty(&G->mCriticalSection);
		 for (UINT i = StartSlot; (i < StartSlot + NumBuffers) && (i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT); i++) {
			 UINT idx = i - StartSlot;
			 if (ppVertexBuffers && ppVertexBuffers[idx]) {
				 mCurrentVertexBuffers[i] = GetResourceHash(ppVertexBuffers[idx]);
				 // When hunting, save this hash as a visited vertex buffer to cycle through.
				 RegisterVisitedVertexBufferNoLock(mCurrentVertexBuffers[i], i);
			 } else {
				 mCurrentVertexBuffers[i] = 0;
			 }
		 }
		 LeaveCriticalSection(&G->mCriticalSection);
	 }

	 // Store raw binding for current vertex buffers. Usage:
	 // 1. For vertex buffer region hashes support in Shader Hunting Mode (to calculate region hash in BeforeDraw, with its draw context).
	 if (G->track_region_hashes) {
		 for (UINT i = StartSlot; (i < StartSlot + NumBuffers) && (i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT); i++) {
			UINT idx = i - StartSlot;
			if (ppVertexBuffers && ppVertexBuffers[idx]) {
				mCurrentVertexBuffersBindings[i].buffer = ppVertexBuffers[idx];
				mCurrentVertexBuffersBindings[i].offset = pOffsets ? pOffsets[idx] : 0;
				mCurrentVertexBuffersBindings[i].stride = pStrides ? pStrides[idx] : 0;
			} else {
				mCurrentVertexBuffersBindings[i] = {};
			}
		 }
	 }
}

STDMETHODIMP_(void) HackerContext::GSSetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers) ID3D11Buffer *const *ppConstantBuffers)
{
	 mOrigContext1->GSSetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::GSSetShader(THIS_
	/* [annotation] */
	__in_opt ID3D11GeometryShader *pShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances) ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances)
{
	SetShader<ID3D11GeometryShader, &ID3D11DeviceContext::GSSetShader>
		(pShader, ppClassInstances, NumClassInstances,
		 &G->mVisitedGeometryShaders,
		 G->mSelectedGeometryShader,
		 &mCurrentGeometryShader,
		 mCurrentGeometryShaderHandle,
		 &mGeometryShaderDeferredPending);
}

STDMETHODIMP_(void) HackerContext::IASetPrimitiveTopology(THIS_
	/* [annotation] */
	__in D3D11_PRIMITIVE_TOPOLOGY Topology)
{
	 mOrigContext1->IASetPrimitiveTopology(Topology);
}

STDMETHODIMP_(void) HackerContext::VSSetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__in_ecount(NumSamplers) ID3D11SamplerState *const *ppSamplers)
{
	 mOrigContext1->VSSetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::PSSetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__in_ecount(NumSamplers) ID3D11SamplerState *const *ppSamplers)
{
	mOrigContext1->PSSetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::Begin(THIS_
	/* [annotation] */
	__in  ID3D11Asynchronous *pAsync)
{
	mOrigContext1->Begin(pAsync);
}

STDMETHODIMP_(void) HackerContext::End(THIS_
	/* [annotation] */
	__in  ID3D11Asynchronous *pAsync)
{
	 mOrigContext1->End(pAsync);
}

STDMETHODIMP HackerContext::GetData(THIS_
	/* [annotation] */
	__in  ID3D11Asynchronous *pAsync,
	/* [annotation] */
	__out_bcount_opt(DataSize)  void *pData,
	/* [annotation] */
	__in  UINT DataSize,
	/* [annotation] */
	__in  UINT GetDataFlags)
{
	return mOrigContext1->GetData(pAsync, pData, DataSize, GetDataFlags);
}

STDMETHODIMP_(void) HackerContext::SetPredication(THIS_
	/* [annotation] */
	__in_opt ID3D11Predicate *pPredicate,
	/* [annotation] */
	__in  BOOL PredicateValue)
{
	return mOrigContext1->SetPredication(pPredicate, PredicateValue);
}

STDMETHODIMP_(void) HackerContext::GSSetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__in_ecount(NumViews) ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	ForgetCommandListSrvs(3, StartSlot, NumViews);
	SetShaderResources<&ID3D11DeviceContext::GSSetShaderResources>(3, StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::GSSetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__in_ecount(NumSamplers) ID3D11SamplerState *const *ppSamplers)
{
	 mOrigContext1->GSSetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::OMSetBlendState(THIS_
	/* [annotation] */
	__in_opt  ID3D11BlendState *pBlendState,
	/* [annotation] */
	__in_opt  const FLOAT BlendFactor[4],
	/* [annotation] */
	__in  UINT SampleMask)
{
	 mOrigContext1->OMSetBlendState(pBlendState, BlendFactor, SampleMask);
}

STDMETHODIMP_(void) HackerContext::OMSetDepthStencilState(THIS_
	/* [annotation] */
	__in_opt  ID3D11DepthStencilState *pDepthStencilState,
	/* [annotation] */
	__in  UINT StencilRef)
{
	 mOrigContext1->OMSetDepthStencilState(pDepthStencilState, StencilRef);
}

STDMETHODIMP_(void) HackerContext::SOSetTargets(THIS_
	/* [annotation] */
	__in_range(0, D3D11_SO_BUFFER_SLOT_COUNT)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount_opt(NumBuffers)  ID3D11Buffer *const *ppSOTargets,
	/* [annotation] */
	__in_ecount_opt(NumBuffers)  const UINT *pOffsets)
{
	mOrigContext1->SOSetTargets(NumBuffers, ppSOTargets, pOffsets);
	lod_target = NumBuffers == 1 && ppSOTargets && pOffsets && !pOffsets[0] ? ppSOTargets[0] : nullptr;
	if (ppSOTargets)
		for (UINT i = 0; i < NumBuffers; ++i)
			InvalidateLodBuffer(ppSOTargets[i]);
}

bool HackerContext::BeforeDispatch(DispatchContext *context)
{
	Profiling::Spike::Scope dispatch_timing(Profiling::Spike::DISPATCH_PRE);
	dispatch_number++;

	if (mShaderResourceViewCacheCount && mShaderResourceViewCacheFrame != G->frame_no)
		ExpireShaderResourceViews();

	if (G->hunting == HUNTING_MODE_ENABLED) {
		if (G->DumpUsage)
			RecordComputeShaderStats();

		if (mCurrentComputeShader == G->mSelectedComputeShader) {
			if (G->marking_mode == MarkingMode::SKIP)
				return false;
		}
	}

	if (!G->fix_enabled) {
		GuardShaderResources(true);
		return true;
	}

	if (ShaderRecords::pending.load(std::memory_order_acquire) && !IsDx12ShimContext())
		ShaderRecords::LinkCommands();
	DeferredShaderReplacementBeforeDispatch();

	// Override settings?
	if (!G->mShaderOverrideMap.empty()) {
		ShaderOverride *shader_override;

		shader_override = LookupShaderOverride(mCurrentComputeShader);
		if (shader_override) {
			if (desktop_channel_enabled && !shader_override->desktop_ini_ids.empty()) {
				for (uint32_t ini_id : shader_override->desktop_ini_ids)
					DesktopChannelRecordIniHit(ini_id);
				if (shader_override->desktop_ini_ids.size() >= 2 && !shader_override->allow_duplicate_hashes) {
					DesktopChannelRecordConflict(DesktopProtocol::OVERRIDE_SHADER, shader_override->desktop_hash,
						shader_override->desktop_ini_ids.data(), shader_override->desktop_ini_ids.size());
				}
			}
			context->post_commands = &shader_override->post_command_list;
			// XXX: Not using ProcessShaderOverride() as a
			// lot of it's logic doesn't really apply to
			// compute shaders. The main thing we care
			// about is the command list, so just run that:
			RunCommandListInScope(mHackerDevice, this, &shader_override->command_list, &context->call_info, false);
			FlushSlotCache(this);
			if (!context->call_info.skip)
				GuardShaderResources(true);
			return !context->call_info.skip;
		}
	}

	GuardShaderResources(true);
	return true;
}

void HackerContext::AfterDispatch(DispatchContext *context)
{
	if (GpuWatch::enabled && !context->call_info.skip) {
		const UINT64 hashes[5] = { mCurrentComputeShader };
		GpuWatch::mark_call(mOrigContext1, context->call_info, hashes);
	}

	if (context->post_commands)
		RunCommandListInScope(mHackerDevice, this, context->post_commands, &context->call_info, true);

	EndSlotCacheScope(this);
}

STDMETHODIMP_(void) HackerContext::Dispatch(THIS_
	/* [annotation] */
	__in  UINT ThreadGroupCountX,
	/* [annotation] */
	__in  UINT ThreadGroupCountY,
	/* [annotation] */
	__in  UINT ThreadGroupCountZ)
{
	DispatchContext context{ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ};

	const bool ran = BeforeDispatch(&context);
	if (G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Outcome(ran ? "issued" : "skipped");
	if (ran)
		mOrigContext1->Dispatch(ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
	else
		Profiling::skipped_draw_calls++;

	AfterDispatch(&context);
}

STDMETHODIMP_(void) HackerContext::DispatchIndirect(THIS_
	/* [annotation] */
	__in  ID3D11Buffer *pBufferForArgs,
	/* [annotation] */
	__in  UINT AlignedByteOffsetForArgs)
{
	DispatchContext context{&pBufferForArgs, AlignedByteOffsetForArgs};

	const bool ran = BeforeDispatch(&context);
	if (G->analyse_frame && DesktopAnalysis::commands)
		DesktopAnalysis::commands->Outcome(ran ? "issued" : "skipped");
	if (ran)
		mOrigContext1->DispatchIndirect(pBufferForArgs, AlignedByteOffsetForArgs);
	else
		Profiling::skipped_draw_calls++;

	AfterDispatch(&context);
}

STDMETHODIMP_(void) HackerContext::RSSetState(THIS_
	/* [annotation] */
	__in_opt  ID3D11RasterizerState *pRasterizerState)
{
	 mOrigContext1->RSSetState(pRasterizerState);
}

STDMETHODIMP_(void) HackerContext::RSSetViewports(THIS_
	/* [annotation] */
	__in_range(0, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)  UINT NumViewports,
	/* [annotation] */
	__in_ecount_opt(NumViewports)  const D3D11_VIEWPORT *pViewports)
{
	 mOrigContext1->RSSetViewports(NumViewports, pViewports);
}

STDMETHODIMP_(void) HackerContext::RSSetScissorRects(THIS_
	/* [annotation] */
	__in_range(0, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)  UINT NumRects,
	/* [annotation] */
	__in_ecount_opt(NumRects)  const D3D11_RECT *pRects)
{
	 mOrigContext1->RSSetScissorRects(NumRects, pRects);
}

/*
 * Used for CryEngine games like Lichdom that copy a 2D rectangle from the
 * colour render target to a texture as an input for transparent refraction
 * effects. Expands the rectange to the full width.
 */
bool HackerContext::ExpandRegionCopy(ID3D11Resource *pDstResource, UINT DstX,
		UINT DstY, ID3D11Resource *pSrcResource, const D3D11_BOX *pSrcBox,
		UINT *replaceDstX, D3D11_BOX *replaceBox)
{
	ID3D11Texture2D *srcTex = (ID3D11Texture2D*)pSrcResource;
	ID3D11Texture2D *dstTex = (ID3D11Texture2D*)pDstResource;
	D3D11_TEXTURE2D_DESC srcDesc, dstDesc;
	D3D11_RESOURCE_DIMENSION srcDim, dstDim;
	uint32_t srcHash, dstHash;
	TextureOverrideMap::iterator i;

	// Fast path: resolving the hash below costs two GetType/GetDesc pairs,
	// a trip through the global lock and two resource map lookups on every
	// single copy. None of that is needed when no TextureOverride asked for
	// this behaviour, which is the normal case:
	if (!G->any_expand_region_copy)
		return false;

	if (!pSrcResource || !pDstResource || !pSrcBox)
		return false;

	pSrcResource->GetType(&srcDim);
	pDstResource->GetType(&dstDim);
	if (srcDim != dstDim || srcDim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
		return false;

	srcTex->GetDesc(&srcDesc);
	dstTex->GetDesc(&dstDesc);
	EnterCriticalSectionPretty(&G->mCriticalSection);
		srcHash = GetResourceHash(srcTex);
		dstHash = GetResourceHash(dstTex);
	LeaveCriticalSection(&G->mCriticalSection);

	LogDebug("CopySubresourceRegion %08lx (%u:%u x %u:%u / %u x %u) -> %08lx (%u x %u / %u x %u)\n",
			srcHash, pSrcBox->left, pSrcBox->right, pSrcBox->top, pSrcBox->bottom, srcDesc.Width, srcDesc.Height, 
			dstHash, DstX, DstY, dstDesc.Width, dstDesc.Height);

	i = lookup_textureoverride(dstHash);
	if (i == G->mTextureOverrideMap.end())
		return false;

	if (!i->second.begin()->expand_region_copy)
		return false;

	memcpy(replaceBox, pSrcBox, sizeof(D3D11_BOX));
	*replaceDstX = 0;
	replaceBox->left = 0;
	replaceBox->right = dstDesc.Width;

	return true;
}

static bool IsEmptyDstBox(const D3D11_BOX* box)
{
	return box && (box->left >= box->right || box->top >= box->bottom || box->front >= box->back);
}

// GPU writes outside the updated range aren't reflected in the CPU snapshot.
static bool HasCpuOnlyBufferSnapshot(const ResourceHandleInfo *info)
{
	return info && info->cached_data && info->cached_data_size == info->buffer_desc.ByteWidth
		&& !(info->buffer_desc.BindFlags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_RENDER_TARGET));
}

void HackerContext::UpdateBufferCache(ID3D11Resource *dst, const D3D11_BOX *box, const void *src, UINT flags)
{
	if (!box || !mImmediateContext || (flags & D3D11_COPY_DISCARD)) {
		InvalidateBufferWrite(dst);
		return;
	}
	InvalidateLodBuffer(dst);
	if (G->cache_resource_data == DataCacheBindFlags::INVALID)
		return;
	D3D11_RESOURCE_DIMENSION dimension;
	dst->GetType(&dimension);
	if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
		return;

	CriticalSectionGuard(&G->mCriticalSection);
	auto *info = GetBufferHashInfo(dst);
	if (!info || !info->cached_data_size)
		return;

	if (!HasCpuOnlyBufferSnapshot(info) || box->right > info->cached_data_size
			|| box->right - box->left == info->cached_data_size
			|| (info->buffer_desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) {
		info->ClearDataCache();
		return;
	}
	info->SetDataCacheRegion(src, box->right - box->left, box->left);
}

void HackerContext::CopyBufferCache(ID3D11Resource *src, ID3D11Resource *dst, UINT offset, const D3D11_BOX *box, UINT flags)
{
	if (IsEmptyDstBox(box))
		return;
	if (!mImmediateContext || (flags & D3D11_COPY_DISCARD)) {
		InvalidateBufferWrite(dst);
		return;
	}
	InvalidateLodBuffer(dst);
	if (G->cache_resource_data == DataCacheBindFlags::INVALID)
		return;
	D3D11_RESOURCE_DIMENSION dimension;
	dst->GetType(&dimension);
	if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
		return;
	CriticalSectionGuard(&G->mCriticalSection);
	auto *target = GetBufferHashInfo(dst);
	if (!target || !target->cached_data_size)
		return;
	auto *source = HasCpuOnlyBufferSnapshot(target) ? GetBufferHashInfo(src) : nullptr;
	if (!HasCpuOnlyBufferSnapshot(source)) {
		target->ClearDataCache();
		return;
	}
	const UINT first = box ? box->left : 0;
	const UINT end = box ? box->right : source->buffer_desc.ByteWidth;
	const UINT bytes = end - first;
	if (end > source->cached_data_size || offset > target->cached_data_size || bytes > target->cached_data_size - offset) {
		target->ClearDataCache();
		return;
	}

	target->SetDataCacheRegion(source->GetCachedData(first, bytes) + first, bytes, offset);
}

STDMETHODIMP_(void) HackerContext::CopySubresourceRegion(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pDstResource,
	/* [annotation] */
	__in  UINT DstSubresource,
	/* [annotation] */
	__in  UINT DstX,
	/* [annotation] */
	__in  UINT DstY,
	/* [annotation] */
	__in  UINT DstZ,
	/* [annotation] */
	__in  ID3D11Resource *pSrcResource,
	/* [annotation] */
	__in  UINT SrcSubresource,
	/* [annotation] */
	__in_opt  const D3D11_BOX *pSrcBox)
{
	D3D11_BOX replaceSrcBox;
	UINT replaceDstX = DstX;

	if (G->hunting && G->track_texture_updates != 2) { // Any hunting mode - want to catch hash contamination even while soft disabled
		MarkResourceHashContaminated(pDstResource, DstSubresource, pSrcResource, SrcSubresource, 'S', DstX, DstY, DstZ, pSrcBox);
	}

	if (ExpandRegionCopy(pDstResource, DstX, DstY, pSrcResource, pSrcBox, &replaceDstX, &replaceSrcBox))
		pSrcBox = &replaceSrcBox;

	 mOrigContext1->CopySubresourceRegion(pDstResource, DstSubresource, replaceDstX, DstY, DstZ,
		pSrcResource, SrcSubresource, pSrcBox);

	 // Track actual destination subresource modifications.
	 UpdateTextureSubresourceStateFromCopy(pDstResource, DstSubresource, replaceDstX, DstY, DstZ, pSrcResource, SrcSubresource, pSrcBox);

	// We only update the destination resource hash when the entire
	// subresource 0 is updated and pSrcBox is NULL. We could check if the
	// pSrcBox fills the entire resource, but if the game is using pSrcBox
	// it stands to reason that it won't always fill the entire resource
	// and the hashes might be less predictable. Possibly something to
	// enable as an option in the future if there is a proven need.
	if (G->track_texture_updates == 1 && DstSubresource == 0 && DstX == 0 && DstY == 0 && DstZ == 0 && pSrcBox == NULL)
		PropagateResourceHash(pDstResource, pSrcResource);

	CopyBufferCache(pSrcResource, pDstResource, replaceDstX, pSrcBox, 0);
}

STDMETHODIMP_(void) HackerContext::CopyResource(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pDstResource,
	/* [annotation] */
	__in  ID3D11Resource *pSrcResource)
{
	if (G->hunting && G->track_texture_updates != 2) { // Any hunting mode - want to catch hash contamination even while soft disabled
		MarkResourceHashContaminated(pDstResource, 0, pSrcResource, 0, 'C', 0, 0, 0, NULL);
	}

	InvalidateBufferWrite(pDstResource);

	TextureOverrideMatches matches;
	// The lookup below takes the global lock and walks the resource's cached
	// candidate list, and its only purpose here is to find an
	// override_byte_width, so skip it when no TextureOverride sets one:
	if (G->any_override_byte_width)
		find_texture_overrides_for_resource(pDstResource, &matches, NULL);

	if (!matches.empty()) {
		// Use CopySubresourceRegion when copying to resized buffer
		// Otherwise CopyResource fails on buffers size mismatch

		TextureOverride* textureOverride = NULL;
		int override_byte_width = -1;

		for (unsigned i = 0; i < matches.size(); i++) {
			textureOverride = matches[i];
			if (textureOverride->override_byte_width > override_byte_width) {
				override_byte_width = textureOverride->override_byte_width;
			}
		}

		if (override_byte_width != -1) {
			mOrigContext1->CopySubresourceRegion(
				pDstResource,           // pDstResource
				0,                      // DstSubresource (0 for buffers)
				0,                      // DstX (byte offset into destination buffer)
				0, 0,                   // DstY, DstZ (must be 0 for buffer)
				pSrcResource,           // pSrcResource
				0,                      // SrcSubresource (0 for buffers)
				NULL                    // pSrcBox (can be NULL to copy whole buffer)
			);

			if (G->track_texture_updates == 1)
				PropagateResourceHash(pDstResource, pSrcResource);

			return;
		}
	}
	
	mOrigContext1->CopyResource(pDstResource, pSrcResource);

	// Propagate subresource initialization state.
	UpdateTextureResourceStateFromCopy(pDstResource, pSrcResource);

	if (G->track_texture_updates == 1)
		PropagateResourceHash(pDstResource, pSrcResource);
}

STDMETHODIMP_(void) HackerContext::UpdateSubresource(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pDstResource,
	/* [annotation] */
	__in  UINT DstSubresource,
	/* [annotation] */
	__in_opt  const D3D11_BOX *pDstBox,
	/* [annotation] */
	__in  const void *pSrcData,
	/* [annotation] */
	__in  UINT SrcRowPitch,
	/* [annotation] */
	__in  UINT SrcDepthPitch)
{
	if (G->hunting && G->track_texture_updates != 2) { // Any hunting mode - want to catch hash contamination even while soft disabled
		MarkResourceHashContaminated(pDstResource, DstSubresource, NULL, 0, 'U', 0, 0, 0, NULL);
	}

	const bool writes = pSrcData && !IsEmptyDstBox(pDstBox);
	if (writes)
		UpdateBufferCache(pDstResource, pDstBox, pSrcData, 0);

	 mOrigContext1->UpdateSubresource(pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch,
		SrcDepthPitch);

	if (writes)
		TrackTextureUpload(pDstResource, DstSubresource, pDstBox, false);

	// We only update the destination resource hash when the entire
	// subresource 0 is updated and pDstBox is NULL. We could check if the
	// pDstBox fills the entire resource, but if the game is using pDstBox
	// it stands to reason that it won't always fill the entire resource
	// and the hashes might be less predictable. Possibly something to
	// enable as an option in the future if there is a proven need.
	if (G->track_texture_updates == 1 && DstSubresource == 0 && pDstBox == NULL)
		UpdateResourceHashFromCPU(pDstResource, pSrcData, SrcRowPitch, SrcDepthPitch, true);
}

STDMETHODIMP_(void) HackerContext::CopyStructureCount(THIS_
	/* [annotation] */
	__in  ID3D11Buffer *pDstBuffer,
	/* [annotation] */
	__in  UINT DstAlignedByteOffset,
	/* [annotation] */
	__in  ID3D11UnorderedAccessView *pSrcView)
{
	mOrigContext1->CopyStructureCount(pDstBuffer, DstAlignedByteOffset, pSrcView);
	InvalidateBufferWrite(pDstBuffer);
}

STDMETHODIMP_(void) HackerContext::ClearUnorderedAccessViewUint(THIS_
	/* [annotation] */
	__in  ID3D11UnorderedAccessView *pUnorderedAccessView,
	/* [annotation] */
	__in  const UINT Values[4])
{
	RunViewCommandList(mHackerDevice, this, &G->clear_uav_uint_command_list, pUnorderedAccessView, false);
	mOrigContext1->ClearUnorderedAccessViewUint(pUnorderedAccessView, Values);
	InvalidateViewWrite(pUnorderedAccessView);
	RunViewCommandList(mHackerDevice, this, &G->post_clear_uav_uint_command_list, pUnorderedAccessView, true);
}

STDMETHODIMP_(void) HackerContext::ClearUnorderedAccessViewFloat(THIS_
	/* [annotation] */
	__in  ID3D11UnorderedAccessView *pUnorderedAccessView,
	/* [annotation] */
	__in  const FLOAT Values[4])
{
	RunViewCommandList(mHackerDevice, this, &G->clear_uav_float_command_list, pUnorderedAccessView, false);
	mOrigContext1->ClearUnorderedAccessViewFloat(pUnorderedAccessView, Values);
	InvalidateViewWrite(pUnorderedAccessView);
	RunViewCommandList(mHackerDevice, this, &G->post_clear_uav_float_command_list, pUnorderedAccessView, true);
}

STDMETHODIMP_(void) HackerContext::ClearDepthStencilView(THIS_
	/* [annotation] */
	__in  ID3D11DepthStencilView *pDepthStencilView,
	/* [annotation] */
	__in  UINT ClearFlags,
	/* [annotation] */
	__in  FLOAT Depth,
	/* [annotation] */
	__in  UINT8 Stencil)
{
	RunViewCommandList(mHackerDevice, this, &G->clear_dsv_command_list, pDepthStencilView, false);
	mOrigContext1->ClearDepthStencilView(pDepthStencilView, ClearFlags, Depth, Stencil);
	RunViewCommandList(mHackerDevice, this, &G->post_clear_dsv_command_list, pDepthStencilView, true);
}

STDMETHODIMP_(void) HackerContext::GenerateMips(THIS_
	/* [annotation] */
	__in  ID3D11ShaderResourceView *pShaderResourceView)
{
	 mOrigContext1->GenerateMips(pShaderResourceView);
	 UpdateTextureGenerateMipsState(pShaderResourceView);
}

STDMETHODIMP_(void) HackerContext::SetResourceMinLOD(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pResource,
	FLOAT MinLOD)
{
	 mOrigContext1->SetResourceMinLOD(pResource, MinLOD);
}

STDMETHODIMP_(FLOAT) HackerContext::GetResourceMinLOD(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pResource)
{
	FLOAT ret = mOrigContext1->GetResourceMinLOD(pResource);

	return ret;
}

STDMETHODIMP_(void) HackerContext::ResolveSubresource(THIS_
	/* [annotation] */
	__in  ID3D11Resource *pDstResource,
	/* [annotation] */
	__in  UINT DstSubresource,
	/* [annotation] */
	__in  ID3D11Resource *pSrcResource,
	/* [annotation] */
	__in  UINT SrcSubresource,
	/* [annotation] */
	__in  DXGI_FORMAT Format)
{
	 mOrigContext1->ResolveSubresource(pDstResource, DstSubresource, pSrcResource, SrcSubresource,
		Format);

	 UpdateTextureSubresourceStateFromResolve(pDstResource, DstSubresource, pSrcResource, SrcSubresource);
}

namespace {
constexpr GUID deferred_writes_guid = {0x3c68b8ba, 0x137a, 0x489d, {0xa7,0x0e,0xb3,0x48,0x2c,0xe5,0x03,0x77}};

struct DeferredWrites : Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown> {
	bool tracks_lod_buffers = LodSnapshots::buffer_epoch() != 0;
	LodBatch lod;
	std::vector<Microsoft::WRL::ComPtr<ID3D11Resource>> buffers;
	std::vector<DeferredTextureWrite> textures;
};
}

void HackerContext::RecordCommandListBufferWrite(ID3D11Resource *resource)
{
	if (auto found = mDeferredBufferData.find(resource); found != mDeferredBufferData.end())
		found->second.valid = false;
	if (!resource || mUntrackedDeferredWrites)
		return;
	if (!mDeferredBufferWrites.empty() && mDeferredBufferWrites.back().Get() == resource)
		return;
	D3D11_RESOURCE_DIMENSION type;
	resource->GetType(&type);
	if (type != D3D11_RESOURCE_DIMENSION_BUFFER)
		return;
	if (mDeferredWriteSet.insert(resource).second)
		mDeferredBufferWrites.emplace_back(resource);
}

ResourceHandleInfo *HackerContext::GetDeferredBufferData(ID3D11Resource *resource) const
{
	auto found = mDeferredBufferData.find(resource);
	return found != mDeferredBufferData.end() && found->second.valid ? found->second.info.get() : nullptr;
}

bool HackerContext::DeferredResourceWritten(ID3D11Resource *resource) const
{
	return mUntrackedDeferredWrites || mDeferredWriteSet.contains(resource);
}

void HackerContext::InvalidateLodBuffer(ID3D11Resource *resource)
{
	if (!resource || !LodSnapshots::buffer_epoch())
		return;
	auto *info = GetResourceHandleInfo(resource);
	if (!info || info->type != D3D11_RESOURCE_DIMENSION_BUFFER ||
	    !(info->buffer_desc.BindFlags & (D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER)))
		return;
	if (!mImmediateContext) {
		RecordCommandListBufferWrite(resource);
		return;
	}
	info->lod_buffer_epoch = 0;
	if (!lod_outputs.empty())
		if (auto it = lod_outputs.find(static_cast<ID3D11Buffer *>(resource)); it != lod_outputs.end())
			it->second.count = 0;
}

void HackerContext::InvalidateLodUavs(UINT count, ID3D11UnorderedAccessView *const *views)
{
	if (!views || count == D3D11_KEEP_UNORDERED_ACCESS_VIEWS || !LodSnapshots::buffer_epoch())
		return;
	for (UINT i = 0; i < count; ++i) {
		if (!views[i])
			continue;
		Microsoft::WRL::ComPtr<ID3D11Resource> resource;
		views[i]->GetResource(&resource);
		InvalidateLodBuffer(resource.Get());
	}
}

void HackerContext::InvalidateBufferWrite(ID3D11Resource *resource)
{
	if (!mImmediateContext && G->cache_resource_data != DataCacheBindFlags::INVALID) {
		RecordCommandListBufferWrite(resource);
		return;
	}
	InvalidateLodBuffer(resource);
	if (!resource || G->cache_resource_data == DataCacheBindFlags::INVALID)
		return;
	D3D11_RESOURCE_DIMENSION type;
	resource->GetType(&type);
	if (type == D3D11_RESOURCE_DIMENSION_BUFFER)
		ClearResourceRegionHashCache(resource);
}

void HackerContext::ApplyCommandListWrites(ID3D11CommandList *list)
{
	const bool track = G->cache_resource_data != DataCacheBindFlags::INVALID || G->track_texture_subresources;
	if (!list || (!track && !G->lod_program))
		return;
	Microsoft::WRL::ComPtr<IUnknown> data;
	UINT size = sizeof(IUnknown*);
	if (FAILED(list->GetPrivateData(deferred_writes_guid, &size, data.GetAddressOf())) || !data) {
		if (mImmediateContext && LodSnapshots::buffer_epoch())
			LodSnapshots::invalidate_buffers();
		if (!track)
			return;
		if (mImmediateContext)
			InvalidateUntrackedCommandList();
		else {
			mUntrackedDeferredWrites = true;
			mDeferredBufferData.clear();
		}
		return;
	}
	const auto &writes = *static_cast<DeferredWrites*>(data.Get());
	if (mImmediateContext && LodSnapshots::buffer_epoch() && !writes.tracks_lod_buffers)
		LodSnapshots::invalidate_buffers();
	if (mImmediateContext && G->lod_program && !writes.lod.truncated && !writes.lod.entries.empty())
		G->lod_program->submit(writes.lod.entries, uintptr_t(mHackerDevice), G->frame_no);
	for (const auto &resource : writes.buffers)
		InvalidateBufferWrite(resource.Get());
	ApplyTextureWrites(writes.textures);
}

STDMETHODIMP_(void) HackerContext::ExecuteCommandList(THIS_
	/* [annotation] */
	__in  ID3D11CommandList *pCommandList,
	BOOL RestoreContextState)
{
	if (!G->deferred_contexts_enabled)
		return;

	mOrigContext1->ExecuteCommandList(pCommandList, RestoreContextState);
	lod_outputs.clear();
	lod_output_bytes = 0;
	ApplyCommandListWrites(pCommandList);
	ForgetDrawOutputViews();
	ForgetGameBindings();
	if (GpuWatch::enabled)
		GpuWatch::mark_command_list(mOrigContext1);

	if (!RestoreContextState) {
		ResetTrackedPipelineState();
		// This is equivalent to calling ClearState() afterwards, so we
		// need to rebind the 3DMigoto resources now. See also
		// FinishCommandList's RestoreDeferredContextState:
		Bind3DMigotoResources();
	}
}

STDMETHODIMP_(void) HackerContext::HSSetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__in_ecount(NumViews)  ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	ForgetCommandListSrvs(1, StartSlot, NumViews);
	SetShaderResources<&ID3D11DeviceContext::HSSetShaderResources>(1, StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::HSSetShader(THIS_
	/* [annotation] */
	__in_opt  ID3D11HullShader *pHullShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances)  ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances)
{
	SetShader<ID3D11HullShader, &ID3D11DeviceContext::HSSetShader>
		(pHullShader, ppClassInstances, NumClassInstances,
		 &G->mVisitedHullShaders,
		 G->mSelectedHullShader,
		 &mCurrentHullShader,
		 mCurrentHullShaderHandle,
		 &mHullShaderDeferredPending);
}

STDMETHODIMP_(void) HackerContext::HSSetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__in_ecount(NumSamplers)  ID3D11SamplerState *const *ppSamplers)
{
	 mOrigContext1->HSSetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::HSSetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers)
{
	 mOrigContext1->HSSetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::DSSetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__in_ecount(NumViews)  ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	ForgetCommandListSrvs(2, StartSlot, NumViews);
	SetShaderResources<&ID3D11DeviceContext::DSSetShaderResources>(2, StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::DSSetShader(THIS_
	/* [annotation] */
	__in_opt  ID3D11DomainShader *pDomainShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances)  ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances)
{
	SetShader<ID3D11DomainShader, &ID3D11DeviceContext::DSSetShader>
		(pDomainShader, ppClassInstances, NumClassInstances,
		 &G->mVisitedDomainShaders,
		 G->mSelectedDomainShader,
		 &mCurrentDomainShader,
		 mCurrentDomainShaderHandle,
		 &mDomainShaderDeferredPending);
}

STDMETHODIMP_(void) HackerContext::DSSetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__in_ecount(NumSamplers)  ID3D11SamplerState *const *ppSamplers)
{
	 mOrigContext1->DSSetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::DSSetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers)
{
	 mOrigContext1->DSSetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::CSSetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__in_ecount(NumViews)  ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	ForgetCommandListSrvs(5, StartSlot, NumViews);
	SetShaderResources<&ID3D11DeviceContext::CSSetShaderResources>(5, StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::CSSetUnorderedAccessViews(THIS_
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - StartSlot)  UINT NumUAVs,
	/* [annotation] */
	__in_ecount(NumUAVs)  ID3D11UnorderedAccessView *const *ppUnorderedAccessViews,
	/* [annotation] */
	__in_ecount(NumUAVs)  const UINT *pUAVInitialCounts)
{
	InvalidateLodUavs(NumUAVs, ppUnorderedAccessViews);
	mOrigContext1->CSSetUnorderedAccessViews(StartSlot, NumUAVs, ppUnorderedAccessViews, pUAVInitialCounts);
}


// C++ function template of common code shared by all XXSetShader functions:
template <class ID3D11Shader,
	 void (__stdcall ID3D11DeviceContext::*OrigSetShader)(THIS_
			 ID3D11Shader *pShader,
			 ID3D11ClassInstance *const *ppClassInstances,
			 UINT NumClassInstances)
	 >
STDMETHODIMP_(void) HackerContext::SetShader(THIS_
	/* [annotation] */
	__in_opt ID3D11Shader *pShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances) ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances,
	std::set<UINT64> *visitedShaders,
	UINT64 selectedShader,
	UINT64 *currentShaderHash,
	Microsoft::WRL::ComPtr<ID3D11Shader> &currentShaderHandle,
	bool *deferredPending)
{
	ID3D11Shader *repl_shader = pShader;

	// Always update the current shader handle no matter what so we can
	// reliably check if a shader of a given type is bound and for certain
	// types of old style filtering:
	if (currentShaderHandle.Get() != pShader)
		currentShaderHandle = pShader;
	*deferredPending = false;

	if (pShader) {
		OriginalShaderInfo *reload_info = NULL;

		// Store as current shader. Need to do this even while
		// not hunting for ShaderOverride section in BeforeDraw
		// We also set the current shader hash, but as an optimization,
		// we skip the lookup if there are no ShaderOverride The
		// lookup/find takes measurable amounts of CPU time.
		//
		// grumble grumble this optimisation caught me out *TWICE* grumble grumble -DSS
		if (!G->mShaderOverrideMap.empty() || shader_regex_d3d_groups || ShaderRecords::enabled.load(std::memory_order_relaxed) || (G->hunting == HUNTING_MODE_ENABLED) || GpuWatch::enabled) {
			// Both this lookup and the one in mReloadedShaders below:
			const ShaderHandleCacheEntry *entry = LookupShaderHandle(pShader);
			reload_info = entry->reload_info;
			if (entry->hash_found) {
				*currentShaderHash = entry->hash;
				LogDebug("  shader found: handle = %p, hash = %016I64x\n", currentShaderHandle.Get(), *currentShaderHash);

				if ((G->hunting == HUNTING_MODE_ENABLED) && visitedShaders) {
					EnterCriticalSectionPretty(&G->mCriticalSection);
					visitedShaders->insert(entry->hash);
					LeaveCriticalSection(&G->mCriticalSection);
				}
			}
			else
				LogDebug("  shader %p not found\n", pShader);
		} else {
			// Not accurate, but if we have a bug where we
			// reference this at least make sure we don't use the
			// *wrong* hash
			*currentShaderHash = 0;

			reload_info = LookupShaderHandle(pShader)->reload_info;
		}

		// If the shader has been live reloaded from ShaderFixes, use the new one
		// No longer conditional on G->hunting now that hunting may be soft enabled via key binding

		// Only a shader that DeferredShaderReplacement() would actually
		// analyse is worth its locked lookup before the next draw:
		if (reload_info) {
			*deferredPending = reload_info->deferred_replacement_candidate
				&& !reload_info->deferred_replacement_processed;
		}

		if (reload_info && reload_info->replacement != NULL) {
			LogDebug("  shader replaced by: %p\n", reload_info->replacement);

			// It might make sense to Release() the original shader, to recover memory on GPU
			//   -Bo3b
			// No - we're already not incrementing the refcount since we don't bind it, and if we
			// released the original it would mean the game has an invalid pointer and can crash.
			// I wouldn't worry too much about GPU memory usage beyond leaks - the driver has a
			// full virtual memory system and can swap rarely used resources out to system memory.
			// If we did want to do better here we could return a wrapper object when the game
			// creates the original shader, and manage original/replaced/reverted/etc from there.
			//   -DSS
			repl_shader = (ID3D11Shader*)reload_info->replacement;
		}

		if (G->hunting == HUNTING_MODE_ENABLED) {
			// Replacement map.
			if (G->marking_mode == MarkingMode::ORIGINAL || !G->fix_enabled) {
				EnterCriticalSectionPretty(&G->mCriticalSection);
				ShaderReplacementMap::iterator j = lookup_original_shader(pShader);
				if ((selectedShader == *currentShaderHash || !G->fix_enabled) && j != G->mOriginalShaders.end()) {
					repl_shader = (ID3D11Shader*)j->second;
				}
				LeaveCriticalSection(&G->mCriticalSection);
			}
		}

	} else {
		*currentShaderHash = 0;
	}

	// Call through to original XXSetShader, but pShader may have been replaced.
	(mOrigContext1->*OrigSetShader)(repl_shader, ppClassInstances, NumClassInstances);
}

STDMETHODIMP_(void) HackerContext::CSSetShader(THIS_
	/* [annotation] */
	__in_opt  ID3D11ComputeShader *pComputeShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances)  ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances)
{
	SetShader<ID3D11ComputeShader, &ID3D11DeviceContext::CSSetShader>
		(pComputeShader, ppClassInstances, NumClassInstances,
		 &G->mVisitedComputeShaders,
		 G->mSelectedComputeShader,
		 &mCurrentComputeShader,
		 mCurrentComputeShaderHandle,
		 &mComputeShaderDeferredPending);
}

STDMETHODIMP_(void) HackerContext::CSSetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__in_ecount(NumSamplers)  ID3D11SamplerState *const *ppSamplers)
{
	 mOrigContext1->CSSetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::CSSetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__in_ecount(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers)
{
	 mOrigContext1->CSSetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::VSGetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppConstantBuffers)
{
	 mOrigContext1->VSGetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::PSGetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__out_ecount(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews)
{
	 mOrigContext1->PSGetShaderResources(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::PSGetShader(THIS_
	/* [annotation] */
	__out  ID3D11PixelShader **ppPixelShader,
	/* [annotation] */
	__out_ecount_opt(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
	/* [annotation] */
	__inout_opt  UINT *pNumClassInstances)
{
	 mOrigContext1->PSGetShader(ppPixelShader, ppClassInstances, pNumClassInstances);
}

STDMETHODIMP_(void) HackerContext::PSGetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__out_ecount(NumSamplers)  ID3D11SamplerState **ppSamplers)
{
	 mOrigContext1->PSGetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::VSGetShader(THIS_
	/* [annotation] */
	__out  ID3D11VertexShader **ppVertexShader,
	/* [annotation] */
	__out_ecount_opt(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
	/* [annotation] */
	__inout_opt  UINT *pNumClassInstances)
{
	 mOrigContext1->VSGetShader(ppVertexShader, ppClassInstances, pNumClassInstances);

	// Todo: At GetShader, we need to return the original shader if it's been reloaded.
}

STDMETHODIMP_(void) HackerContext::PSGetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppConstantBuffers)
{
	 mOrigContext1->PSGetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::IAGetInputLayout(THIS_
	/* [annotation] */
	__out  ID3D11InputLayout **ppInputLayout)
{
	if (!ppInputLayout)
		return;

	*ppInputLayout = mCurrentInputLayout.Get();
	if (*ppInputLayout)
		(*ppInputLayout)->AddRef();
}

STDMETHODIMP_(void) HackerContext::IAGetVertexBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount_opt(NumBuffers)  ID3D11Buffer **ppVertexBuffers,
	/* [annotation] */
	__out_ecount_opt(NumBuffers)  UINT *pStrides,
	/* [annotation] */
	__out_ecount_opt(NumBuffers)  UINT *pOffsets)
{
	 mOrigContext1->IAGetVertexBuffers(StartSlot, NumBuffers, ppVertexBuffers, pStrides, pOffsets);
}

STDMETHODIMP_(void) HackerContext::IAGetIndexBuffer(THIS_
	/* [annotation] */
	__out_opt  ID3D11Buffer **pIndexBuffer,
	/* [annotation] */
	__out_opt  DXGI_FORMAT *Format,
	/* [annotation] */
	__out_opt  UINT *Offset)
{
	 mOrigContext1->IAGetIndexBuffer(pIndexBuffer, Format, Offset);
}

STDMETHODIMP_(void) HackerContext::GSGetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppConstantBuffers)
{
	 mOrigContext1->GSGetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::GSGetShader(THIS_
	/* [annotation] */
	__out  ID3D11GeometryShader **ppGeometryShader,
	/* [annotation] */
	__out_ecount_opt(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
	/* [annotation] */
	__inout_opt  UINT *pNumClassInstances)
{
	 mOrigContext1->GSGetShader(ppGeometryShader, ppClassInstances, pNumClassInstances);
}

STDMETHODIMP_(void) HackerContext::IAGetPrimitiveTopology(THIS_
	/* [annotation] */
	__out  D3D11_PRIMITIVE_TOPOLOGY *pTopology)
{
	 mOrigContext1->IAGetPrimitiveTopology(pTopology);
}

STDMETHODIMP_(void) HackerContext::VSGetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__out_ecount(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews)
{
	 mOrigContext1->VSGetShaderResources(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::VSGetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__out_ecount(NumSamplers)  ID3D11SamplerState **ppSamplers)
{
	 mOrigContext1->VSGetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::GetPredication(THIS_
	/* [annotation] */
	__out_opt  ID3D11Predicate **ppPredicate,
	/* [annotation] */
	__out_opt  BOOL *pPredicateValue)
{
	 mOrigContext1->GetPredication(ppPredicate, pPredicateValue);
}

STDMETHODIMP_(void) HackerContext::GSGetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__out_ecount(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews)
{
	 mOrigContext1->GSGetShaderResources(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::GSGetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__out_ecount(NumSamplers)  ID3D11SamplerState **ppSamplers)
{
	 mOrigContext1->GSGetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::OMGetRenderTargets(THIS_
	/* [annotation] */
	__in_range(0, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)  UINT NumViews,
	/* [annotation] */
	__out_ecount_opt(NumViews)  ID3D11RenderTargetView **ppRenderTargetViews,
	/* [annotation] */
	__out_opt  ID3D11DepthStencilView **ppDepthStencilView)
{
	 mOrigContext1->OMGetRenderTargets(NumViews, ppRenderTargetViews, ppDepthStencilView);
}

STDMETHODIMP_(void) HackerContext::OMGetRenderTargetsAndUnorderedAccessViews(THIS_
	/* [annotation] */
	__in_range(0, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)  UINT NumRTVs,
	/* [annotation] */
	__out_ecount_opt(NumRTVs)  ID3D11RenderTargetView **ppRenderTargetViews,
	/* [annotation] */
	__out_opt  ID3D11DepthStencilView **ppDepthStencilView,
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - 1)  UINT UAVStartSlot,
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - UAVStartSlot)  UINT NumUAVs,
	/* [annotation] */
	__out_ecount_opt(NumUAVs)  ID3D11UnorderedAccessView **ppUnorderedAccessViews)
{
	 mOrigContext1->OMGetRenderTargetsAndUnorderedAccessViews(NumRTVs, ppRenderTargetViews, ppDepthStencilView,
		UAVStartSlot, NumUAVs, ppUnorderedAccessViews);
}

STDMETHODIMP_(void) HackerContext::OMGetBlendState(THIS_
	/* [annotation] */
	__out_opt  ID3D11BlendState **ppBlendState,
	/* [annotation] */
	__out_opt  FLOAT BlendFactor[4],
	/* [annotation] */
	__out_opt  UINT *pSampleMask)
{
	 mOrigContext1->OMGetBlendState(ppBlendState, BlendFactor, pSampleMask);
}

STDMETHODIMP_(void) HackerContext::OMGetDepthStencilState(THIS_
	/* [annotation] */
	__out_opt  ID3D11DepthStencilState **ppDepthStencilState,
	/* [annotation] */
	__out_opt  UINT *pStencilRef)
{
	 mOrigContext1->OMGetDepthStencilState(ppDepthStencilState, pStencilRef);
}

STDMETHODIMP_(void) HackerContext::SOGetTargets(THIS_
	/* [annotation] */
	__in_range(0, D3D11_SO_BUFFER_SLOT_COUNT)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppSOTargets)
{
	 mOrigContext1->SOGetTargets(NumBuffers, ppSOTargets);
}

STDMETHODIMP_(void) HackerContext::RSGetState(THIS_
	/* [annotation] */
	__out  ID3D11RasterizerState **ppRasterizerState)
{
	 mOrigContext1->RSGetState(ppRasterizerState);
}

STDMETHODIMP_(void) HackerContext::RSGetViewports(THIS_
	/* [annotation] */
	__inout /*_range(0, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE )*/   UINT *pNumViewports,
	/* [annotation] */
	__out_ecount_opt(*pNumViewports)  D3D11_VIEWPORT *pViewports)
{
	 mOrigContext1->RSGetViewports(pNumViewports, pViewports);
}

STDMETHODIMP_(void) HackerContext::RSGetScissorRects(THIS_
	/* [annotation] */
	__inout /*_range(0, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE )*/   UINT *pNumRects,
	/* [annotation] */
	__out_ecount_opt(*pNumRects)  D3D11_RECT *pRects)
{
	 mOrigContext1->RSGetScissorRects(pNumRects, pRects);
}

STDMETHODIMP_(void) HackerContext::HSGetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__out_ecount(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews)
{
	 mOrigContext1->HSGetShaderResources(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::HSGetShader(THIS_
	/* [annotation] */
	__out  ID3D11HullShader **ppHullShader,
	/* [annotation] */
	__out_ecount_opt(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
	/* [annotation] */
	__inout_opt  UINT *pNumClassInstances)
{
	 mOrigContext1->HSGetShader(ppHullShader, ppClassInstances, pNumClassInstances);
}

STDMETHODIMP_(void) HackerContext::HSGetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__out_ecount(NumSamplers)  ID3D11SamplerState **ppSamplers)
{
	 mOrigContext1->HSGetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::HSGetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppConstantBuffers)
{
	 mOrigContext1->HSGetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::DSGetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__out_ecount(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews)
{
	 mOrigContext1->DSGetShaderResources(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::DSGetShader(THIS_
	/* [annotation] */
	__out  ID3D11DomainShader **ppDomainShader,
	/* [annotation] */
	__out_ecount_opt(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
	/* [annotation] */
	__inout_opt  UINT *pNumClassInstances)
{
	 mOrigContext1->DSGetShader(ppDomainShader, ppClassInstances, pNumClassInstances);
}

STDMETHODIMP_(void) HackerContext::DSGetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__out_ecount(NumSamplers)  ID3D11SamplerState **ppSamplers)
{
	 mOrigContext1->DSGetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::DSGetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppConstantBuffers)
{
	 mOrigContext1->DSGetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::CSGetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__out_ecount(NumViews)  ID3D11ShaderResourceView **ppShaderResourceViews)
{
	 mOrigContext1->CSGetShaderResources(StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::CSGetUnorderedAccessViews(THIS_
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - StartSlot)  UINT NumUAVs,
	/* [annotation] */
	__out_ecount(NumUAVs)  ID3D11UnorderedAccessView **ppUnorderedAccessViews)
{
	 mOrigContext1->CSGetUnorderedAccessViews(StartSlot, NumUAVs, ppUnorderedAccessViews);
}

STDMETHODIMP_(void) HackerContext::CSGetShader(THIS_
	/* [annotation] */
	__out  ID3D11ComputeShader **ppComputeShader,
	/* [annotation] */
	__out_ecount_opt(*pNumClassInstances)  ID3D11ClassInstance **ppClassInstances,
	/* [annotation] */
	__inout_opt  UINT *pNumClassInstances)
{
	 mOrigContext1->CSGetShader(ppComputeShader, ppClassInstances, pNumClassInstances);
}

STDMETHODIMP_(void) HackerContext::CSGetSamplers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT - StartSlot)  UINT NumSamplers,
	/* [annotation] */
	__out_ecount(NumSamplers)  ID3D11SamplerState **ppSamplers)
{
	 mOrigContext1->CSGetSamplers(StartSlot, NumSamplers, ppSamplers);
}

STDMETHODIMP_(void) HackerContext::CSGetConstantBuffers(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	__out_ecount(NumBuffers)  ID3D11Buffer **ppConstantBuffers)
{
	 mOrigContext1->CSGetConstantBuffers(StartSlot, NumBuffers, ppConstantBuffers);
}

STDMETHODIMP_(void) HackerContext::ClearState(THIS)
{
	 mOrigContext1->ClearState();
	 ResetTrackedPipelineState();

	 // ClearState() will unbind StereoParams and IniParams, so we need to
	 // rebind them now:
	 Bind3DMigotoResources();
}

STDMETHODIMP_(void) HackerContext::Flush(THIS)
{
	 mOrigContext1->Flush();
}

STDMETHODIMP_(D3D11_DEVICE_CONTEXT_TYPE) HackerContext::GetType(THIS)
{
	return mOrigContext1->GetType();
}

STDMETHODIMP_(UINT) HackerContext::GetContextFlags(THIS)
{
	return mOrigContext1->GetContextFlags();
}

STDMETHODIMP HackerContext::FinishCommandList(THIS_
	BOOL RestoreDeferredContextState,
	/* [annotation] */
	__out_opt  ID3D11CommandList **ppCommandList)
{
	HRESULT ret = mOrigContext1->FinishCommandList(RestoreDeferredContextState, ppCommandList);
	mDeferredBufferData.clear();

	if (SUCCEEDED(ret)) {
		if (ppCommandList && *ppCommandList && !mUntrackedDeferredWrites &&
			(G->cache_resource_data != DataCacheBindFlags::INVALID || G->track_texture_subresources ||
			 LodSnapshots::buffer_epoch() || !mDeferredLod.entries.empty())) {
			auto writes = Microsoft::WRL::Make<DeferredWrites>();
			if (writes) {
				writes->lod = std::move(mDeferredLod);
				writes->buffers.swap(mDeferredBufferWrites);
				writes->textures.swap(mDeferredTextureWrites);
				(*ppCommandList)->SetPrivateDataInterface(deferred_writes_guid, writes.Get());
			}
		}
		mDeferredBufferWrites.clear();
		mDeferredLod = {};
		mDeferredTextureWrites.clear();
		mDeferredWriteSet.clear();
		mUntrackedDeferredWrites = false;
	}
	if (SUCCEEDED(ret) && !RestoreDeferredContextState) {
		ResetTrackedPipelineState();
		// This is equivalent to calling ClearState() afterwards, so we
		// need to rebind the 3DMigoto resources now. See also
		// ExecuteCommandList's RestoreContextState:
		Bind3DMigotoResources();
	}

	return ret;
}


// -----------------------------------------------------------------------------------------------

template <void (__stdcall ID3D11DeviceContext::*OrigSetShaderResources)(THIS_
		UINT StartSlot,
		UINT NumViews,
		ID3D11ShaderResourceView *const *ppShaderResourceViews)>
void HackerContext::BindResources()
{
	if (!mHackerDevice) {
		LogInfo("  error querying device. Can't set INI parameters texture.\n");
		return;
	}

	// Set constants from ini file if they exist
	if (mHackerDevice->mIniResourceView && G->IniParamsReg >= 0) {
		LogDebug("  adding ini constants as texture to shader resources in slot %i.\n", G->IniParamsReg);

		(mOrigContext1->*OrigSetShaderResources)(G->IniParamsReg, 1, &mHackerDevice->mIniResourceView);
	}
}

void HackerContext::Bind3DMigotoResources()
{
	ForgetGameBindings();
	// Third generation of binding the stereo resources. We used to do this
	// in the SetShader calls, but that was problematic in certain games
	// like Akiba's Trip that would unbind all resources between then and
	// the following draw call. We then did this in the draw/dispatch
	// calls, which was very succesful, but cost a few percent CPU time
	// which can add up to a significant drop in framerate in CPU bound
	// games.
	//
	// Our new strategy is to bind them when the context is created, then
	// make sure that they stay bound in the SetShaderResource() calls. We
	// do this after the SetHackerDevice call because we need mHackerDevice
	BindResources<&ID3D11DeviceContext::VSSetShaderResources>();
	BindResources<&ID3D11DeviceContext::HSSetShaderResources>();
	BindResources<&ID3D11DeviceContext::DSSetShaderResources>();
	BindResources<&ID3D11DeviceContext::GSSetShaderResources>();
	BindResources<&ID3D11DeviceContext::PSSetShaderResources>();
	BindResources<&ID3D11DeviceContext::CSSetShaderResources>();
}

void HackerContext::InitIniParams()
{
	D3D11_MAPPED_SUBRESOURCE mappedResource;
	HRESULT hr;

	// Only the immediate context is allowed to perform [Constants]
	// initialisation, as otherwise creating a deferred context could
	// clobber any changes since then. The only exception I can think of is
	// if a deferred context is created before the immediate context, but
	// an immediate context will have to be created before the frame ends
	// to execute that deferred context, so the worst case is that a
	// deferred context may run for one frame without the constants command
	// list being run. This situation is unlikely, and even if it does
	// happen is unlikely to cause any issues in practice, so let's not try
	// to do anything heroic to deal with it.
	if (mOrigContext1->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
		LogInfo("BUG: InitIniParams called on a deferred context\n");
		DoubleBeepExit();
	}

	// The command list only changes ini params that are defined, but for
	// consistency we want all other ini params to be initialised as well:
	memset(G->iniParams.data(), 0, sizeof(DirectX::XMFLOAT4) * G->iniParams.size());

	// Update the IniParams resource on the GPU before executing the
	// [Constants] command list. This ensures that it does get updated,
	// even if the [Constants] command list doesn't initialise any IniParam
	// (to non-zero), and we do this first in case [Constants] runs any
	// custom shaders that may check IniParams. This is a bit wasteful
	// since in most cases we will update the resource twice in a row, and
	// the alternative is setting a flag to force update_params in the
	// [Constants] command list, but this is a cold path so a little extra
	// overhead won't matter and I don't want to forget about this if
	// further command list optimisations cause [Constants] to bail out
	// early and not consider update_params at all.
	if (mHackerDevice->mIniTexture) {
		hr = mOrigContext1->Map(mHackerDevice->mIniTexture, 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedResource);
		if (SUCCEEDED(hr)) {
			memcpy(mappedResource.pData, G->iniParams.data(), sizeof(DirectX::XMFLOAT4) * G->iniParams.size());
			mOrigContext1->Unmap(mHackerDevice->mIniTexture, 0);
			Profiling::iniparams_updates++;
		} else {
			LogInfo("InitIniParams: Map failed\n");
		}
	}

	// The command list will take care of initialising any non-zero values:
	RunCommandList(mHackerDevice, this, &G->constants_command_list, NULL, false);
	// We don't consider persistent globals set in the [Constants] pre
	// command list as making the user config file dirty, because this
	// command list includes the user config file's [Constants] itself.
	G->user_config_dirty = false;
	RunCommandList(mHackerDevice, this, &G->post_constants_command_list, NULL, true);

	// Only want to run [Constants] on initial load and config reload. In
	// some games we see additional DirectX devices & contexts being
	// created (e.g. this happens in DOAXVV when displaying any news) and
	// we don't want to re-run Constants at that time since it may reset
	// variables and resources back to default.
	//
	// This may also happen in some game's init paths if they create some
	// throwaway devices (e.g. to probe the system's capabilities) or
	// potentially due to some overlays or other 3rd party tools. In most
	// of those cases running [Constants] once at launch still should be
	// the preferred option so that variables don't get reset unexpectedly,
	// though it is conceivable that in some cases we might want to reinit
	// custom resources, shaders, discard caches and re-run [Constants] at
	// that time. That could simplify cases where we create a custom
	// resource on one device and later need it on another (which we now do
	// through on-demand inter-device transfers - which has some
	// limitations), but I might wait until we have a proven need for that.
	G->constants_run = true;
}

// This function makes sure that the StereoParams and IniParams resources
// remain pinned whenever the game assigns shader resources:
template <void (__stdcall ID3D11DeviceContext::*OrigSetShaderResources)(THIS_
		UINT StartSlot,
		UINT NumViews,
		ID3D11ShaderResourceView *const *ppShaderResourceViews)>
void HackerContext::SetShaderResources(int stage, UINT StartSlot, UINT NumViews,
		ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	ID3D11ShaderResourceView **override_srvs = NULL;

	if (!mHackerDevice)
		return;

	if (mHackerDevice->mIniResourceView && G->IniParamsReg >= 0) {
		if (NumViews > G->IniParamsReg - StartSlot) {
			LogDebug("  Game attempted to unbind IniParams, pinning in slot %i\n", G->IniParamsReg);
			if (!override_srvs) {
				override_srvs = new ID3D11ShaderResourceView*[NumViews];
				memcpy(override_srvs, ppShaderResourceViews, sizeof(ID3D11ShaderResourceView*) * NumViews);
			}
			override_srvs[G->IniParamsReg - StartSlot] = mHackerDevice->mIniResourceView;
		}
	}

	if (override_srvs) {
		(mOrigContext1->*OrigSetShaderResources)(StartSlot, NumViews, override_srvs);
		NoteGameSrvs(stage, StartSlot, NumViews, override_srvs);
		delete [] override_srvs;
	} else {
		(mOrigContext1->*OrigSetShaderResources)(StartSlot, NumViews, ppShaderResourceViews);
		NoteGameSrvs(stage, StartSlot, NumViews, ppShaderResourceViews);
	}
}

// The rest of these methods are all the primary code for the tool, Direct3D calls that we override
// in order to replace or modify shaders.

STDMETHODIMP_(void) HackerContext::VSSetShader(THIS_
	/* [annotation] */
	__in_opt ID3D11VertexShader *pVertexShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances) ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances)
{
	SetShader<ID3D11VertexShader, &ID3D11DeviceContext::VSSetShader>
		(pVertexShader, ppClassInstances, NumClassInstances,
		 &G->mVisitedVertexShaders,
		 G->mSelectedVertexShader,
		 &mCurrentVertexShader,
		 mCurrentVertexShaderHandle,
		 &mVertexShaderDeferredPending);
}

STDMETHODIMP_(void) HackerContext::PSSetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__in_ecount(NumViews) ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	ForgetCommandListSrvs(4, StartSlot, NumViews);
	SetShaderResources<&ID3D11DeviceContext::PSSetShaderResources>(4, StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::PSSetShader(THIS_
	/* [annotation] */
	__in_opt ID3D11PixelShader *pPixelShader,
	/* [annotation] */
	__in_ecount_opt(NumClassInstances) ID3D11ClassInstance *const *ppClassInstances,
	UINT NumClassInstances)
{
	SetShader<ID3D11PixelShader, &ID3D11DeviceContext::PSSetShader>
		(pPixelShader, ppClassInstances, NumClassInstances,
		 &G->mVisitedPixelShaders,
		 G->mSelectedPixelShader,
		 &mCurrentPixelShader,
		 mCurrentPixelShaderHandle,
		 &mPixelShaderDeferredPending);

	if (pPixelShader) {
		// Set custom depth texture.
		if (mHackerDevice->mZBufferResourceView)
		{
			LogDebug("  adding Z buffer to shader resources in slot 126.\n");

			mOrigContext1->PSSetShaderResources(126, 1, &mHackerDevice->mZBufferResourceView);
		}
	}
}

STDMETHODIMP_(void) HackerContext::DrawIndexed(THIS_
	/* [annotation] */
	__in  UINT IndexCount,
	/* [annotation] */
	__in  UINT StartIndexLocation,
	/* [annotation] */
	__in  INT BaseVertexLocation)
{
	DrawContext c = DrawContext(DrawCall::DrawIndexed, 0, IndexCount, 0, BaseVertexLocation, StartIndexLocation, 0, NULL, 0);
	BeforeDraw(c);

	if (!c.call_info.skip)
		 mOrigContext1->DrawIndexed(IndexCount, StartIndexLocation, BaseVertexLocation);
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::Draw(THIS_
	/* [annotation] */
	__in  UINT VertexCount,
	/* [annotation] */
	__in  UINT StartVertexLocation)
{
	DrawContext c = DrawContext(DrawCall::Draw, VertexCount, 0, 0, StartVertexLocation, 0, 0, NULL, 0);
	BeforeDraw(c);

	if (!c.call_info.skip) {
		mOrigContext1->Draw(VertexCount, StartVertexLocation);
		if (c.pending_skin)
			SkinLod(VertexCount);
	}
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::IASetIndexBuffer(THIS_
	/* [annotation] */
	__in_opt ID3D11Buffer *pIndexBuffer,
	/* [annotation] */
	__in DXGI_FORMAT Format,
	/* [annotation] */
	__in  UINT Offset)
{
	mOrigContext1->IASetIndexBuffer(pIndexBuffer, Format, Offset);

	// Register hash of index buffer for browsing in Shader Hunting Mode.
	if (G->hunting == HUNTING_MODE_ENABLED) {
		if (pIndexBuffer) {
			mCurrentIndexBuffer = GetResourceHash(pIndexBuffer);
			// When hunting, save this hash as a visited index buffer to cycle through.
			RegisterVisitedIndexBuffer(mCurrentIndexBuffer);
		} else {
			mCurrentIndexBuffer = 0;
		}
	}

	// Store raw binding for current index buffer. Usage:
	// 1. For index buffer region hashes support in Shader Hunting Mode (to calculate region hash in BeforeDraw, with its draw context).
	// 2. For implicit index buffer tracking (to call IASetIndexBuffer in BeforeDraw of next draws without IB explicitly set).
	if (G->track_region_hashes || G->track_implicit_index_buffers) {
		mCurrentIndexBufferBinding.buffer = pIndexBuffer;
		mCurrentIndexBufferBinding.format = Format;
		mCurrentIndexBufferBinding.offset = Offset;
		mCurrentIndexBufferBinding.is_explicit = true;
	}
}

STDMETHODIMP_(void) HackerContext::DrawIndexedInstanced(THIS_
	/* [annotation] */
	__in  UINT IndexCountPerInstance,
	/* [annotation] */
	__in  UINT InstanceCount,
	/* [annotation] */
	__in  UINT StartIndexLocation,
	/* [annotation] */
	__in  INT BaseVertexLocation,
	/* [annotation] */
	__in  UINT StartInstanceLocation)
{
	DrawContext c = DrawContext(DrawCall::DrawIndexedInstanced, 0, IndexCountPerInstance, InstanceCount, BaseVertexLocation, StartIndexLocation, StartInstanceLocation, NULL, 0);
	BeforeDraw(c);

	if (!c.call_info.skip)
		mOrigContext1->DrawIndexedInstanced(IndexCountPerInstance, InstanceCount, StartIndexLocation,
		BaseVertexLocation, StartInstanceLocation);
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::DrawInstanced(THIS_
	/* [annotation] */
	__in  UINT VertexCountPerInstance,
	/* [annotation] */
	__in  UINT InstanceCount,
	/* [annotation] */
	__in  UINT StartVertexLocation,
	/* [annotation] */
	__in  UINT StartInstanceLocation)
{
	DrawContext c = DrawContext(DrawCall::DrawInstanced, VertexCountPerInstance, 0, InstanceCount, StartVertexLocation, 0, StartInstanceLocation, NULL, 0);
	BeforeDraw(c);

	if (!c.call_info.skip)
		mOrigContext1->DrawInstanced(VertexCountPerInstance, InstanceCount, StartVertexLocation, StartInstanceLocation);
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::VSSetShaderResources(THIS_
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	__in_range(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT - StartSlot)  UINT NumViews,
	/* [annotation] */
	__in_ecount(NumViews) ID3D11ShaderResourceView *const *ppShaderResourceViews)
{
	ForgetCommandListSrvs(0, StartSlot, NumViews);
	SetShaderResources<&ID3D11DeviceContext::VSSetShaderResources>(0, StartSlot, NumViews, ppShaderResourceViews);
}

STDMETHODIMP_(void) HackerContext::OMSetRenderTargets(THIS_
	/* [annotation] */
	__in_range(0, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)  UINT NumViews,
	/* [annotation] */
	__in_ecount_opt(NumViews) ID3D11RenderTargetView *const *ppRenderTargetViews,
	/* [annotation] */
	__in_opt ID3D11DepthStencilView *pDepthStencilView)
{
	Profiling::State profiling_state;

	if (G->hunting == HUNTING_MODE_ENABLED) {
		EnterCriticalSectionPretty(&G->mCriticalSection);
			mCurrentRenderTargets.clear();
			mCurrentDepthTarget = NULL;
			mCurrentPSNumUAVs = 0;
		LeaveCriticalSection(&G->mCriticalSection);

		if (G->DumpUsage) {
			if (Profiling::mode == Profiling::Mode::SUMMARY)
				Profiling::start(&profiling_state);

			if (ppRenderTargetViews) {
				for (UINT i = 0; i < NumViews; ++i) {
					if (!ppRenderTargetViews[i])
						continue;
					RecordRenderTargetInfo(ppRenderTargetViews[i], i);
				}
			}

			RecordDepthStencil(pDepthStencilView);

			if (Profiling::mode == Profiling::Mode::SUMMARY)
				Profiling::end(&profiling_state, &Profiling::stat_overhead);
		}
	}

	mOrigContext1->OMSetRenderTargets(NumViews, ppRenderTargetViews, pDepthStencilView);
	ForgetDrawOutputViews();
}

STDMETHODIMP_(void) HackerContext::OMSetRenderTargetsAndUnorderedAccessViews(THIS_
	/* [annotation] */
	__in  UINT NumRTVs,
	/* [annotation] */
	__in_ecount_opt(NumRTVs) ID3D11RenderTargetView *const *ppRenderTargetViews,
	/* [annotation] */
	__in_opt ID3D11DepthStencilView *pDepthStencilView,
	/* [annotation] */
	__in_range(0, D3D11_PS_CS_UAV_REGISTER_COUNT - 1)  UINT UAVStartSlot,
	/* [annotation] */
	__in  UINT NumUAVs,
	/* [annotation] */
	__in_ecount_opt(NumUAVs) ID3D11UnorderedAccessView *const *ppUnorderedAccessViews,
	/* [annotation] */
	__in_ecount_opt(NumUAVs)  const UINT *pUAVInitialCounts)
{
	Profiling::State profiling_state;

	if (G->hunting == HUNTING_MODE_ENABLED) {
		EnterCriticalSectionPretty(&G->mCriticalSection);

		if (NumRTVs != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
			mCurrentRenderTargets.clear();
			mCurrentDepthTarget = NULL;
			if (G->DumpUsage) {
				if (Profiling::mode == Profiling::Mode::SUMMARY)
					Profiling::start(&profiling_state);

				if (ppRenderTargetViews) {
					for (UINT i = 0; i < NumRTVs; ++i) {
						if (ppRenderTargetViews[i])
							RecordRenderTargetInfo(ppRenderTargetViews[i], i);
					}
				}
				RecordDepthStencil(pDepthStencilView);

				if (Profiling::mode == Profiling::Mode::SUMMARY)
					Profiling::end(&profiling_state, &Profiling::stat_overhead);
			}
		}

		if (NumUAVs != D3D11_KEEP_UNORDERED_ACCESS_VIEWS) {
			mCurrentPSUAVStartSlot = UAVStartSlot;
			mCurrentPSNumUAVs = NumUAVs;
			// TODO: Record UAV stats
		}

		LeaveCriticalSection(&G->mCriticalSection);
	}

	InvalidateLodUavs(NumUAVs, ppUnorderedAccessViews);
	mOrigContext1->OMSetRenderTargetsAndUnorderedAccessViews(NumRTVs, ppRenderTargetViews, pDepthStencilView,
		UAVStartSlot, NumUAVs, ppUnorderedAccessViews, pUAVInitialCounts);
	ForgetDrawOutputViews();
}

STDMETHODIMP_(void) HackerContext::DrawAuto(THIS)
{
	DrawContext c = DrawContext(DrawCall::DrawAuto, 0, 0, 0, 0, 0, 0, NULL, 0);
	BeforeDraw(c);

	if (!c.call_info.skip)
		mOrigContext1->DrawAuto();
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::DrawIndexedInstancedIndirect(THIS_
	/* [annotation] */
	__in  ID3D11Buffer *pBufferForArgs,
	/* [annotation] */
	__in  UINT AlignedByteOffsetForArgs)
{
	DrawContext c = DrawContext(DrawCall::DrawIndexedInstancedIndirect, 0, 0, 0, 0, 0, 0, &pBufferForArgs, AlignedByteOffsetForArgs);
	BeforeDraw(c);

	if (!c.call_info.skip)
		mOrigContext1->DrawIndexedInstancedIndirect(pBufferForArgs, AlignedByteOffsetForArgs);
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::DrawInstancedIndirect(THIS_
	/* [annotation] */
	__in  ID3D11Buffer *pBufferForArgs,
	/* [annotation] */
	__in  UINT AlignedByteOffsetForArgs)
{
	DrawContext c = DrawContext(DrawCall::DrawInstancedIndirect, 0, 0, 0, 0, 0, 0, &pBufferForArgs, AlignedByteOffsetForArgs);
	BeforeDraw(c);

	if (!c.call_info.skip)
		mOrigContext1->DrawInstancedIndirect(pBufferForArgs, AlignedByteOffsetForArgs);
	AfterDraw(c);
}

STDMETHODIMP_(void) HackerContext::ClearRenderTargetView(THIS_
	/* [annotation] */
	__in  ID3D11RenderTargetView *pRenderTargetView,
	/* [annotation] */
	__in  const FLOAT ColorRGBA[4])
{
	RunViewCommandList(mHackerDevice, this, &G->clear_rtv_command_list, pRenderTargetView, false);
	mOrigContext1->ClearRenderTargetView(pRenderTargetView, ColorRGBA);
	RunViewCommandList(mHackerDevice, this, &G->post_clear_rtv_command_list, pRenderTargetView, true);
}


// -----------------------------------------------------------------------------
// Sort of HackerContext1
//	Requires Win7 Platform Update

// Hierarchy:
//  HackerContext <- ID3D11DeviceContext1 <- ID3D11DeviceContext <- ID3D11DeviceChild <- IUnknown


void STDMETHODCALLTYPE HackerContext::CopySubresourceRegion1(
	/* [annotation] */
	_In_  ID3D11Resource *pDstResource,
	/* [annotation] */
	_In_  UINT DstSubresource,
	/* [annotation] */
	_In_  UINT DstX,
	/* [annotation] */
	_In_  UINT DstY,
	/* [annotation] */
	_In_  UINT DstZ,
	/* [annotation] */
	_In_  ID3D11Resource *pSrcResource,
	/* [annotation] */
	_In_  UINT SrcSubresource,
	/* [annotation] */
	_In_opt_  const D3D11_BOX *pSrcBox,
	/* [annotation] */
	_In_  UINT CopyFlags)
{
	const bool empty = IsEmptyDstBox(pSrcBox);
	UINT actualDstX = DstX;
	D3D11_BOX expandedBox;
	if (!empty) {
		if (G->hunting && G->track_texture_updates != 2)
			MarkResourceHashContaminated(pDstResource, DstSubresource, pSrcResource, SrcSubresource, 'S', DstX, DstY, DstZ, pSrcBox);
		if (ExpandRegionCopy(pDstResource, DstX, DstY, pSrcResource, pSrcBox, &actualDstX, &expandedBox))
			pSrcBox = &expandedBox;
		CopyBufferCache(pSrcResource, pDstResource, actualDstX, pSrcBox, CopyFlags);
	}

	mOrigContext1->CopySubresourceRegion1(pDstResource, DstSubresource, actualDstX, DstY, DstZ, pSrcResource, SrcSubresource, pSrcBox, CopyFlags);
	if (empty)
		return;

	UpdateTextureSubresourceStateFromCopy(pDstResource, DstSubresource, actualDstX, DstY, DstZ, pSrcResource, SrcSubresource, pSrcBox, CopyFlags);
	if (G->track_texture_updates == 1 && DstSubresource == 0 && SrcSubresource == 0
			&& DstX == 0 && DstY == 0 && DstZ == 0 && !pSrcBox)
		PropagateResourceHash(pDstResource, pSrcResource, true);
}

void STDMETHODCALLTYPE HackerContext::UpdateSubresource1(
	/* [annotation] */
	_In_  ID3D11Resource *pDstResource,
	/* [annotation] */
	_In_  UINT DstSubresource,
	/* [annotation] */
	_In_opt_  const D3D11_BOX *pDstBox,
	/* [annotation] */
	_In_  const void *pSrcData,
	/* [annotation] */
	_In_  UINT SrcRowPitch,
	/* [annotation] */
	_In_  UINT SrcDepthPitch,
	/* [annotation] */
	_In_  UINT CopyFlags)
{
	const bool writes = pSrcData && !IsEmptyDstBox(pDstBox);
	if (writes) {
		if (G->hunting && G->track_texture_updates != 2)
			MarkResourceHashContaminated(pDstResource, DstSubresource, nullptr, 0, 'U', 0, 0, 0, nullptr);
		UpdateBufferCache(pDstResource, pDstBox, pSrcData, CopyFlags);
	}

	mOrigContext1->UpdateSubresource1(pDstResource, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch, CopyFlags);
	if (!writes)
		return;

	const bool discard = (CopyFlags & D3D11_COPY_DISCARD) != 0;
	TrackTextureUpload(pDstResource, DstSubresource, pDstBox, discard);
	if (G->track_texture_updates == 1 && DstSubresource == 0 && !pDstBox)
		UpdateResourceHashFromCPU(pDstResource, pSrcData, SrcRowPitch, SrcDepthPitch, true);
}


void STDMETHODCALLTYPE HackerContext::DiscardResource(
	/* [annotation] */
	_In_  ID3D11Resource *pResource)
{
	InvalidateBufferWrite(pResource);

	mOrigContext1->DiscardResource(pResource);
	DiscardTexture(pResource);
}

void HackerContext::InvalidateViewWrite(ID3D11View *view, bool discard)
{
	if (!view || (G->cache_resource_data == DataCacheBindFlags::INVALID && !LodSnapshots::buffer_epoch() &&
	    !(discard && G->track_texture_subresources)))
		return;

	Microsoft::WRL::ComPtr<ID3D11Resource> resource;
	view->GetResource(&resource);
	InvalidateBufferWrite(resource.Get());
	if (discard && G->track_texture_subresources)
		DiscardTextureView(resource.Get(), view);
}

void STDMETHODCALLTYPE HackerContext::DiscardView(
	/* [annotation] */
	_In_  ID3D11View *pResourceView)
{
	mOrigContext1->DiscardView(pResourceView);
	InvalidateViewWrite(pResourceView, true);
}


void STDMETHODCALLTYPE HackerContext::VSSetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pNumConstants)
{
	mOrigContext1->VSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}


void STDMETHODCALLTYPE HackerContext::HSSetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pNumConstants)
{
	mOrigContext1->HSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}


void STDMETHODCALLTYPE HackerContext::DSSetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pNumConstants)
{
	mOrigContext1->DSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}



void STDMETHODCALLTYPE HackerContext::GSSetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pNumConstants)
{
	mOrigContext1->GSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}



void STDMETHODCALLTYPE HackerContext::PSSetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pNumConstants)
{
	mOrigContext1->PSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}



void STDMETHODCALLTYPE HackerContext::CSSetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  ID3D11Buffer *const *ppConstantBuffers,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pFirstConstant,
	/* [annotation] */
	_In_reads_opt_(NumBuffers)  const UINT *pNumConstants)
{
	mOrigContext1->CSSetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}



void STDMETHODCALLTYPE HackerContext::VSGetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pNumConstants)
{
	mOrigContext1->VSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}



void STDMETHODCALLTYPE HackerContext::HSGetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pNumConstants)
{
	mOrigContext1->HSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}



void STDMETHODCALLTYPE HackerContext::DSGetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pNumConstants)
{
	mOrigContext1->DSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}


void STDMETHODCALLTYPE HackerContext::GSGetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pNumConstants)
{
	mOrigContext1->GSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}


void STDMETHODCALLTYPE HackerContext::PSGetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pNumConstants)
{
	mOrigContext1->PSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}


void STDMETHODCALLTYPE HackerContext::CSGetConstantBuffers1(
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - 1)  UINT StartSlot,
	/* [annotation] */
	_In_range_(0, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT - StartSlot)  UINT NumBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  ID3D11Buffer **ppConstantBuffers,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pFirstConstant,
	/* [annotation] */
	_Out_writes_opt_(NumBuffers)  UINT *pNumConstants)
{
	mOrigContext1->CSGetConstantBuffers1(StartSlot, NumBuffers, ppConstantBuffers, pFirstConstant, pNumConstants);
}


namespace {
using Microsoft::WRL::ComPtr;

constexpr GUID ContextStateTrackingGuid =
	{ 0x347b3292, 0xfa49, 0x4e58, { 0xaa, 0x3d, 0x81, 0xd6, 0xed, 0xbf, 0x7b, 0x59 } };

struct ContextStateTracking :
	Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IUnknown>
{
	ComPtr<HackerInputLayout> input_layout;
	ComPtr<ID3D11DeviceChild> shader_handles[6];
	UINT64 shader_hashes[6];
	UINT64 command_list_srvs[6][2];
	UINT ps_uav_start;
	UINT ps_uav_count;
};
}

void STDMETHODCALLTYPE HackerContext::SwapDeviceContextState(
	_In_ ID3DDeviceContextState *pState,
	_Out_opt_ ID3DDeviceContextState **ppPreviousState)
{
	lod_target = nullptr;
	if (!pState) {
		mOrigContext1->SwapDeviceContextState(pState, ppPreviousState);
		return;
	}

	ComPtr<ID3DDeviceContextState> previous;
	mOrigContext1->SwapDeviceContextState(pState, previous.GetAddressOf());
	if (previous && previous.Get() != pState) {
		auto tracking = Microsoft::WRL::Make<ContextStateTracking>();
		if (tracking) {
			tracking->input_layout = mCurrentInputLayout;
			tracking->shader_handles[0] = mCurrentVertexShaderHandle;
			tracking->shader_handles[1] = mCurrentHullShaderHandle;
			tracking->shader_handles[2] = mCurrentDomainShaderHandle;
			tracking->shader_handles[3] = mCurrentGeometryShaderHandle;
			tracking->shader_handles[4] = mCurrentPixelShaderHandle;
			tracking->shader_handles[5] = mCurrentComputeShaderHandle;
			GetShaderHashes(tracking->shader_hashes);
			tracking->shader_hashes[5] = mCurrentComputeShader;
			memcpy(tracking->command_list_srvs, mCommandListSrvSlots, sizeof(mCommandListSrvSlots));
			tracking->ps_uav_start = mCurrentPSUAVStartSlot;
			tracking->ps_uav_count = mCurrentPSNumUAVs;
			previous->SetPrivateDataInterface(ContextStateTrackingGuid, tracking.Get());
		}

		ResetTrackedPipelineState();
		ComPtr<IUnknown> private_data;
		UINT size = sizeof(IUnknown*);
		pState->GetPrivateData(ContextStateTrackingGuid, &size, private_data.GetAddressOf());
		auto *saved = static_cast<ContextStateTracking*>(private_data.Get());
		if (saved) {
			mCurrentInputLayout = saved->input_layout;
			memcpy(mCommandListSrvSlots, saved->command_list_srvs, sizeof(mCommandListSrvSlots));
			mCurrentPSUAVStartSlot = saved->ps_uav_start;
			mCurrentPSNumUAVs = saved->ps_uav_count;
		}

		const auto restore_shader = [this, saved](auto getter, unsigned stage, auto &handle, UINT64 &hash, bool &pending) {
			if (saved) {
				handle = static_cast<decltype(handle.Get())>(saved->shader_handles[stage].Get());
				hash = saved->shader_hashes[stage];
			} else {
				(mOrigContext1->*getter)(handle.GetAddressOf(), nullptr, nullptr);
			}
			if (!handle)
				return;

			const ShaderHandleCacheEntry *entry = LookupShaderHandle(handle.Get());
			if (entry->hash_found)
				hash = entry->hash;
			if (entry->reload_info)
				pending = entry->reload_info->deferred_replacement_candidate
					&& !entry->reload_info->deferred_replacement_processed;
		};
		restore_shader(&ID3D11DeviceContext::VSGetShader, 0, mCurrentVertexShaderHandle, mCurrentVertexShader, mVertexShaderDeferredPending);
		restore_shader(&ID3D11DeviceContext::HSGetShader, 1, mCurrentHullShaderHandle, mCurrentHullShader, mHullShaderDeferredPending);
		restore_shader(&ID3D11DeviceContext::DSGetShader, 2, mCurrentDomainShaderHandle, mCurrentDomainShader, mDomainShaderDeferredPending);
		restore_shader(&ID3D11DeviceContext::GSGetShader, 3, mCurrentGeometryShaderHandle, mCurrentGeometryShader, mGeometryShaderDeferredPending);
		restore_shader(&ID3D11DeviceContext::PSGetShader, 4, mCurrentPixelShaderHandle, mCurrentPixelShader, mPixelShaderDeferredPending);
		restore_shader(&ID3D11DeviceContext::CSGetShader, 5, mCurrentComputeShaderHandle, mCurrentComputeShader, mComputeShaderDeferredPending);
		if (saved)
			pState->SetPrivateDataInterface(ContextStateTrackingGuid, nullptr);

		const bool hunting = G->hunting == HUNTING_MODE_ENABLED;
		if (hunting || G->track_region_hashes) {
			ID3D11Buffer *buffers[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
			UINT strides[ARRAYSIZE(buffers)] = {}, offsets[ARRAYSIZE(buffers)] = {};
			const UINT count = mOrigDevice1->GetFeatureLevel() >= D3D_FEATURE_LEVEL_10_1 ? ARRAYSIZE(buffers) : 16;
			mOrigContext1->IAGetVertexBuffers(0, count, buffers, strides, offsets);
			for (UINT slot = 0; slot < count; ++slot) {
				if (auto *buffer = buffers[slot]) {
					if (hunting)
						mCurrentVertexBuffers[slot] = GetResourceHash(buffer);
					if (G->track_region_hashes)
						mCurrentVertexBuffersBindings[slot] = { buffer, offsets[slot], strides[slot] };
					buffer->Release();
				}
			}
		}
		if (hunting || G->track_region_hashes || G->track_implicit_index_buffers) {
			IndexBufferBinding &binding = mCurrentIndexBufferBinding;
			mOrigContext1->IAGetIndexBuffer(&binding.buffer, &binding.format, &binding.offset);
			if (binding.buffer) {
				if (hunting)
					mCurrentIndexBuffer = GetResourceHash(binding.buffer);
				binding.is_explicit = true;
				binding.buffer->Release();
			}
		}

		if (hunting) {
			ID3D11RenderTargetView *targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
			ComPtr<ID3D11DepthStencilView> depth;
			mOrigContext1->OMGetRenderTargets(ARRAYSIZE(targets), targets, depth.GetAddressOf());
			for (UINT slot = 0; slot < ARRAYSIZE(targets); ++slot) {
				if (auto *target = targets[slot]) {
					RecordRenderTargetInfo(target, slot);
					target->Release();
				}
			}
			RecordDepthStencil(depth.Get());
		}
		Bind3DMigotoResources();
	}

	if (ppPreviousState)
		*ppPreviousState = previous.Detach();
}


void STDMETHODCALLTYPE HackerContext::ClearView(
	/* [annotation] */
	_In_  ID3D11View *pView,
	/* [annotation] */
	_In_  const FLOAT Color[4],
	/* [annotation] */
	_In_reads_opt_(NumRects)  const D3D11_RECT *pRect,
	UINT NumRects)
{
	// TODO: Add a command list here, but we probably actualy want to call
	// the existing RTV / DSV / UAV clear command lists instead for
	// compatibility with engines that might use this if the feature level
	// is high enough, and the others if it is not.
	mOrigContext1->ClearView(pView, Color, pRect, NumRects);
	InvalidateViewWrite(pView);
}


void STDMETHODCALLTYPE HackerContext::DiscardView1(
	/* [annotation] */
	_In_  ID3D11View *pResourceView,
	/* [annotation] */
	_In_reads_opt_(NumRects)  const D3D11_RECT *pRects,
	UINT NumRects)
{
	mOrigContext1->DiscardView1(pResourceView, pRects, NumRects);
	InvalidateViewWrite(pResourceView, true);
}
