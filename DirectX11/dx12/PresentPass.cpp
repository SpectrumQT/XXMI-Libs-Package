#include "FrameDriver.h"

#include "Bridge.h"
#include "DeviceRemoved.h"
#include "DrawPath.h"
#include "Dxc.h"
#include "Dx12CommandQueue.h"
#include "Dx12Device.h"
#include "Dx12SwapChain.h"
#include "FrameBoundary.h"
#include "RayTrace.h"
#include "RasterCapture.h"
#include "ShimObjects.h"
#include "ShimPipeline.h"

#include "../globals.h"
#include "../IniHandler.h"
#include "util.h"
#include "../HackerContext.h"
#include "../HackerDevice.h"
#include "../Overlay.h"

class Dx12Presenter final : public FramePresenter {
public:
	Dx12SwapChain *chain{};
	bool usable() const override { return !chain->Resizing(); }
	bool select_buffer(bool post) override;
	bool resolution(UINT &width, UINT &height) override;
	SubmittedDraws take_submitted_draws() override {
		return chain->mQueue->mDevice->mSubmittedDraws.exchange({}, std::memory_order_relaxed);
	}
	ID3D11Resource *back_buffer() override;
	bool buffer_usable(const ShimResource *resource) const override;
	bool buffer_used() const override;
	void submit(bool post) override;
	void refresh_markers() override { Dx12HookLatencyMarkers(0); }
	void prepare_pipelines() override { Dx12ShimMakeComputePipelinesAhead(); }
	void frame_ended() override {
		chain->mQueue->mDevice->mShaderRecovery->run();
		Dx12DrawPathFrameEnded();
	}
	void frame_presented() override { Dx12ShimFramePresented(); }
};
static Dx12Presenter presenter;

// Wrappers of the swap chain's buffers by index. The engine may hold on to
// them and to views of them for as long as it likes, so they do not keep the
// buffers alive: the game could never resize its swap chain otherwise. When
// the buffers go, the wrappers are left without a resource.
static ShimTexture2D *back_buffers[DXGI_MAX_SWAP_CHAIN_BUFFERS];
static ID3D12Resource *suspended_buffers[DXGI_MAX_SWAP_CHAIN_BUFFERS];

ID3D11Resource* Dx12Presenter::back_buffer()
{
	ID3D12Resource *buffer;
	UINT index;

	// Every swap chain that can present for D3D12 is an IDXGISwapChain3
	if (chain->mVersion < 3 || chain->Resizing())
		return NULL;

	index = phase_buffer != UINT_MAX ? phase_buffer : chain->mOrig->GetCurrentBackBufferIndex();
	if (index >= ARRAYSIZE(back_buffers))
		return NULL;
	ID3D12CommandQueue *queue = chain->PresentQueue(index);
	if (!queue || queue != dx12_shim->queue)
		return NULL;

	if (!back_buffers[index]) {
		if (FAILED(chain->mOrig->GetBuffer(index, IID_PPV_ARGS(&buffer))))
			return NULL;
		// Between frames is the only time we record anything that
		// can use it, and then it is in the state to be presented in
		back_buffers[index] = ShimWrapTexture2D(buffer, D3D12_RESOURCE_STATE_PRESENT);
		back_buffers[index]->r.present_queue = queue;
		buffer->Release();
	}

	back_buffers[index]->AddRef();
	return back_buffers[index];
}

bool Dx12Presenter::buffer_usable(const ShimResource *resource) const
{
	return phase_buffer < ARRAYSIZE(back_buffers)
		&& back_buffers[phase_buffer] && &back_buffers[phase_buffer]->r == resource;
}

static bool needs_present_state(const ShimTexture2D *buffer)
{
	return buffer && buffer->r.resource
		&& (buffer->r.state != D3D12_RESOURCE_STATE_PRESENT || !buffer->r.subresource_states.empty());
}

static void restore_present_state()
{
	for (ShimTexture2D *buffer : back_buffers) {
		if (needs_present_state(buffer))
			Dx12ShimSetState(&buffer->r, D3D12_RESOURCE_STATE_PRESENT);
	}
}

void Dx12Presenter::submit(bool post)
{
	if (!post)
		Dx12RasterLog::Capture::Present(*this);
	restore_present_state();
	Dx12ShimSubmit();
	Dx12LogDebugMessages();
}

HRESULT Dx12SwapChainBuffersIdle(Dx12SwapChain *swap_chain)
{
	Dx12ShimLock();
	HRESULT hr = S_OK;
	if (swap_chain == presenter.chain) {
		restore_present_state();
		hr = Dx12ShimSubmitAndWait();
		Dx12LogDebugMessages();
	}
	Dx12ShimUnlock();
	return hr;
}

void Dx12SwapChainBuffersSuspended(Dx12SwapChain *swap_chain)
{
	if (swap_chain != presenter.chain)
		return;
	for (UINT i = 0; i < ARRAYSIZE(back_buffers); i++) {
		if (auto *buffer = back_buffers[i]) {
			suspended_buffers[i] = buffer->r.resource;
			buffer->r.resource = nullptr;
			buffer->r.touched_epoch = 0;
		}
	}
}

