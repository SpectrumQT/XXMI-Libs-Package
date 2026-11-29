// Object			OS				DXGI version	Feature level
// IDXGIDevice		Win7			1.0				11.0
// IDXGIDevice1		Win7			1.0				11.0
// IDXGIDevice2		Platform update	1.2				11.1
// IDXGIDevice3		Win8.1			1.3
// IDXGIDevice4						1.5
// 
// IDXGIAdapter		Win7			1.0				11.0
// IDXGIAdapter1	Win7			1.0				11.0
// IDXGIAdapter2	Platform update	1.2				11.1
// IDXGIAdapter3					1.3
// 
// IDXGIFactory		Win7			1.0				11.0
// IDXGIFactory1	Win7			1.0				11.0
// IDXGIFactory2	Platform update	1.2				11.1
// IDXGIFactory3	Win8.1			1.3
// IDXGIFactory4					1.4
// IDXGIFactory5					1.5
// 
// IDXGIOutput		Win7			1.0				11.0
// IDXGIOutput1		Platform update	1.2				11.1
// IDXGIOutput2		Win8.1			1.3
// IDXGIOutput3		Win8.1			1.3
// IDXGIOutput4		Win10			1.4
// IDXGIOutput5		Win10			1.5
// 
// IDXGIResource	Win7			1.0				11.0
// IDXGIResource1	Platform update	1.2				11.1
// 
// IDXGISwapChain	Win7			1.0				11.0
// IDXGISwapChain1	Platform update	1.2				11.1
// IDXGISwapChain2	Win8.1			1.3
// IDXGISwapChain3	Win10			1.4
// IDXGISwapChain4					1.5


// 1-15-18: New approach is keep a strict single-layer policy when wrapping
// objects like IDXGISwapChain1.  Only the top level object we are interested
// in can successfully wrapped, because otherwise the vtable is altered from
// the DX11 definition, which led to crashes.
// 
// Because of this, we are now creating only the HackerSwapChain and no
// other objects.  IDXGIFactory does not need to be wrapped, because it must
// be hooked in order to create the swap chains correctly. Device, Object,
// Adapter, Unknown were only wrapped in order to get us to the swap chain,
// and the new approach is to directly hook the CreateSwapChain and
// CreateSwapChainForHwnd, which saves a lot of complexity.
//
// We are making an IDXGISwapChain1, as the obvious descendant of SwapChain,
// and valid in platform_update scenarios.  It's only created by the
// CreateSwapChainForHwnd, but all our functionality is the same regardless.
// In the situation where the evil platform update is not installed, we will
// only create an IDXGISwapChain, but still reference it via composition in
// the HackerSwapChain.  The model is the same as that used in HackerDevice
// and HackerContext.

// Include before util.h (or any header that includes util.h) to get pretty
// version of LockResourceCreationMode:
#include "lock.h"

#include "HackerSwapChain.h"
#include "HookedDXGI.h"

#include "log.h"
#include "util.h"
#include "globals.h"
#include "Hunting.h"
#include "Override.h"
#include "IniHandler.h"
#include "CommandList.h"
#include "profiling.h"
#include "ReShadeRuntime.hpp"


// -----------------------------------------------------------------------------
// SetWindowPos hook, activated by full_screen=2 in d3dx.ini
static decltype(&::SetWindowPos) fnOrigSetWindowPos = nullptr;

static BOOL WINAPI Hooked_SetWindowPos(
	_In_ HWND hWnd,
	_In_opt_ HWND hWndInsertAfter,
	_In_ int X,
	_In_ int Y,
	_In_ int cx,
	_In_ int cy,
	_In_ UINT uFlags)
{
	if (G->SCREEN_FULLSCREEN == 2) {
		// Do nothing - passing this call through could change the game
		// to a borderless window. Needed for The Witness.
		return true;
	}

	return fnOrigSetWindowPos(hWnd, hWndInsertAfter, X, Y, cx, cy, uFlags);
}

void InstallSetWindowPosHook()
{
	// Only attempt to hook it once:
	if (fnOrigSetWindowPos != nullptr)
		return;

	HMODULE user32 = GetModuleHandleW(L"user32.dll");

	bool success = QueueHook(user32, "SetWindowPos", Hooked_SetWindowPos, &fnOrigSetWindowPos);

	if (success)
		success = InstallQueuedHooks();

	if (!success)
	{
		LogOverlay(LOG_DIRE, "Failed to hook SetWindowPos for full_screen=2\n");
		return;
	}

	LogInfo("Successfully hooked SetWindowPos for full_screen=2\n");
}

// -----------------------------------------------------------------------------

// In the Elite Dangerous case, they Release the HackerContext objects before creating the 
// swap chain.  That causes problems, because we are not expecting anyone to get here without
// having a valid context.  They later call GetImmediateContext, which will generate a wrapped
// context.  So, since we need the context for our Overlay, let's do that a litte early in
// this case, which will save the reference for their GetImmediateContext call.

