#pragma once

#include <cstdint>

// A presentation layer can emit its own markers inside DXGI Present while
// another thread is already reporting the game's next frame.
class Dx12PresentScope {
	inline static thread_local unsigned depth;
public:
	Dx12PresentScope() { ++depth; }
	~Dx12PresentScope() { --depth; }
	Dx12PresentScope(const Dx12PresentScope &) = delete;
	Dx12PresentScope &operator=(const Dx12PresentScope &) = delete;

	static bool active() { return depth != 0; }
};

// Where the end of a frame of the game is learnt from, apart from the DXGI
// presents. With frame generation those are more than the frames of the game,
// and come from a thread of the middleware as it gets to them.
enum class FrameBoundarySource {
	// A Reflex latency marker for the start of the game's present, set
	// through NVAPI for a D3D device or through vkSetLatencyMarkerNV. The
	// two count their frames apart, and the first to come is used while it
	// keeps coming.
	D3D_LATENCY_MARKER,
	VULKAN_LATENCY_MARKER,
	// The game handing a frame of its Vulkan device to vkQueuePresentKHR
	VULKAN_PRESENT,
};

// With the shim lock held. id tells frames apart within the source: the
// marker's frame ID or the Vulkan frame's number. Runs the boundary pass of
// [Present] (dx12/PresentPass.cpp) unless a source of higher priority is in
// use, or our own present is between Dx12PresentBegin and Dx12PresentEnd with
// its post still to run, when it runs at the end of that.
void Dx12FrameBoundary(FrameBoundarySource source, uint64_t id);

// D3D12: hooks NvAPI_D3D_SetLatencyMarker if nvapi64.dll is loaded, or loads
// it from System32 for an NVIDIA adapter. Once per process.
void Dx12HookLatencyMarkers(uint32_t adapter_vendor_id);
