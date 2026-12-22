#pragma once

#include <atomic>
#include <memory>
#include <shared_mutex>

#include "Dx12Common.h"
#include "RayMesh.h"

namespace Dx12Ray {
struct ScenePool;
struct SceneDevice;

#if defined(_M_X64)
class DescriptorLock
{
	struct alignas(64) Writer {
		std::atomic<bool> active{false};
	};
	static constexpr unsigned capacity = 64;
	std::unique_ptr<Writer[]> writers = std::make_unique<Writer[]>(capacity);
	std::atomic<bool> snapshot{false};
	std::shared_mutex gate;

	static unsigned WriterIndex();

public:
	void lock_shared();
	void unlock_shared();
	void lock();
	void unlock();
};
#else
using DescriptorLock = std::shared_mutex;
#endif
}

class Dx12Device final : public ID3D12Device14
{
public:
	static const GUID ProxyIID;
	static void *sVtbl;

	ID3D12Device14 *mOrig;
	// Highest N of the ID3D12DeviceN the original implements
	int mVersion;
	volatile LONG mRef;
	// Lives as long as the original, see Dx12WrapDevice
	bool mTied;
	// Draws of the game's lists executed on any queue of the device
	std::atomic<uint64_t> mSubmittedDraws{0};
	// Independent descriptor writes may overlap. Ray table snapshots need
	// the shadow metadata and the CPU mirror from the same publication.
	Dx12Ray::DescriptorLock mRayDescriptors;
	Dx12Ray::History mRayHistory;
	Dx12Ray::GeometryHistory mRayGeometry;
	std::atomic<std::shared_ptr<Dx12Ray::ScenePool>> mRayPool;
	Dx12Ray::SceneDevice RayScene();

	Dx12Device(ID3D12Device *orig);
	// See Dx12KeepGone
	static void operator delete(void *storage);

	bool Supports(REFIID riid);

#include "generated/Dx12Device.decl.inl"
};

// Replaces a device just returned by D3D12 with its proxy. A device is a
// singleton per adapter, so this is the same proxy for as long as it lives.
// Leaves the device alone if riid is not an interface the proxy implements.
void Dx12WrapDevice(REFIID riid, void **ppDevice);