HackerSwapChain::HackerSwapChain(IDXGISwapChain1 *pSwapChain, HackerDevice *pDevice, HackerContext *pContext)
{
	mOrigSwapChain1 = pSwapChain;

	mHackerDevice = pDevice;
	mHackerContext = pContext;

	// Bump the refcounts on the device and context to make sure they can't
	// be released as long as the swap chain is alive and we may be
	// accessing them. We probably don't actually need to do this for the
	// device, since the DirectX swap chain should already hold a reference
	// to the DirectX device, but it shouldn't hurt and makes the code more
	// semantically correct since we access the device as well. We could
	// skip both by looking them up on demand, but that would need extra
	// lookups in fast paths and there's no real need.
	//
	// The overlay also bumps these refcounts, which is technically
	// unecessary given we now do so here, but also shouldn't hurt, and is
	// safer in case we ever change this again and forget about it.

	mHackerDevice->AddRef();
	if (mHackerContext) {
		mHackerContext->AddRef();
	} else {
		ID3D11DeviceContext *tmpContext = NULL;
		// GetImmediateContext will bump the refcount for us.
		// In the case of hooking, GetImmediateContext will not return
		// a HackerContext, so we don't use it's return directly, but
		// rather just use it to make GetHackerContext valid:
		mHackerDevice->GetImmediateContext(&tmpContext);
		mHackerContext = mHackerDevice->GetHackerContext();
	}

	mHackerDevice->SetHackerSwapChain(this);

	try {
		// Create Overlay class that will be responsible for drawing any text
		// info over the game. Using the Hacker Device and Context we gave the game.
		mOverlay = new Overlay(mHackerDevice, mHackerContext, mOrigSwapChain1);
	}
	catch (...) {
		LogInfo("  *** Failed to create Overlay. Exception caught.\n");
		mOverlay = NULL;
	}
}

IDXGISwapChain1* HackerSwapChain::GetOrigSwapChain1()
{
	LogDebug("HackerSwapChain::GetOrigSwapChain returns %p\n", mOrigSwapChain1);
	return mOrigSwapChain1;
}


// Called at each DXGI::Present() to give us reliable time to execute user
// input and hunting commands.

void HackerSwapChain::RunFrameActions()
{
	LogDebug("Running frame actions.  Device: %p\n", mHackerDevice);

	// Regardless of log settings, since this runs every frame, let's flush the log
	// so that the most lost will be one frame worth.  Tradeoff of performance to accuracy
	if (LogFile) fflush(LogFile);

	uint64_t system_tick_count = GetSystemTicks();

	G->gFrameTime = (system_tick_count - G->gSystemTickCount) / 1'000'000.0f;
	G->gTime = (system_tick_count - G->ticks_at_launch) / 1'000'000.0f;

	G->gSystemTickCount = system_tick_count;

	G->gFPSCounter.Update(system_tick_count);

	// Run the command list here, before drawing the overlay so that a
	// custom shader on the present call won't remove the overlay. Also,
	// run this before most frame actions so that this can be considered as
	// a pre-present command list. We have a separate post-present command
	// list after the present call in case we need to restore state or
	// affect something at the start of the frame.
	RunCommandList(mHackerDevice, mHackerContext, &G->present_command_list, NULL, false);

	if (G->analyse_frame) {
		// We don't allow hold to be changed mid-frame due to potential
		// for filename conflicts, so use def_analyse_options:
		if (G->def_analyse_options & FrameAnalysisOptions::HOLD) {
			// If using analyse_options=hold we don't stop the
			// analysis at the frame boundary (it will be stopped
			// at the key up event instead), but we do increment
			// the frame count and reset the draw count:
			G->analyse_frame_no++;
		} else {
			G->analyse_frame = false;
			if (G->DumpUsage)
				DumpUsage(G->ANALYSIS_PATH);
			LogOverlayW(LOG_INFO, L"Frame analysis saved to %ls\n", G->ANALYSIS_PATH);
		}
	}

	// NOTE: Now that key overrides can check an ini param, the ordering of
	// this and the present_command_list is significant. We might set an
	// ini param during a frame for scene detection, which is checked on
	// override activation, then cleared from the command list run on
	// present. If we ever needed to run the command list before this
	// point, we should consider making an explicit "pre" command list for
	// that purpose rather than breaking the existing behaviour.
	bool newEvent = DispatchInputEvents(mHackerDevice);

	CurrentTransition.UpdatePresets(mHackerDevice);
	CurrentTransition.UpdateTransitions(mHackerDevice);

	// The config file is not safe to reload from within the input handler
	// since it needs to change the key bindings, so it sets this flag
	// instead and we handle it now.
	if (G->gReloadConfigPending)
		ReloadConfig(mHackerDevice);

	// Regular LoadConfigFile() on startup fails to properly load all resources in some edge cases 
	// So, as bandaid solution, it has some sense to force ReloadConfig() after DLL is fully initialized
	// This way resources will be loaded properly before modded object appear on screen and cause crash
	if (G->gConfigInitialized) {
		// Autosave persistent variables every gSettingsAutoSaveInterval seconds
		if (G->gTime - G->gSettingsSaveTime > G->gSettingsAutoSaveInterval) {
			if (SavePersistentSettings())
				SaveUnknownPersistentSettings();
			//LogOverlay(LOG_INFO, "Saved Persistent Variables\n");
		}
	}
	else {
		if (G->gTime > G->gConfigInitializationDelay) {
			G->gConfigInitialized = true;
			ReloadConfig(mHackerDevice);
		}
	}

	// Draw the on-screen overlay text with hunting and informational
	// messages, before final Present. We now do this after the shader and
	// config reloads, so if they have any notices we will see them this
	// frame (just in case we crash next frame or something).
	if (mOverlay && !G->suppress_overlay)
		mOverlay->DrawOverlay();
	G->suppress_overlay = false;

	// This must happen on the same side of the config and shader reloads
	// to ensure the config reload can't clear messages from the shader
	// reload. It doesn't really matter which side we do it on at the
	// moment, but let's do it last, because logically it makes sense to be
	// incremented when we call the original present call:
	G->frame_no++;
	mHackerContext->ResetCallCounters();

	// When not hunting most keybindings won't have been registered, but
	// still skip the below logic that only applies while hunting.
	if (G->hunting != HUNTING_MODE_ENABLED)
		return;

	// Update the huntTime whenever we get fresh user input.
	if (newEvent)
		G->huntTime = time(NULL);

	// Clear buffers after some user idle time.  This allows the buffers to be
	// stable during a hunt, and cleared after one minute of idle time.  The idea
	// is to make the arrays of shaders stable so that hunting up and down the arrays
	// is consistent, while the user is engaged.  After 1 minute, they are likely onto
	// some other spot, and we should start with a fresh set, to keep the arrays and
	// active shader list small for easier hunting.  Until the first keypress, the arrays
	// are cleared at each thread wake, just like before. 
	// The arrays will be continually filled by the SetShader sections, but should 
	// rapidly converge upon all active shaders.

	if (difftime(time(NULL), G->huntTime) > 60) {
		EnterCriticalSectionPretty(&G->mCriticalSection);
		TimeoutHuntingBuffers();
		LeaveCriticalSection(&G->mCriticalSection);
	}
}