static void discard_back_buffers(Dx12SwapChain *swap_chain, bool restore)
{
	for (UINT i = 0; i < ARRAYSIZE(back_buffers); i++) {
		ShimTexture2D *&buffer = back_buffers[i];
		ID3D12Resource *previous = suspended_buffers[i];
		suspended_buffers[i] = nullptr;
		if (!buffer)
			continue;
		// Existing views can be used again only if DXGI kept the same buffer.
		ID3D12Resource *current;
		if (restore && previous && SUCCEEDED(swap_chain->mOrig->GetBuffer(i, IID_PPV_ARGS(&current)))) {
			if (current == previous)
				buffer->r.resource = current;
			current->Release();
			if (buffer->r.resource)
				continue;
		}
		buffer->r.resource = NULL;
		buffer->r.present_queue = nullptr;
		buffer->Release();
		buffer = NULL;
	}
}

void Dx12SwapChainBuffersResized(Dx12SwapChain *swap_chain, HRESULT hr)
{
	if (swap_chain != presenter.chain)
		return;
	discard_back_buffers(swap_chain, FAILED(hr) && SUCCEEDED(swap_chain->mQueue->mDevice->mOrig->GetDeviceRemovedReason()));
	if (SUCCEEDED(hr))
		FramePresenterResized();
}

void Dx12SwapChainBuffersReleased(Dx12SwapChain *swap_chain)
{
	Dx12ShimLock();
	if (swap_chain == presenter.chain) {
		Dx12RasterLog::Capture::Reset();
		discard_back_buffers(swap_chain, false);
		FramePresenterReleased(&presenter);
		presenter.chain = nullptr;
		presenter.window.hwnd = nullptr;
	}
	Dx12ShimUnlock();
}

bool Dx12Presenter::select_buffer(bool post)
{
	auto *swap_chain = chain;
	if (!post && chain->mQueue->mOrig->GetDesc().NodeMask > 1)
		return false;
	if (swap_chain->mVersion < 3 || swap_chain->Resizing())
		return false;
	const UINT index = swap_chain->mOrig->GetCurrentBackBufferIndex();
	ID3D12CommandQueue *queue = swap_chain->PresentQueue(index);
	if (!queue)
		return false;
	if (!dx12_shim && !Dx12ShimCreate(swap_chain->mQueue->mDevice, swap_chain->mQueue, swap_chain->mHardwareAdapter))
		return false;
	if (swap_chain->mQueue->mDevice->mOrig != dx12_shim->device || !Dx12ShimSetQueue(queue))
		return false;
	phase_buffer = index;
	return true;
}

bool Dx12Presenter::resolution(UINT &width, UINT &height)
{
	DXGI_SWAP_CHAIN_DESC desc;
	if (FAILED(chain->mOrig->GetDesc(&desc)))
		return false;
	window.hwnd = desc.OutputWindow;
	window.swap_chain = chain->mOrig;
	width = desc.BufferDesc.Width;
	height = desc.BufferDesc.Height;
	return true;
}

// Whether a command list that ran since submit() used a buffer of the swap
// chain: those are in the state to be presented in until then
bool Dx12Presenter::buffer_used() const
{
	for (ShimTexture2D *buffer : back_buffers) {
		if (needs_present_state(buffer))
			return true;
	}
	return false;
}

// The engine's overlay, drawing through the shim to the buffer about to be
// presented. Only made once there is something to show.
static Overlay *overlay;

bool Dx12DrawOverlay()
{
	static ULONGLONG retry_at;

	// Within a draw of the game what the context draws goes to the game's
	// list with the game's pipeline, which the overlay's shaders are not for
	if (!dx12_shim || Dx12InDrawScope() || !OverlayHasAnythingToDraw())
		return false;
	// The overlay's shaders need SPIR-V there
	if (ShimNative() && !Dx12DxcAvailable())
		return false;

	if (!overlay) {
		// Not every frame: what failed may take a while to pass
		if (GetTickCount64() < retry_at)
			return false;
		try {
			overlay = new Overlay(dx12_shim->hacker_device, dx12_shim->hacker_context, NULL);
		} catch (...) {
			Dx12LogInfo("*** Failed to create the overlay, trying again in a while\n");
			retry_at = GetTickCount64() + 5000;
			return false;
		}
	}
	return overlay->DrawOverlay();
}

uint64_t Dx12PresentBegin(Dx12SwapChain *swap_chain)
{
	// The Vulkan present may be waiting under the shim lock for work of
	// this driver's DXGI presentation thread.
	if (ShimNative())
		return 0;
	Dx12ShimLock();
	uint64_t serial = 0;
	if (!presenter.chain || presenter.chain == swap_chain) {
		bool first = !presenter.chain;
		presenter.chain = swap_chain;
		Dx12ApplySkinDetections(swap_chain->mQueue->mDevice);
		serial = FramePresentBegin(&presenter);
		if (first && !serial)
			presenter.chain = nullptr;
	}
	if (!dx12_shim && !G->gConfigInitialized
	    && (GetSystemTicks() - G->ticks_at_launch) / 1'000'000.0f > G->gConfigInitializationDelay)
		LoadSkippedIncludes();
	Dx12ShimUnlock();
	return serial;
}

void Dx12PresentEnd(Dx12SwapChain *swap_chain, uint64_t serial, HRESULT result)
{
	Dx12ShimLock();
	FramePresentEnd(swap_chain == presenter.chain ? &presenter : nullptr, serial, result);
	Dx12ShimUnlock();
}
