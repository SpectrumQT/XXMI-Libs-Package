#include "../vk/shim/VkShimBridge.h"
#include "Dx12Hooks.h"

#include <vector>

#include "Bridge.h"
#include "Dx12Common.h"
#include "Dx12CommandQueue.h"
#include "Dx12Device.h"
#include "Dx12SwapChain.h"
#include "FrameBoundary.h"
#include "ResourceTracker.h"

#include "util.h"
#include "../D3D11Wrapper.h"
#include "../HookSupport.h"
#include "../Globals.h"
#include "../HookedDXGI.h"

static PFN_D3D12_CREATE_DEVICE fnOrigD3D12CreateDevice;
static PFN_D3D12_GET_INTERFACE fnOrigD3D12GetInterface;

static bool dx12_enabled()
{
	InitCommon();

	return G->bIntendedTargetExe && G->extended_rendering;
}

// The debug layer has to be enabled before the device is created. What it has
// to say is collected from the device's info queue, see Dx12LogDebugMessages.
static void enable_debug_layer()
{
	static bool enabled;
	HRESULT (WINAPI *get_debug_interface)(REFIID, void**);
	ID3D12Debug *debug = NULL;

	if (enabled || !dx12_enabled() || !G->dx12_debug_layer)
		return;
	enabled = true;

	*(FARPROC*)&get_debug_interface = GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12GetDebugInterface");
	if (!get_debug_interface || FAILED(get_debug_interface(IID_PPV_ARGS(&debug)))) {
		Dx12LogInfo("*** dx12_debug_layer: the debug layer is not available, it comes with the Graphics Tools optional feature of Windows\n");
		return;
	}

	debug->EnableDebugLayer();
	debug->Release();
	Dx12LogInfo("dx12_debug_layer: debug layer enabled\n");
}

// With dx12_dred, or for a Vulkan game with vk_dump_hashes: the device then
// keeps a record of where its queues were and of the memory a page fault was
// in, for Dx12NoteDred. Like the debug layer, only before the device is
// created.
static void enable_dred()
{
	static bool enabled;
	HRESULT (WINAPI *get_debug_interface)(REFIID, void**);
	ID3D12DeviceRemovedExtendedDataSettings *settings = NULL;
	ID3D12DeviceRemovedExtendedDataSettings1 *settings1;

	if (enabled || !dx12_enabled() || (!G->dx12_dred && !G->vk_dump_hashes))
		return;
	enabled = true;

	*(FARPROC*)&get_debug_interface = GetProcAddress(GetModuleHandleW(L"d3d12.dll"), "D3D12GetDebugInterface");
	if (!get_debug_interface || FAILED(get_debug_interface(IID_PPV_ARGS(&settings)))) {
		Dx12LogInfo("*** DRED is not available\n");
		return;
	}
	settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
	settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
	if (SUCCEEDED(settings->QueryInterface(IID_PPV_ARGS(&settings1)))) {
		settings1->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
		settings1->Release();
	}
	settings->Release();
	Dx12LogInfo("DRED enabled\n");
}

static void log_device_created(const char *func, IUnknown *adapter, D3D_FEATURE_LEVEL feature_level,
		REFIID riid, void **ppDevice, HRESULT hr)
{
	// Engines test for D3D12 support by asking for a device without
	// providing anywhere to return it.
	if (!ppDevice) {
		Dx12LogDebug("%s support check (adapter=%p, feature level=0x%x, riid=%s) = 0x%x\n",
			func, adapter, feature_level, NameFromIID(riid).c_str(), hr);
		return;
	}

	Dx12LogInfo("%s(adapter=%p, feature level=0x%x, riid=%s) = 0x%x, device=%p\n",
		func, adapter, feature_level, NameFromIID(riid).c_str(), hr, SUCCEEDED(hr) ? *ppDevice : NULL);
}