#pragma region IUnknown

HRESULT STDMETHODCALLTYPE HackerSwapChain::QueryInterface(REFIID riid, void **ppvObject)
{
	LogInfo("HackerSwapChain::QueryInterface(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(riid).c_str());

	HRESULT hr = mOrigSwapChain1->QueryInterface(riid, ppvObject);
	if (FAILED(hr) || !*ppvObject)
	{
		LogInfo("  failed result = %x for %p\n", hr, ppvObject);
		return hr;
	}

	// For TheDivision, only upon Win10, it will request these.  Even though the object
	// we would return is the exact same pointer in memory, it still calls into the object
	// with a vtable entry that does not match what they expected. Somehow they decide
	// they are on Win10, and know these APIs ought to exist.  Does not crash on Win7.
	//
	// Returning an E_NOINTERFACE here seems to work, but this does call into question our 
	// entire wrapping strategy.  If the object we've wrapped is a superclass of the
	// object they desire, the vtable is not going to match.

	if (riid == __uuidof(IDXGISwapChain2))
	{
		// Return interface without wrapper to support Endfield's pipeline.
		LogInfo("  return IDXGISwapChain2 interface (%p) without wrapper.\n", ppvObject);
		LogInfo("  returns result = %x for %p\n", hr, ppvObject);
		return hr;
	}
	if (riid == __uuidof(IDXGISwapChain3))
	{
		// Return interface without wrapper to support HDR color space setup.
		LogInfo("  return IDXGISwapChain3 interface (%p) without wrapper.\n", ppvObject);
		LogInfo("  returns result = %x for %p\n", hr, ppvObject);
		return hr;
	}
	if (riid == __uuidof(IDXGISwapChain4))
	{
		LogInfo("***  returns E_NOINTERFACE as error for IDXGISwapChain4.\n");
		*ppvObject = NULL;
		return E_NOINTERFACE;
	}

	IUnknown* unk_this;
	HRESULT hr_this = mOrigSwapChain1->QueryInterface(__uuidof(IUnknown), (void**)&unk_this);

	IUnknown* unk_ppvObject;
	HRESULT hr_ppvObject = reinterpret_cast<IUnknown*>(*ppvObject)->QueryInterface(__uuidof(IUnknown), (void**)&unk_ppvObject);

	if (SUCCEEDED(hr_this) && SUCCEEDED(hr_ppvObject))
	{
		// For an actual case of this->QueryInterface(this), just return our HackerSwapChain object.
		if (unk_this == unk_ppvObject)
			*ppvObject = this;

		unk_this->Release();
		unk_ppvObject->Release();

		LogInfo("  return HackerSwapChain(%s@%p) wrapper of %p\n", type_name(this), this, mOrigSwapChain1);
		return hr;
	}

	LogInfo("  returns result = %x for %p\n", hr, ppvObject);
	return hr;
}

ULONG STDMETHODCALLTYPE HackerSwapChain::AddRef()
{
	ULONG ulRef = mOrigSwapChain1->AddRef();
	LogInfo("HackerSwapChain::AddRef(%s@%p), counter=%d, this=%p\n", type_name(this), this, ulRef, this);
	return ulRef;
}

ULONG STDMETHODCALLTYPE HackerSwapChain::Release()
{
	ULONG ulRef = mOrigSwapChain1->Release();
	LogInfo("HackerSwapChain::Release(%s@%p), counter=%d, this=%p\n", type_name(this), this, ulRef, this);

	if (ulRef <= 0)
	{
		if (mHackerDevice) {
			if (mHackerDevice->GetHackerSwapChain() == this) {
				LogInfo("  Clearing mHackerDevice->mHackerSwapChain\n");
				mHackerDevice->SetHackerSwapChain(nullptr);
			} else
				LogInfo("  mHackerDevice %p not using mHackerSwapchain %p\n", mHackerDevice, this);
			mHackerDevice->Release();
		}

		if (mHackerContext)
			mHackerContext->Release();

		if (mOverlay)
			delete mOverlay;

		if (last_fullscreen_swap_chain == mOrigSwapChain1)
			last_fullscreen_swap_chain = NULL;

		LogInfo("  counter=%d, this=%p, deleting self.\n", ulRef, this);

		delete this;
		return 0L;
	}
	return ulRef;
}

#pragma endregion IUnknown

#pragma region IDXGIObject

HRESULT STDMETHODCALLTYPE HackerSwapChain::SetPrivateData(REFGUID Name, UINT DataSize, const void* pData)
{
	LogInfo("HackerSwapChain::SetPrivateData(%s@%p) called with GUID: %s\n", type_name(this), this, NameFromIID(Name).c_str());
	LogInfo("  DataSize = %d\n", DataSize);

	HRESULT hr = mOrigSwapChain1->SetPrivateData(Name, DataSize, pData);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::SetPrivateDataInterface(REFGUID Name, const IUnknown* pUnknown)
{
	LogInfo("HackerSwapChain::SetPrivateDataInterface(%s@%p) called with GUID: %s\n", type_name(this), this, NameFromIID(Name).c_str());

	HRESULT hr = mOrigSwapChain1->SetPrivateDataInterface(Name, pUnknown);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetPrivateData(REFGUID Name, UINT* pDataSize, void* pData)
{
	LogInfo("HackerSwapChain::GetPrivateData(%s@%p) called with GUID: %s\n", type_name(this), this, NameFromIID(Name).c_str());

	HRESULT hr = mOrigSwapChain1->GetPrivateData(Name, pDataSize, pData);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}


// More details: https://msdn.microsoft.com/en-us/library/windows/apps/hh465096.aspx
//
// This is the root class object, expected to be used for HackerDXGIAdapter, and
// HackerDXGIDevice GetParent() calls.  It would be legitimate for a caller to
// QueryInterface their objects to get the DXGIObject, and call GetParent, so
// this should be more robust.
//
// If the parent request is for the IDXGIAdapter or IDXGIFactory, that must mean 
// we are taking the secret path for getting the swap chain. 
//
// We no longer return wrapped objects here, because our CreateSwapChain hooks 
// will correctly catch creation.

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetParent(REFIID riid, void** ppParent)
{
	LogInfo("HackerSwapChain::GetParent(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(riid).c_str());

	HRESULT hr = mOrigSwapChain1->GetParent(riid, ppParent);
	if (FAILED(hr))
	{
		LogInfo("  failed result = %x for %p\n", hr, ppParent);
		return hr;
	}

	LogInfo("  returns result = %#x\n", hr);
	return hr;
}

#pragma endregion IDXGIObject

#pragma region IDXGIDeviceSubObject

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetDevice(REFIID riid, void** ppDevice)
{
	LogDebug("HackerSwapChain::GetDevice(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(riid).c_str());

	HRESULT hr = mOrigSwapChain1->GetDevice(riid, ppDevice);
	LogDebug("  returns result = %x, handle = %p\n", hr, *ppDevice);
	return hr;
}

#pragma endregion IDXGIDeviceSubObject

#pragma region IDXGISwapChain

HRESULT STDMETHODCALLTYPE HackerSwapChain::Present(UINT SyncInterval, UINT Flags)
{
	Profiling::State profiling_state = {0};
	bool profiling = false;

	LogDebug("HackerSwapChain::Present(%s@%p) called with\n", type_name(this), this);
	LogDebug("  SyncInterval = %d\n", SyncInterval);
	LogDebug("  Flags = %d\n", Flags);

	if (!(Flags & DXGI_PRESENT_TEST)) {
		// Profiling::mode may change below, so make a copy
		profiling = Profiling::mode == Profiling::Mode::SUMMARY;
		if (profiling)
			Profiling::start(&profiling_state);

		if (G->hunting == HUNTING_MODE_ENABLED) {
			if (G->overlay_buffer_hash_lifetime >= 0)
				PurgeStaleVisitedBufferHashes(mHackerDevice);
			if (G->mSelectedIndexBufferPos == INT_MAX) {
				G->mSelectedIndexBufferPos = G->mVisitedIndexBuffers.size() - 1;
				G->mSelectedIndexBuffer = *std::prev(G->mVisitedIndexBuffers.end());
			}
			if (G->mSelectedVertexBufferPos == INT_MAX) {
				G->mSelectedVertexBufferPos = G->mVisitedVertexBuffers.size() - 1;
				G->mSelectedVertexBuffer = *std::prev(G->mVisitedVertexBuffers.end());
			}
			if (G->gResetSelectedVertexBufferSlotId) {
				if (!G->mVisitedVertexBuffers.empty()) {
					G->mSelectedVertexBuffer = *G->mVisitedVertexBuffers.begin();
					G->mSelectedVertexBufferPos = 0;
					G->gResetSelectedVertexBufferSlotId = false;
				}
			}
		}

		if (G->track_region_hashes) {
			ClearRegionHashesGlobalCache();
		}

		// Every presented frame, we want to take some CPU time to run our actions,
		// which enables hunting, and snapshots, and aiming overrides and other inputs
		RunFrameActions();

		if (profiling)
			Profiling::end(&profiling_state, &Profiling::present_overhead);
	}

	get_tls()->hooking_quirk_protection = true; // Present may call D3D11CreateDevice, which we may have hooked
	HRESULT hr = mOrigSwapChain1->Present(SyncInterval, Flags);
	get_tls()->hooking_quirk_protection = false;

	if (!(Flags & DXGI_PRESENT_TEST)) {
		if (profiling)
			Profiling::start(&profiling_state);

		// Run the post present command list now, which can be used to restore
		// state changed in the pre-present command list, or to perform some
		// action at the start of a frame:
		RunCommandList(mHackerDevice, mHackerContext, &G->post_present_command_list, NULL, true);

		if (profiling)
			Profiling::end(&profiling_state, &Profiling::present_overhead);
	}

	LogDebug("  returns %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetBuffer(UINT Buffer, REFIID riid, void** ppSurface)
{
	LogDebug("HackerSwapChain::GetBuffer(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(riid).c_str());

	HRESULT hr = mOrigSwapChain1->GetBuffer(Buffer, riid, ppSurface);
	LogDebug("  returns %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::SetFullscreenState(BOOL Fullscreen, IDXGIOutput* pTarget)
{
	LogInfo("HackerSwapChain::SetFullscreenState(%s@%p) called with\n", type_name(this), this);
	LogInfo("  Fullscreen = %d\n", Fullscreen);
	LogInfo("  Target = %p\n", pTarget);

	if (G->SCREEN_FULLSCREEN > 0)
	{
		if (G->SCREEN_FULLSCREEN == 2) {
			// We install this hook on demand to avoid any possible
			// issues with hooking the call when we don't need it.
			// Unconfirmed, but possibly related to:
			// https://forums.geforce.com/default/topic/685657/3d-vision/3dmigoto-now-open-source-/post/4801159/#4801159
			InstallSetWindowPosHook();
		}

		Fullscreen = true;
		LogInfo("->Fullscreen forced = %d\n", Fullscreen);
	}

	//if (pTarget)	
	//	hr = mOrigSwapChain1->SetFullscreenState(Fullscreen, pTarget->m_pOutput);
	//else
	//	hr = mOrigSwapChain1->SetFullscreenState(Fullscreen, 0);

	if (Fullscreen)
		last_fullscreen_swap_chain = mOrigSwapChain1;

	HRESULT hr = mOrigSwapChain1->SetFullscreenState(Fullscreen, pTarget);
	LogInfo("  returns %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetFullscreenState(BOOL* pFullscreen, IDXGIOutput** ppTarget)
{
	LogDebug("HackerSwapChain::GetFullscreenState(%s@%p) called\n", type_name(this), this);

	//IDXGIOutput *origOutput;
	//HRESULT hr = mOrigSwapChain1->GetFullscreenState(pFullscreen, &origOutput);
	//if (hr == S_OK)
	//{
	//	*ppTarget = IDXGIOutput::GetDirectOutput(origOutput);
	//	if (pFullscreen) LogInfo("  returns Fullscreen = %d\n", *pFullscreen);
	//	if (ppTarget) LogInfo("  returns target IDXGIOutput = %x, wrapper = %x\n", origOutput, *ppTarget);
	//}

	HRESULT hr = mOrigSwapChain1->GetFullscreenState(pFullscreen, ppTarget);
	LogDebug("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetDesc(DXGI_SWAP_CHAIN_DESC* pDesc)
{
	LogDebug("HackerSwapChain::GetDesc(%s@%p) called\n", type_name(this), this);

	HRESULT hr = mOrigSwapChain1->GetDesc(pDesc);

	if (hr == S_OK)
	{
		if (pDesc) LogDebug("  returns Windowed = %d\n", pDesc->Windowed);
		if (pDesc) LogDebug("  returns Width = %d\n", pDesc->BufferDesc.Width);
		if (pDesc) LogDebug("  returns Height = %d\n", pDesc->BufferDesc.Height);
		if (pDesc) LogDebug("  returns Refresh rate = %f\n",
			(float)pDesc->BufferDesc.RefreshRate.Numerator / (float)pDesc->BufferDesc.RefreshRate.Denominator);
	}

	LogDebug("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
	LogInfo("HackerSwapChain::ResizeBuffers(%s@%p) called\n", type_name(this), this);

	if (G->mResolutionInfo.from == GetResolutionFrom::SWAP_CHAIN)
	{
		G->mResolutionInfo.width = Width;
		G->mResolutionInfo.height = Height;
		LogInfo("  Got resolution from swap chain: %ix%i\n",
			G->mResolutionInfo.width, G->mResolutionInfo.height);
	}

	HRESULT hr = mOrigSwapChain1->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);

	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::ResizeTarget(const DXGI_MODE_DESC* pNewTargetParameters)
{
	DXGI_MODE_DESC new_desc;

	LogInfo("HackerSwapChain::ResizeTarget(%s@%p) called\n", type_name(this), this);
	LogInfo("  Width: %d, Height: %d\n", pNewTargetParameters->Width, pNewTargetParameters->Height);
	LogInfo("     Refresh rate = %f\n",
		(float)pNewTargetParameters->RefreshRate.Numerator / (float)pNewTargetParameters->RefreshRate.Denominator);

	// Historically we have only forced the refresh rate when full-screen.
	// I don't know if we ever had a good reason for that, but it
	// complicates forcing the refresh rate in games that start windowed
	// and later switch to full screen, depending on the order in which
	// the game calls ResizeTarget and SetFullscreenState so now forcing it
	// unconditionally to see how that goes. Helps Unity games work with 3D
	// TV play. If we need to restore the old behaviour for some reason,
	// check the git history, but we will need further heroics.
	//
	// UE4 does SetFullscreenState -> ResizeBuffers -> ResizeTarget
	// Unity does ResizeTarget -> SetFullscreenState -> ResizeBuffers

	memcpy(&new_desc, pNewTargetParameters, sizeof(DXGI_MODE_DESC));
	ForceDisplayMode(&new_desc);

	HRESULT hr = mOrigSwapChain1->ResizeTarget(&new_desc);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetContainingOutput(IDXGIOutput** ppOutput)
{
	LogInfo("HackerSwapChain::GetContainingOutput(%s@%p) called\n", type_name(this), this);
	HRESULT hr = mOrigSwapChain1->GetContainingOutput(ppOutput);
	LogInfo("  returns result = %#x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetFrameStatistics(DXGI_FRAME_STATISTICS* pStats)
{
	LogInfo("HackerSwapChain::GetFrameStatistics(%s@%p) called\n", type_name(this), this);
	HRESULT hr = mOrigSwapChain1->GetFrameStatistics(pStats);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetLastPresentCount(UINT* pLastPresentCount)
{
	LogInfo("HackerSwapChain::GetLastPresentCount(%s@%p) called\n", type_name(this), this);
	HRESULT hr = mOrigSwapChain1->GetLastPresentCount(pLastPresentCount);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

#pragma endregion IDXGISwapChain

#pragma region IDXGISwapChain1

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetDesc1(DXGI_SWAP_CHAIN_DESC1* pDesc)
{
	LogInfo("HackerSwapChain::GetDesc1(%s@%p) called\n", type_name(this), this);

	HRESULT hr = mOrigSwapChain1->GetDesc1(pDesc);
	if (hr == S_OK)
	{
		if (pDesc) LogInfo("  returns Stereo = %d\n", pDesc->Stereo);
		if (pDesc) LogInfo("  returns Width = %d\n", pDesc->Width);
		if (pDesc) LogInfo("  returns Height = %d\n", pDesc->Height);
	}
	LogInfo("  returns result = %x\n", hr);

	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pDesc)
{
	LogInfo("HackerSwapChain::GetFullscreenDesc(%s@%p) called\n", type_name(this), this);

	HRESULT hr = mOrigSwapChain1->GetFullscreenDesc(pDesc);
	if (hr == S_OK)
	{
		if (pDesc) LogInfo("  returns Windowed = %d\n", pDesc->Windowed);
		if (pDesc) LogInfo("  returns Refresh rate = %f\n",
			(float)pDesc->RefreshRate.Numerator / (float)pDesc->RefreshRate.Denominator);
	}
	LogInfo("  returns result = %x\n", hr);

	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetHwnd(HWND* pHwnd)
{
	LogInfo("HackerSwapChain::GetHwnd(%s@%p) called\n", type_name(this), this);
	HRESULT hr = mOrigSwapChain1->GetHwnd(pHwnd);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetCoreWindow(REFIID refiid, void** ppUnk)
{
	LogInfo("HackerSwapChain::GetCoreWindow(%s@%p) called with IID: %s\n", type_name(this), this, NameFromIID(refiid).c_str());

	HRESULT hr = mOrigSwapChain1->GetCoreWindow(refiid, ppUnk);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}


// IDXGISwapChain1 requires the platform update, but will be the default
// swap chain we build whenever possible.
//
// ToDo: never seen this in action.  Setting to always log.  Once we see
// it in action and works OK, remove the gLogDebug sets, because debug log
// is too chatty for Present calls.

HRESULT STDMETHODCALLTYPE HackerSwapChain::Present1(UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS* pPresentParameters)
{
	Profiling::State profiling_state = {0};
	gLogDebug = true;
	bool profiling = false;

	LogDebug("HackerSwapChain::Present1(%s@%p) called\n", type_name(this), this);
	LogDebug("  SyncInterval = %d\n", SyncInterval);
	LogDebug("  Flags = %d\n", PresentFlags);

	if (!(PresentFlags & DXGI_PRESENT_TEST)) {
		// Profiling::mode may change below, so make a copy
		profiling = Profiling::mode == Profiling::Mode::SUMMARY;
		if (profiling)
			Profiling::start(&profiling_state);

		// Every presented frame, we want to take some CPU time to run our actions,
		// which enables hunting, and snapshots, and aiming overrides and other inputs
		RunFrameActions();

		if (profiling)
			Profiling::end(&profiling_state, &Profiling::present_overhead);
	}

	get_tls()->hooking_quirk_protection = true; // Present may call D3D11CreateDevice, which we may have hooked
	HRESULT hr = mOrigSwapChain1->Present1(SyncInterval, PresentFlags, pPresentParameters);
	get_tls()->hooking_quirk_protection = false;

	if (!(PresentFlags & DXGI_PRESENT_TEST)) {
		if (profiling)
			Profiling::start(&profiling_state);

		// Run the post present command list now, which can be used to restore
		// state changed in the pre-present command list, or to perform some
		// action at the start of a frame:
		RunCommandList(mHackerDevice, mHackerContext, &G->post_present_command_list, NULL, true);

		if (profiling)
			Profiling::end(&profiling_state, &Profiling::present_overhead);
	}

	LogDebug("  returns %x\n", hr);

	gLogDebug = false;
	return hr;
}

BOOL STDMETHODCALLTYPE HackerSwapChain::IsTemporaryMonoSupported()
{
	LogInfo("HackerSwapChain::IsTemporaryMonoSupported(%s@%p) called\n", type_name(this), this);
	BOOL ret = mOrigSwapChain1->IsTemporaryMonoSupported();
	LogInfo("  returns %d\n", ret);
	return ret;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetRestrictToOutput(IDXGIOutput** ppRestrictToOutput)
{
	LogInfo("HackerSwapChain::GetRestrictToOutput(%s@%p) called\n", type_name(this), this);
	HRESULT hr = mOrigSwapChain1->GetRestrictToOutput(ppRestrictToOutput);
	LogInfo("  returns result = %x, handle = %p\n", hr, *ppRestrictToOutput);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::SetBackgroundColor(const DXGI_RGBA* pColor)
{
	LogInfo("HackerSwapChain::SetBackgroundColor(%s@%p) called\n", type_name(this), this);
	HRESULT hr = mOrigSwapChain1->SetBackgroundColor(pColor);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetBackgroundColor(DXGI_RGBA* pColor)
{
	LogInfo("HackerSwapChain::GetBackgroundColor(%s@%p) called\n", type_name(this), this);
	HRESULT hr = mOrigSwapChain1->GetBackgroundColor(pColor);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::SetRotation(DXGI_MODE_ROTATION Rotation)
{
	LogInfo("HackerSwapChain::SetRotation(%s@%p) called\n", type_name(this), this);
	HRESULT hr = mOrigSwapChain1->SetRotation(Rotation);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetRotation(DXGI_MODE_ROTATION* pRotation)
{
	LogInfo("HackerSwapChain::GetRotation(%s@%p) called\n", type_name(this), this);
	HRESULT hr = mOrigSwapChain1->GetRotation(pRotation);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

#pragma endregion IDXGISwapChain1

#pragma region IDXGISwapChain2

HRESULT STDMETHODCALLTYPE HackerSwapChain::SetSourceSize(UINT Width, UINT Height)
{
	LogInfo("HackerSwapChain2::SetSourceSize(%s@%p) called\n", type_name(this), this);
	assert(_interface_version >= 2);
	LogInfo("  Width = %d\n", Width);
	LogInfo("  Height = %d\n", Height);
	HRESULT hr = static_cast<IDXGISwapChain2*>(mOrigSwapChain1)->SetSourceSize(Width, Height);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetSourceSize(UINT* pWidth, UINT* pHeight)
{
	LogInfo("HackerSwapChain2::GetSourceSize(%s@%p) called\n", type_name(this), this);
	assert(_interface_version >= 2);
	HRESULT hr = static_cast<IDXGISwapChain2*>(mOrigSwapChain1)->GetSourceSize(pWidth, pHeight);
	if (pWidth) LogInfo("  returns Width = %d\n", *pWidth);
	if (pHeight) LogInfo("  returns Height = %d\n", *pHeight);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::SetMaximumFrameLatency(UINT MaxLatency)
{
	LogInfo("HackerSwapChain2::SetMaximumFrameLatency(%s@%p) called\n", type_name(this), this);
	assert(_interface_version >= 2);
	HRESULT hr = static_cast<IDXGISwapChain2*>(mOrigSwapChain1)->SetMaximumFrameLatency(MaxLatency);
	LogInfo("  MaxLatency = %d\n", MaxLatency);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetMaximumFrameLatency(UINT* pMaxLatency)
{
	LogInfo("HackerSwapChain2::GetMaximumFrameLatency(%s@%p) called\n", type_name(this), this);
	assert(_interface_version >= 2);
	HRESULT hr = static_cast<IDXGISwapChain2*>(mOrigSwapChain1)->GetMaximumFrameLatency(pMaxLatency);
	if (pMaxLatency) LogInfo("  returns MaxLatency = %d\n", *pMaxLatency);
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HANDLE  STDMETHODCALLTYPE HackerSwapChain::GetFrameLatencyWaitableObject()
{
	LogInfo("HackerSwapChain2::GetFrameLatencyWaitableObject(%s@%p) called\n", type_name(this), this);
	assert(_interface_version >= 2);
	HANDLE h = static_cast<IDXGISwapChain2*>(mOrigSwapChain1)->GetFrameLatencyWaitableObject();
	if (h)
		LogInfo("  returns HANDLE = %p\n", h);
	else
		LogInfo("  returns HANDLE = nullptr\n");
	return h;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::SetMatrixTransform(const DXGI_MATRIX_3X2_F* pMatrix)
{
	LogInfo("HackerSwapChain2::SetMatrixTransform(%s@%p) called\n", type_name(this), this);
	assert(_interface_version >= 2);
	HRESULT hr = static_cast<IDXGISwapChain2*>(mOrigSwapChain1)->SetMatrixTransform(pMatrix);
	if (pMatrix)
		LogInfo("  Matrix = [[%f, %f], [%f, %f], [%f, %f]]\n", pMatrix->_11, pMatrix->_12, pMatrix->_21, pMatrix->_22, pMatrix->_31, pMatrix->_32);
	else
		LogInfo("  Matrix = nullptr\n");
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::GetMatrixTransform(DXGI_MATRIX_3X2_F* pMatrix)
{
	LogInfo("HackerSwapChain2::GetMatrixTransform(%s@%p) called\n", type_name(this), this);
	assert(_interface_version >= 2);
	HRESULT hr = static_cast<IDXGISwapChain2*>(mOrigSwapChain1)->GetMatrixTransform(pMatrix);
	if (hr == S_OK)
	{
		if (pMatrix)
			LogInfo("  Matrix = [[%f, %f], [%f, %f], [%f, %f]]\n", pMatrix->_11, pMatrix->_12, pMatrix->_21, pMatrix->_22, pMatrix->_31, pMatrix->_32);
		else
			LogInfo("  Matrix = nullptr\n");
	}
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

#pragma endregion IDXGISwapChain2

#pragma region IDXGISwapChain3

UINT STDMETHODCALLTYPE HackerSwapChain::GetCurrentBackBufferIndex()
{
	LogInfo("HackerSwapChain3::GetCurrentBackBufferIndex(%s@%p) called\n", type_name(this), this);
	assert(_interface_version >= 3);
	UINT index = static_cast<IDXGISwapChain3*>(mOrigSwapChain1)->GetCurrentBackBufferIndex();
	LogInfo("  returns index = %u\n", index);
	return index;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE ColorSpace, UINT* pColorSpaceSupport)
{
	LogInfo("HackerSwapChain3::CheckColorSpaceSupport(%s@%p) called\n", type_name(this), this);
	assert(_interface_version >= 3);
	HRESULT hr = static_cast<IDXGISwapChain3*>(mOrigSwapChain1)->CheckColorSpaceSupport(ColorSpace, pColorSpaceSupport);
	LogInfo("  ColorSpace = %d\n", (int)ColorSpace);
	if (hr == S_OK)
	{
		if (pColorSpaceSupport) LogInfo("  Support flags = 0x%08X\n", *pColorSpaceSupport);
	}
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::SetColorSpace1(DXGI_COLOR_SPACE_TYPE ColorSpace)
{
	LogInfo("HackerSwapChain3::SetColorSpace1(%s@%p) called\n", type_name(this), this);
	assert(_interface_version >= 3);

	HRESULT hr = static_cast<IDXGISwapChain3*>(mOrigSwapChain1)->SetColorSpace1(ColorSpace);
	LogInfo("  ColorSpace = %d\n", (int)ColorSpace);

	LogInfo("  returns result = %x\n", hr);
	return hr;
}

HRESULT STDMETHODCALLTYPE HackerSwapChain::ResizeBuffers1(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags, const UINT* pCreationNodeMask, IUnknown* const* ppPresentQueue)
{
	LogInfo("HackerSwapChain3::ResizeBuffers1(%s@%p) called\n", type_name(this), this);
	assert(_interface_version >= 3);

	HRESULT hr = static_cast<IDXGISwapChain3*>(mOrigSwapChain1)->ResizeBuffers1(BufferCount, Width, Height, NewFormat, SwapChainFlags, pCreationNodeMask, ppPresentQueue);

	LogInfo("  BufferCount = %d\n", (int)BufferCount);
	LogInfo("  Width = %d\n", (int)Width);
	LogInfo("  Height = %d\n", (int)Height);
	LogInfo("  NewFormat = %d\n", (int)NewFormat);
	LogInfo("  SwapChainFlags = 0x%08X\n", SwapChainFlags);
	if (pCreationNodeMask)
		LogInfo("  CreationNodeMask = 0x%08X\n", *pCreationNodeMask);
	else
		LogInfo("  CreationNodeMask = nullptr\n");
	if (ppPresentQueue && *ppPresentQueue)
		LogInfo("  PresentQueue ptr = %p\n", *ppPresentQueue);
	else
		LogInfo("  PresentQueue =  nullptr\n");
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

#pragma endregion IDXGISwapChain3

#pragma region IDXGISwapChain4

HRESULT STDMETHODCALLTYPE HackerSwapChain::SetHDRMetaData(DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData)
{
	LogInfo("HackerSwapChain4::SetHDRMetaData(%s@%p) called\n", type_name(this), this);
	HRESULT hr = static_cast<IDXGISwapChain4*>(mOrigSwapChain1)->SetHDRMetaData(Type, Size, pMetaData);
	LogInfo("  Type = %d\n", (int)Type);
	LogInfo("  Size = %d\n", (int)Size);
	if (pMetaData)
		LogInfo("  MetaData ptr = %p\n", pMetaData);
	else
		LogInfo("  MetaData =  nullptr\n");
	LogInfo("  returns result = %x\n", hr);
	return hr;
}

#pragma endregion IDXGISwapChain4