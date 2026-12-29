#include "FrameBoundary.h"

#include <cstddef>

#include "Bridge.h"
#include "Dx12Common.h"

#include "../HookSupport.h"

// The game's PRESENT_START marks a rendered frame regardless of the number
// of pictures frame generation presents for it. Streamline sets it through the
// same NVAPI function, which is hooked where it is rather than where
// nvapi_QueryInterface hands it out, so callers that looked it up before us
// are seen too.

namespace {

typedef void *(__cdecl *NvApiQueryInterface)(unsigned int id);
typedef int (__cdecl *NvApiSetLatencyMarker)(IUnknown *device, void *params);

const unsigned int NVAPI_D3D_SET_LATENCY_MARKER = 0xD9984C05;
const uint32_t NVIDIA_VENDOR_ID = 0x10DE;

// NV_LATENCY_MARKER_PARAMS_V1
struct LatencyMarkerParams {
	uint32_t version;
	uint64_t frame_id;
	uint32_t marker_type;
	uint8_t reserved[64];
};
static_assert(offsetof(LatencyMarkerParams, frame_id) == 8, "NV_LATENCY_MARKER_PARAMS layout");
static_assert(offsetof(LatencyMarkerParams, marker_type) == 16, "NV_LATENCY_MARKER_PARAMS layout");
static_assert(sizeof(LatencyMarkerParams) == 88, "NV_LATENCY_MARKER_PARAMS layout");

// NV_LATENCY_MARKER_TYPE
const uint32_t PRESENT_START = 4;

int __cdecl hooked_set_latency_marker(IUnknown *device, void *params);

NvApiSetLatencyMarker orig_set_latency_marker;
FunctionHook set_latency_marker_hook = { "NvAPI_D3D_SetLatencyMarker", (void**)&orig_set_latency_marker, (void*)hooked_set_latency_marker };
volatile LONG hooked;

int __cdecl hooked_set_latency_marker(IUnknown *device, void *params)
{
	const int status = orig_set_latency_marker(device, params);
	const LatencyMarkerParams *marker = (const LatencyMarkerParams*)params;

	// The low 16 bits of version are the size of the structure
	if (status == 0 && marker && (marker->version & 0xffff) >= offsetof(LatencyMarkerParams, reserved)
	    && marker->marker_type == PRESENT_START && !Dx12PresentScope::active()) {
		Dx12ShimLock();
		Dx12FrameBoundary(FrameBoundarySource::D3D_LATENCY_MARKER, marker->frame_id);
		Dx12ShimUnlock();
	}
	return status;
}

}

void Dx12HookLatencyMarkers(uint32_t adapter_vendor_id)
{
	if (hooked)
		return;

	HMODULE nvapi = nullptr;
	if (!GetModuleHandleExW(0, L"nvapi64.dll", &nvapi) && adapter_vendor_id == NVIDIA_VENDOR_ID)
		nvapi = LoadLibraryExW(L"nvapi64.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (!nvapi)
		return;
	bool pinned = PinModule(nvapi);
	FreeLibrary(nvapi);
	if (!pinned || InterlockedCompareExchange(&hooked, 1, 0) != 0)
		return;

	NvApiQueryInterface query = (NvApiQueryInterface)GetProcAddress(nvapi, "nvapi_QueryInterface");
	void *function = query ? query(NVAPI_D3D_SET_LATENCY_MARKER) : NULL;
	if (!function) {
		Dx12LogInfo("nvapi64.dll has no NvAPI_D3D_SetLatencyMarker, frame boundaries come from the presents\n");
		return;
	}

	if (!InstallFunctionHook(&set_latency_marker_hook, function)) {
		InterlockedExchange(&hooked, 0);
		Dx12LogInfo("Failed to hook NvAPI_D3D_SetLatencyMarker\n");
	} else
		Dx12LogInfo("Hooked NvAPI_D3D_SetLatencyMarker for frame boundaries\n");
}