static void device_created(const char *func, IUnknown *adapter, D3D_FEATURE_LEVEL feature_level,
		REFIID riid, void **ppDevice, HRESULT hr)
{
	if (!dx12_enabled())
		return;

	log_device_created(func, adapter, feature_level, riid, ppDevice, hr);

	if (FAILED(hr) || !ppDevice || !*ppDevice)
		return;

	// Set while we are inside a call into DXGI or D3D11, where a device
	// is being created for the runtime's own use (D3D11On12) or for a
	// driver layer, neither of which expects our proxy.
	if (get_tls()->hooking_quirk_protection) {
		Dx12LogInfo("  Created from inside another hooked call, not wrapping\n");
		return;
	}

	if (Dx12IsD3D11Game()) {
		Dx12LogInfo("  The game presents with D3D11, not wrapping\n");
		return;
	}

	// The driver's own device for presenting Vulkan through DXGI. Its
	// submission thread must not wait on the shim lock, which the native
	// backend holds while it waits for Vulkan work behind that thread.
	if (VkShimDeviceActive()) {
		Dx12LogInfo("  A Vulkan device uses the native backend, not wrapping\n");
		return;
	}

	Dx12WrapDevice(riid, ppDevice);

	DXGI_ADAPTER_DESC desc = {};
	IDXGIAdapter *dxgi_adapter = NULL;
	if (adapter && SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(&dxgi_adapter)))) {
		dxgi_adapter->GetDesc(&desc);
		dxgi_adapter->Release();
	}
	Dx12HookLatencyMarkers(desc.VendorId);
}

// -----------------------------------------------------------------------------
// With the Agility SDK a game can create its device through
// ID3D12DeviceFactory instead of D3D12CreateDevice. The factory comes from
// D3D12GetInterface, either directly or via ID3D12SDKConfiguration1, and
// neither interface has an export we could hook, so their vtables are patched
// when we first see them.
//
// Every D3D12Core.dll in the process (the system one and any the game ships)
// has its own factory class, so the original method is remembered per vtable.

struct VtblPatch {
	void **vtbl;
	void *orig;
};

struct VtblPatchTable {
	const char *name;
	unsigned slot;
	void *hook;
	VtblPatch patches[4];
	unsigned count;
};

static SRWLOCK vtbl_patch_lock = SRWLOCK_INIT;

static void patch_vtable(VtblPatchTable *table, IUnknown *object)
{
	void **vtbl = *(void***)object;
	VtblPatch *patch;
	unsigned i;

	AcquireSRWLockExclusive(&vtbl_patch_lock);

	for (i = 0; i < table->count; i++) {
		if (table->patches[i].vtbl == vtbl)
			goto out_unlock;
	}

	if (table->count == ARRAYSIZE(table->patches)) {
		Dx12LogInfo("*** Too many different vtables for %s, not hooking %p\n", table->name, vtbl);
		goto out_unlock;
	}

	patch = &table->patches[table->count];
	patch->orig = NULL;
	hook_vtable_slot(table->name, &vtbl[table->slot], table->hook, &patch->orig);
	if (patch->orig) {
		patch->vtbl = vtbl;
		table->count++;
	}

out_unlock:
	ReleaseSRWLockExclusive(&vtbl_patch_lock);
}

static void* orig_method(VtblPatchTable *table, void *object)
{
	void **vtbl = *(void***)object;
	void *orig = NULL;
	unsigned i;

	AcquireSRWLockShared(&vtbl_patch_lock);
	for (i = 0; i < table->count; i++) {
		if (table->patches[i].vtbl == vtbl) {
			orig = table->patches[i].orig;
			break;
		}
	}
	ReleaseSRWLockShared(&vtbl_patch_lock);

	return orig;
}

static HRESULT STDMETHODCALLTYPE Hooked_DeviceFactory_CreateDevice(ID3D12DeviceFactory *This,
		IUnknown *adapter, D3D_FEATURE_LEVEL FeatureLevel, REFIID riid, void **ppvDevice);
static HRESULT STDMETHODCALLTYPE Hooked_SDKConfiguration1_CreateDeviceFactory(ID3D12SDKConfiguration1 *This,
		UINT SDKVersion, LPCSTR SDKPath, REFIID riid, void **ppvFactory);

// Slots are counted from IUnknown::QueryInterface at 0. The device factory
// in the 10.0.22621 SDK headers is a preview that lacks the feature level
// argument of CreateDevice, these hooks follow the released interface.
static VtblPatchTable device_factory_create_device = {
	"ID3D12DeviceFactory::CreateDevice", 9, Hooked_DeviceFactory_CreateDevice
};
static VtblPatchTable sdk_configuration_create_device_factory = {
	"ID3D12SDKConfiguration1::CreateDeviceFactory", 4, Hooked_SDKConfiguration1_CreateDeviceFactory
};

static void hook_device_factory(IUnknown *unknown)
{
	ID3D12DeviceFactory *factory = NULL;

	if (FAILED(unknown->QueryInterface(IID_PPV_ARGS(&factory))))
		return;

	patch_vtable(&device_factory_create_device, factory);
	factory->Release();
}

static void hook_sdk_configuration(IUnknown *unknown)
{
	ID3D12SDKConfiguration1 *config = NULL;

	if (FAILED(unknown->QueryInterface(IID_PPV_ARGS(&config))))
		return;

	patch_vtable(&sdk_configuration_create_device_factory, config);
	config->Release();
}

static HRESULT STDMETHODCALLTYPE Hooked_DeviceFactory_CreateDevice(ID3D12DeviceFactory *This,
		IUnknown *adapter, D3D_FEATURE_LEVEL FeatureLevel, REFIID riid, void **ppvDevice)
{
	typedef HRESULT (STDMETHODCALLTYPE *CreateDevice_t)(ID3D12DeviceFactory*, IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
	CreateDevice_t orig = (CreateDevice_t)orig_method(&device_factory_create_device, This);
	HRESULT hr;

	if (!orig) {
		Dx12LogInfo("*** ID3D12DeviceFactory::CreateDevice called on unknown vtable of %p\n", This);
		return E_FAIL;
	}

	enable_debug_layer();
	enable_dred();
	hr = orig(This, adapter, FeatureLevel, riid, ppvDevice);
	device_created("ID3D12DeviceFactory::CreateDevice", adapter, FeatureLevel, riid, ppvDevice, hr);

	return hr;
}

static HRESULT STDMETHODCALLTYPE Hooked_SDKConfiguration1_CreateDeviceFactory(ID3D12SDKConfiguration1 *This,
		UINT SDKVersion, LPCSTR SDKPath, REFIID riid, void **ppvFactory)
{
	typedef HRESULT (STDMETHODCALLTYPE *CreateDeviceFactory_t)(ID3D12SDKConfiguration1*, UINT, LPCSTR, REFIID, void**);
	CreateDeviceFactory_t orig = (CreateDeviceFactory_t)orig_method(&sdk_configuration_create_device_factory, This);
	HRESULT hr;

	if (!orig) {
		Dx12LogInfo("*** ID3D12SDKConfiguration1::CreateDeviceFactory called on unknown vtable of %p\n", This);
		return E_FAIL;
	}

	hr = orig(This, SDKVersion, SDKPath, riid, ppvFactory);
	if (FAILED(hr) || !ppvFactory || !*ppvFactory || !dx12_enabled())
		return hr;

	Dx12LogInfo("ID3D12SDKConfiguration1::CreateDeviceFactory(SDKVersion=%u, SDKPath=%s, riid=%s) = %p\n",
		SDKVersion, SDKPath ? SDKPath : "", NameFromIID(riid).c_str(), *ppvFactory);
	hook_device_factory((IUnknown*)*ppvFactory);

	return hr;
}

// -----------------------------------------------------------------------------

static HRESULT WINAPI Hooked_D3D12CreateDevice(IUnknown *pAdapter, D3D_FEATURE_LEVEL MinimumFeatureLevel,
		REFIID riid, void **ppDevice)
{
	HRESULT hr;

	enable_debug_layer();
	enable_dred();
	hr = fnOrigD3D12CreateDevice(pAdapter, MinimumFeatureLevel, riid, ppDevice);

	device_created("D3D12CreateDevice", pAdapter, MinimumFeatureLevel, riid, ppDevice, hr);

	return hr;
}

static HRESULT WINAPI Hooked_D3D12GetInterface(REFCLSID rclsid, REFIID riid, void **ppv)
{
	HRESULT hr = fnOrigD3D12GetInterface(rclsid, riid, ppv);

	if (FAILED(hr) || !ppv || !*ppv || !dx12_enabled())
		return hr;

	Dx12LogInfo("D3D12GetInterface(rclsid=%s, riid=%s) = %p\n",
		NameFromIID(rclsid).c_str(), NameFromIID(riid).c_str(), *ppv);

	if (rclsid == CLSID_D3D12DeviceFactory)
		hook_device_factory((IUnknown*)*ppv);
	else if (rclsid == CLSID_D3D12SDKConfiguration)
		hook_sdk_configuration((IUnknown*)*ppv);

	return hr;
}

HRESULT Dx12D3D11On12CreateDevice(PFN_D3D11ON12_CREATE_DEVICE orig, bool rtss_queue_recovery, IUnknown *pDevice, UINT Flags,
		const D3D_FEATURE_LEVEL *pFeatureLevels, UINT FeatureLevels, IUnknown *const *ppCommandQueues,
		UINT NumQueues, UINT NodeMask, ID3D11Device **ppDevice, ID3D11DeviceContext **ppImmediateContext,
		D3D_FEATURE_LEVEL *pChosenFeatureLevel)
{
	Dx12Device *device;
	std::vector<Dx12CommandQueue*> proxies;
	std::vector<IUnknown*> queues;
	std::vector<ID3D12CommandQueue*> replacements;
	ID3D12CommandQueue *present_queue = NULL;
	HRESULT hr = S_OK;
	UINT i;

	// Checked before anything is called on them, see Dx12KeepGone
	if (Dx12IsGone(pDevice)) {
		Dx12LogInfo("*** D3D11On12CreateDevice refused: device %p was destroyed\n", pDevice);
		return E_INVALIDARG;
	}

	device = Dx12QueryProxy<Dx12Device>(pDevice);
	if (device)
		pDevice = device->mOrig;

	if (ppCommandQueues) {
		for (i = 0; i < NumQueues; i++) {
			Dx12CommandQueue *proxy;

			// RTSS keeps the queue of a swap chain the game has since made
			// again, and draws its OSD only on a device made on the queue
			// presenting now
			if (Dx12IsGone(ppCommandQueues[i])) {
				if (rtss_queue_recovery) {
					Dx12ShimLock();
					if (dx12_shim && dx12_shim->device == pDevice) {
						present_queue = dx12_shim->queue;
						present_queue->AddRef();
					}
					Dx12ShimUnlock();
				}
				if (!present_queue) {
					Dx12LogInfo("*** D3D11On12CreateDevice refused: queue %p was destroyed\n", ppCommandQueues[i]);
					hr = E_INVALIDARG;
					break;
				}
				Dx12LogInfo("*** D3D11On12CreateDevice: queue %p was destroyed, using ID3D12CommandQueue %p the swap chain presents on\n",
					ppCommandQueues[i], present_queue);
				queues.push_back(present_queue);
				continue;
			}
			proxy = Dx12QueryProxy<Dx12CommandQueue>(ppCommandQueues[i]);
			IUnknown *queue = proxy ? proxy->mOrig : ppCommandQueues[i];
			// It also keeps the real queue of a swap chain the game has
			// since made again. In ZZZ with frame generation the device
			// was removed (DXGI_ERROR_ACCESS_DENIED) right after RTSS
			// made its device on that queue.
			ID3D12CommandQueue *replacement = rtss_queue_recovery
				? Dx12SwapChainQueueReplacing((ID3D12Device*)pDevice, (ID3D12CommandQueue*)queue) : nullptr;
			if (replacement) {
				Dx12LogInfo("*** D3D11On12CreateDevice: no swap chain presents on ID3D12CommandQueue %p any more, using ID3D12CommandQueue %p of the newest one\n",
					queue, replacement);
				replacements.push_back(replacement);
				queue = replacement;
			}
			queues.push_back(queue);
			if (proxy)
				proxies.push_back(proxy);
		}
		ppCommandQueues = queues.data();
	}

	if (LogFile) {
		ID3D12Device *shim_device = NULL;
		ID3D12CommandQueue *shim_queue = NULL;
		Dx12ShimLock();
		if (dx12_shim) {
			shim_device = dx12_shim->device;
			shim_queue = dx12_shim->queue;
		}
		Dx12ShimUnlock();
		Dx12LogInfo("D3D11On12CreateDevice: ID3D12Device %p (%s, %s the device of the mods), flags 0x%x, %u queues, frame %u, the swap chain presenting on ID3D12CommandQueue %p\n",
			pDevice, device ? "through its proxy" : "no proxy", pDevice == shim_device ? "is" : "is not",
			Flags, NumQueues, dx12_frame, shim_queue);
		for (i = 0; ppCommandQueues && SUCCEEDED(hr) && i < NumQueues; i++) {
			D3D12_COMMAND_QUEUE_DESC desc = {};
			ID3D12CommandQueue *queue = NULL;
			if (SUCCEEDED(ppCommandQueues[i]->QueryInterface(IID_PPV_ARGS(&queue)))) {
				desc = queue->GetDesc();
				queue->Release();
			}
			Dx12LogInfo("D3D11On12CreateDevice:   queue %u: ID3D12CommandQueue %p, type %d, %s the queue the swap chain presents on\n",
				i, ppCommandQueues[i], desc.Type, ppCommandQueues[i] == shim_queue ? "is" : "is not");
		}
	}

	if (SUCCEEDED(hr))
		hr = orig(pDevice, Flags, pFeatureLevels, FeatureLevels, ppCommandQueues, NumQueues, NodeMask,
			ppDevice, ppImmediateContext, pChosenFeatureLevel);

	if (LogFile) {
		ID3D12Device *d3d12 = NULL;
		HRESULT removed = E_NOINTERFACE;
		if (pDevice && SUCCEEDED(pDevice->QueryInterface(IID_PPV_ARGS(&d3d12)))) {
			removed = d3d12->GetDeviceRemovedReason();
			d3d12->Release();
		}
		Dx12LogInfo("D3D11On12CreateDevice: returned 0x%x, ID3D11Device %p, device removed reason afterwards 0x%x\n",
			hr, ppDevice ? *ppDevice : NULL, removed);
	}

	for (Dx12CommandQueue *proxy : proxies)
		proxy->Release();
	for (ID3D12CommandQueue *replacement : replacements)
		replacement->Release();
	if (present_queue)
		present_queue->Release();
	if (device)
		device->Release();

	return hr;
}

static FunctionHook create_device_hook = { "D3D12CreateDevice", (void**)&fnOrigD3D12CreateDevice, (void*)Hooked_D3D12CreateDevice };
static FunctionHook get_interface_hook = { "D3D12GetInterface", (void**)&fnOrigD3D12GetInterface, (void*)Hooked_D3D12GetInterface };
static std::atomic<bool> exports_hooked;

void Dx12HookExports()
{
	if (dx12_unloading || exports_hooked)
		return;
	HMODULE d3d12 = PinExecutableModule(L"d3d12.dll");
	if (!d3d12 || !AcquireExportHookLock())
		return;

	if (!exports_hooked) {
		auto create_device = ResolvePinnedExport(d3d12, "D3D12CreateDevice");
		bool queued = create_device.address && CreateFunctionHook(&create_device_hook, create_device.address);
		// Older Windows 10 builds have no device factory.
		auto get_interface = ResolvePinnedExport(d3d12, "D3D12GetInterface");
		if (get_interface.declared)
			queued &= get_interface.address && CreateFunctionHook(&get_interface_hook, get_interface.address);
		exports_hooked = ApplyFunctionHooks() && queued;
	}
	ReleaseHookLock();
}
