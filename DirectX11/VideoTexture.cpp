#include "VideoTexture.h"

#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "CommandList.h"
#include "D3D11Wrapper.h"
#include "HookedDXGI.h"
#include "globals.h"
#include "log.h"
#include "profiling.h"
#include "dx12/Bridge.h"
#include "dx12/ShimContext.h"
#include "dx12/ShimDevice.h"
#include "dx12/ShimObjects.h"
#include "vk/shim/VkShimBridge.h"

// Only the GUIDs, which are in the library itself
#pragma comment(lib, "mfuuid.lib")

using Microsoft::WRL::ComPtr;

namespace {

// Decoded frames waiting to be shown, and the one being copied from
constexpr int SLOTS = 3;
constexpr INT64 TICKS_PER_SECOND = 10000000;
constexpr auto frame_wait = std::chrono::seconds(3);
using VideoClockTime = std::chrono::steady_clock;

// Media Foundation is missing from the N editions of Windows without the
// Media Feature Pack, so it is not imported
struct MediaFoundation {
	decltype(&MFStartup) Startup;
	decltype(&MFShutdown) Shutdown;
	decltype(&MFCreateAttributes) CreateAttributes;
	decltype(&MFCreateMediaType) CreateMediaType;
	decltype(&MFCreateDXGIDeviceManager) CreateDXGIDeviceManager;
	decltype(&MFCreateSourceReaderFromURL) CreateSourceReaderFromURL;
	bool loaded;
};
MediaFoundation mf;
INIT_ONCE mf_once = INIT_ONCE_STATIC_INIT;

BOOL CALLBACK load_media_foundation(PINIT_ONCE, PVOID, PVOID*)
{
	HMODULE plat = LoadLibraryExW(L"mfplat.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	HMODULE readwrite = LoadLibraryExW(L"mfreadwrite.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);

	if (!plat || !readwrite)
		return TRUE;
	mf.Startup = (decltype(mf.Startup))GetProcAddress(plat, "MFStartup");
	mf.Shutdown = (decltype(mf.Shutdown))GetProcAddress(plat, "MFShutdown");
	mf.CreateAttributes = (decltype(mf.CreateAttributes))GetProcAddress(plat, "MFCreateAttributes");
	mf.CreateMediaType = (decltype(mf.CreateMediaType))GetProcAddress(plat, "MFCreateMediaType");
	mf.CreateDXGIDeviceManager = (decltype(mf.CreateDXGIDeviceManager))GetProcAddress(plat, "MFCreateDXGIDeviceManager");
	mf.CreateSourceReaderFromURL = (decltype(mf.CreateSourceReaderFromURL))GetProcAddress(readwrite, "MFCreateSourceReaderFromURL");
	mf.loaded = mf.Startup && mf.Shutdown && mf.CreateAttributes && mf.CreateMediaType
		&& mf.CreateDXGIDeviceManager && mf.CreateSourceReaderFromURL;
	return TRUE;
}

const char conversion_shader[] = R"(
Texture2D<float> luma : register(t0);
Texture2D<float2> chroma : register(t1);
SamplerState linear_clamp : register(s0);

cbuffer Conversion : register(b0)
{
	// Applied to (Y, Cb, Cr, 1) as sampled
	float4 to_r;
	float4 to_g;
	float4 to_b;
	// Of the visible area in the decoded texture, in texels
	float2 origin;
	float2 texel_size;
	// Where the chroma samples are, from the centre between two luma
	// samples, in luma texels
	float2 chroma_shift;
	// 0, or how far down the alpha of a pixel is
	float alpha_rows;
	float alpha_offset;
	float alpha_scale;
	// Of the visible area to the texture, which keeps the size of the
	// first format when the video changes size
	float2 scale;
	float chroma_max_y;
};

void vs_main(uint id : SV_VertexID, out float4 pos : SV_Position)
{
	float2 p = float2((id << 1) & 2, id & 2);
	pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 ps_main(float4 pos : SV_Position) : SV_Target
{
	float2 at = origin + pos.xy * scale;
	float2 chroma_at = at + chroma_shift;
	if (alpha_rows > 0)
		chroma_at.y = min(chroma_at.y, chroma_max_y);
	float4 yuv = float4(luma.SampleLevel(linear_clamp, at * texel_size, 0),
			chroma.SampleLevel(linear_clamp, chroma_at * texel_size, 0), 1);
	float alpha = 1;

	if (alpha_rows > 0)
		alpha = saturate((luma.SampleLevel(linear_clamp, (at + float2(0, alpha_rows)) * texel_size, 0)
				- alpha_offset) * alpha_scale);
	return float4(saturate(float3(dot(to_r, yuv), dot(to_g, yuv), dot(to_b, yuv))), alpha);
}
)";

struct ConversionConstants {
	float to_r[4];
	float to_g[4];
	float to_b[4];
	float origin[2];
	float texel_size[2];
	float chroma_shift[2];
	float alpha_rows;
	float alpha_offset;
	float alpha_scale;
	float scale[2];
	float chroma_max_y;
};

// The device the videos are decoded on, on the adapter of the engine's device
struct VideoDevice {
	LUID luid = {};
	ComPtr<ID3D11Device5> device;
	ComPtr<ID3D11DeviceContext4> context;
	ComPtr<IMFDXGIDeviceManager> manager;
	ComPtr<ID3D11VertexShader> vs;
	ComPtr<ID3D11PixelShader> ps;
	ComPtr<ID3D11SamplerState> sampler;
	// The context is protected call by call (ID3D10Multithread), which
	// does not keep the threads of two videos from setting up their
	// conversions at the same time
	std::mutex conversion_mutex;
};
std::mutex video_device_mutex;
std::weak_ptr<VideoDevice> video_device;

bool compile(const char *entry, const char *target, ComPtr<ID3DBlob> *blob)
{
	ComPtr<ID3DBlob> errors;
	HRESULT hr = D3DCompile(conversion_shader, sizeof(conversion_shader) - 1, "VideoTexture", NULL, NULL,
			entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, blob->GetAddressOf(), &errors);

	if (FAILED(hr)) {
		LogOverlay(LOG_WARNING, "Video textures: compiling the conversion shader failed: %s\n",
				errors ? (const char*)errors->GetBufferPointer() : "");
		return false;
	}
	return true;
}

ComPtr<IDXGIAdapter> adapter_for_luid(LUID luid)
{
	decltype(&CreateDXGIFactory1) create_factory = fnOrigCreateDXGIFactory1;
	ComPtr<IDXGIFactory4> factory;
	ComPtr<IDXGIAdapter> adapter;

	if (!create_factory) {
		HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
		if (dxgi)
			create_factory = (decltype(&CreateDXGIFactory1))GetProcAddress(dxgi, "CreateDXGIFactory1");
	}
	if (!create_factory || FAILED(create_factory(IID_PPV_ARGS(&factory)))
	    || FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))))
		return nullptr;
	return adapter;
}

std::shared_ptr<VideoDevice> get_video_device(LUID luid)
{
	static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
	std::lock_guard<std::mutex> lock(video_device_mutex);
	std::shared_ptr<VideoDevice> vdev = video_device.lock();
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	ComPtr<ID3D10Multithread> multithread;
	ComPtr<ID3DBlob> vs, ps;
	ComPtr<IDXGIAdapter> adapter;
	D3D11_SAMPLER_DESC sampler = {};
	UINT token;
	HRESULT hr;

	if (vdev && !memcmp(&vdev->luid, &luid, sizeof(luid)) && SUCCEEDED(vdev->device->GetDeviceRemovedReason()))
		return vdev;

	adapter = adapter_for_luid(luid);
	if (!adapter) {
		LogOverlay(LOG_WARNING, "Video textures: the game's adapter was not found\n");
		return nullptr;
	}

	// The device of the system's d3d11.dll as it is: not one the game
	// would make, which the engine would take over
	hr = _D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, NULL,
			D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
			levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, NULL, &context);
	if (FAILED(hr)) {
		LogOverlay(LOG_WARNING, "Video textures: creating the decoding device failed: 0x%x\n", hr);
		return nullptr;
	}

	vdev = std::make_shared<VideoDevice>();
	vdev->luid = luid;
	if (FAILED(device.As(&vdev->device)) || FAILED(context.As(&vdev->context))) {
		LogOverlay(LOG_WARNING, "Video textures: the decoding device has no D3D11.4 fences\n");
		return nullptr;
	}
	if (SUCCEEDED(device.As(&multithread)))
		multithread->SetMultithreadProtected(TRUE);

	hr = mf.CreateDXGIDeviceManager(&token, &vdev->manager);
	if (SUCCEEDED(hr))
		hr = vdev->manager->ResetDevice(device.Get(), token);
	if (FAILED(hr)) {
		LogOverlay(LOG_WARNING, "Video textures: creating the Media Foundation device manager failed: 0x%x\n", hr);
		return nullptr;
	}

	if (!compile("vs_main", "vs_5_0", &vs) || !compile("ps_main", "ps_5_0", &ps)
	    || FAILED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), NULL, &vdev->vs))
	    || FAILED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), NULL, &vdev->ps)))
		return nullptr;

	sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampler.MaxLOD = D3D11_FLOAT32_MAX;
	if (FAILED(device->CreateSamplerState(&sampler, &vdev->sampler)))
		return nullptr;

	video_device = vdev;
	return vdev;
}

bool adapter_luid(ID3D11Device *device, bool shim, LUID *luid)
{
	ComPtr<IDXGIDevice> dxgi_device;
	ComPtr<IDXGIAdapter> adapter;
	DXGI_ADAPTER_DESC desc;

	if (shim && ShimNative()) {
		if (VkShimAdapterLuid(luid))
			return true;
		LogOverlay(LOG_WARNING, "Video textures: the Vulkan device does not give the LUID of its adapter\n");
		return false;
	}
	if (shim) {
		*luid = dx12_shim->device->GetAdapterLuid();
		return true;
	}
	if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgi_device))) || FAILED(dxgi_device->GetAdapter(&adapter))
	    || FAILED(adapter->GetDesc(&desc)))
		return false;
	*luid = desc.AdapterLuid;
	return true;
}

} // namespace

struct VideoSlot {
	// On the decoding device
	ComPtr<ID3D11Texture2D> texture;
	ComPtr<ID3D11RenderTargetView> rtv;
	HANDLE handle = NULL;

	// What the engine's device copies from: the texture opened on the
	// game's D3D11 device, or the shim's object for the D3D12 resource
	// opened on the D3D12 device
	ID3D11Texture2D *source = nullptr;
	ID3D12Resource *source12 = nullptr;
	// The native Vulkan backend takes the frame from the CPU
	ComPtr<ID3D11Texture2D> staging;
	std::vector<BYTE> pixels;

	// The rest is under VideoStream::mutex
	enum class State { FREE, READY, COPIED } state = State::FREE;
	INT64 position = -1;
	INT64 valid_until = -1;
	// Of VideoStream::fence, once the frame is in the texture
	UINT64 ready_value = 0;
	// The engine's fence value after the copy from this slot.
	UINT64 release_value = 0;
};

struct VideoStream {
	std::wstring path;
	VideoSettings settings;
	bool shim = false;
	// The shim of the native Vulkan backend, which cannot open the shared
	// textures: the decoding thread reads each frame back to slot.pixels
	bool readback = false;
	LUID adapter = {};
	D3D11_BIND_FLAG initial_bind_flags = (D3D11_BIND_FLAG)0;
	std::shared_ptr<VideoDevice> vdev;

	// Set by the thread before status leaves OPENING
	UINT width = 0, height = 0;
	UINT fps_num = 30, fps_den = 1;
	// The sample count is known after the frame_number decoder reaches EOF.
	std::atomic<INT64> frame_count = 0;
	// Further behind than that the thread seeks rather than decodes its way
	// there, and decoded frames are dropped
	INT64 seek_distance = 8;
	VideoSlot slots[SLOTS];
	ComPtr<ID3D11Fence> fence;
	HANDLE fence_handle = NULL;

	// The engine's side
	CustomResource *owner = nullptr;
	bool retry_opening = false;
	ComPtr<ID3D11Texture2D> texture;
	ComPtr<ID3D11ShaderResourceView> view;
	ID3D11Device *device = nullptr;
	ComPtr<ID3D11Fence> fence11;
	ComPtr<ID3D11Fence> done11;
	ComPtr<ID3D11DeviceContext4> context4;
	ComPtr<IUnknown> immediate;
	UINT64 done_value = 0;
	ID3D12Fence *fence12 = nullptr;
	ID3D12Fence *done12 = nullptr;

	// The rest is under mutex
	INT64 shown = -1;
	INT64 shown_until = -1;
	bool has_shown_frame = false;
	unsigned refreshed_frame = 0;
	double frame_clock = 0;
	// A use on a deferred context, copied in on the immediate context by
	// VideoFrameEnd
	bool pending = false;

	std::mutex mutex;
	std::condition_variable cv;
	enum class Status { OPENING, OPEN, FAILED } status = Status::OPENING;
	// The decoding device was removed: released by VideoFrameEnd, and opened
	// again at the next use
	bool reopen = false;
	// Set once the engine's side is ready for frames
	bool started = false;
	std::atomic<bool> stop = false;
	std::atomic<INT64> target = 0;
	std::atomic<unsigned> last_used = 0;
	HANDLE thread = NULL;
	bool worker_finished = false;
	HMODULE retired_module = NULL;

	bool uses_time() const { return settings.clock != VideoClock::FRAME_NUMBER; }
};

namespace {

void list_reopen(VideoStream *s);

bool slot_released(VideoStream *s, const VideoSlot &slot)
{
	// copy_frame has the pixels uploaded before it returns
	if (s->readback)
		return true;
	if (s->shim)
		return s->done12->GetCompletedValue() >= slot.release_value;
	return s->done11->GetCompletedValue() >= slot.release_value;
}

INT64 frame_ticks(const VideoStream *s, INT64 frame)
{
	return (INT64)(frame * (double)TICKS_PER_SECOND * s->fps_den / s->fps_num);
}

// Positions are elapsed 100 ns ticks for the time clock, and frame indices otherwise.
INT64 playback_target(const VideoStream *s)
{
	const INT64 target = s->target;
	const INT64 count = s->frame_count;
	return !s->uses_time() && !s->settings.loop && count ? min(target, count - 1) : target;
}

int ready_slot(VideoStream *s, INT64 target);

// With the mutex held: frees the slots whose copy is done and the decoded
// frames that will not be shown: older than the one shown or than the one to
// show now, or too far behind the clock, as after a pause
void reclaim(VideoStream *s)
{
	INT64 target = playback_target(s);
	INT64 distance = s->uses_time() ? frame_ticks(s, s->seek_distance) : s->seek_distance;
	int best = ready_slot(s, target);
	INT64 keep = best >= 0 ? max(s->shown, s->slots[best].position) : s->shown;

	for (VideoSlot &slot : s->slots) {
		if ((slot.state == VideoSlot::State::COPIED && slot_released(s, slot))
		    || (slot.state == VideoSlot::State::READY
			&& (slot.position < keep || (slot.valid_until <= target && target - slot.position > distance))))
			slot.state = VideoSlot::State::FREE;
	}
}

int free_slot(VideoStream *s)
{
	reclaim(s);
	for (int i = 0; i < SLOTS; i++) {
		if (s->slots[i].state == VideoSlot::State::FREE)
			return i;
	}
	return -1;
}

// The decoded frame to show for the target, if any: the latest one up to it
int ready_slot(VideoStream *s, INT64 target)
{
	UINT64 completed = s->fence->GetCompletedValue();
	int best = -1;

	for (int i = 0; i < SLOTS; i++) {
		const VideoSlot &slot = s->slots[i];
		if (slot.state == VideoSlot::State::READY && slot.position <= target && slot.ready_value <= completed
		    && (best < 0 || slot.position > s->slots[best].position))
			best = i;
	}
	return best;
}

INT64 time_position(float time, double speed)
{
	return (INT64)(max((double)time, 0.0) * speed * TICKS_PER_SECOND);
}

bool advance_target(VideoStream *s, float time, unsigned frame_number)
{
	const unsigned delta = frame_number - s->refreshed_frame;
	// The half-range comparison accepts N+1 when the frame counter wraps.
	if (!delta || delta > UINT_MAX / 2)
		return false;

	const INT64 target = s->target;
	s->refreshed_frame = frame_number;
	if (s->uses_time()) {
		s->target = max(target, time_position(time, s->settings.speed));
	} else {
		s->frame_clock += delta * s->settings.speed;
		s->target = (INT64)s->frame_clock;
	}
	s->last_used = G->frame_no.load(std::memory_order_relaxed);
	return true;
}

class Decoder {
public:
	Decoder(VideoStream *stream) : s(stream), vdev(stream->vdev.get()) {}
	bool open();
	void run();

private:
	VideoStream *s;
	VideoDevice *vdev;
	ComPtr<IMFSourceReader> reader;
	ComPtr<ID3D11Texture2D> decoded;
	ComPtr<ID3D11ShaderResourceView> luma, chroma;
	ComPtr<ID3D11Buffer> constants;
	DXGI_FORMAT format = DXGI_FORMAT_NV12;
	UINT coded_width = 0, coded_height = 0;
	UINT visible_x = 0, visible_y = 0, visible_width = 0, visible_height = 0;
	UINT matrix = MFVideoTransferMatrix_Unknown;
	UINT range = MFNominalRange_Unknown;
	UINT siting = MFVideoChromaSubsampling_Unknown;
	// Of the current format, which can be wrong (half of it for some
	// Matroska files)
	UINT type_fps_num = 0, type_fps_den = 0;
	// The time of the first frame, which frames are counted from, and the
	// frame itself until run() reads on from it
	LONGLONG base_time = 0;
	INT64 duration_hint = 0;
	// MF_PD_DURATION as the source gives it, 0 if unknown
	LONGLONG source_duration = 0;
	ComPtr<IMFSample> first_sample;
	UINT64 fence_value = 0;
	bool reported_decoder = false;
	bool reported_size = false;
	HRESULT seek_error = S_OK;
	INT64 seek_offset = 0;

	bool set_output_type();
	bool read_type();
	bool read_first_sample();
	void set_frame_rate();
	bool make_decoded_texture();
	bool make_constants();
	bool make_slots();
	bool paused();
	bool seek_to(INT64 position);
	bool read_sample(ComPtr<IMFSample> &sample, DWORD &flags, LONGLONG &time);
	void run_time();
	void run_frames();
	bool publish_frame(IMFSample *sample, INT64 position, INT64 valid_until, bool wait_for_slot = false);
	bool update_format();
	bool convert(IMFSample *sample, VideoSlot *slot);
	bool read_back(VideoSlot *slot);
	void fail(const char *what, HRESULT hr);
};

void Decoder::fail(const char *what, HRESULT hr)
{
	LogOverlay(LOG_WARNING, "Video textures: %s failed for %S: 0x%x\n", what, s->path.c_str(), hr);
}

bool Decoder::set_output_type()
{
	static const GUID *subtypes[] = { &MFVideoFormat_NV12, &MFVideoFormat_P010 };
	HRESULT hr = E_FAIL;

	for (const GUID *subtype : subtypes) {
		ComPtr<IMFMediaType> type;

		if (FAILED(mf.CreateMediaType(&type)))
			return false;
		type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
		type->SetGUID(MF_MT_SUBTYPE, *subtype);
		hr = reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, type.Get());
		if (SUCCEEDED(hr))
			return true;
	}
	fail("finding a decoder with NV12 or P010 output", hr);
	return false;
}

bool Decoder::read_type()
{
	ComPtr<IMFMediaType> type;
	MFVideoArea area;
	GUID subtype;
	UINT32 width, height, num, den;

	if (FAILED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &type))
	    || FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype))
	    || FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width, &height)))
		return false;

	format = subtype == MFVideoFormat_P010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
	coded_width = width;
	coded_height = height;
	if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&area, sizeof(area), NULL))
	    && area.Area.cx > 0 && area.Area.cy > 0) {
		visible_x = area.OffsetX.value;
		visible_y = area.OffsetY.value;
		visible_width = area.Area.cx;
		visible_height = area.Area.cy;
	} else {
		visible_x = visible_y = 0;
		visible_width = width;
		visible_height = height;
	}
	if (SUCCEEDED(MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &num, &den)) && num && den) {
		type_fps_num = num;
		type_fps_den = den;
	}
	matrix = MFGetAttributeUINT32(type.Get(), MF_MT_YUV_MATRIX, MFVideoTransferMatrix_Unknown);
	range = MFGetAttributeUINT32(type.Get(), MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_Unknown);
	siting = MFGetAttributeUINT32(type.Get(), MF_MT_VIDEO_CHROMA_SITING, MFVideoChromaSubsampling_Unknown);
	return true;
}

bool Decoder::make_decoded_texture()
{
	D3D11_TEXTURE2D_DESC desc = {};
	D3D11_SHADER_RESOURCE_VIEW_DESC view = {};
	bool p010 = format == DXGI_FORMAT_P010;
	HRESULT hr;

	decoded.Reset();
	luma.Reset();
	chroma.Reset();

	desc.Width = coded_width;
	desc.Height = coded_height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = format;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	hr = vdev->device->CreateTexture2D(&desc, NULL, &decoded);
	if (SUCCEEDED(hr)) {
		view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		view.Texture2D.MipLevels = 1;
		view.Format = p010 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
		hr = vdev->device->CreateShaderResourceView(decoded.Get(), &view, &luma);
	}
	if (SUCCEEDED(hr)) {
		view.Format = p010 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
		hr = vdev->device->CreateShaderResourceView(decoded.Get(), &view, &chroma);
	}
	if (FAILED(hr))
		fail("creating the decoded frame texture", hr);
	return SUCCEEDED(hr);
}

bool Decoder::make_constants()
{
	ConversionConstants c = {};
	D3D11_BUFFER_DESC desc = {};
	D3D11_SUBRESOURCE_DATA data = { &c };
	// What one step of an 8-bit code is as sampled: P010 has its 10 bits at
	// the top of 16
	double unit = format == DXGI_FORMAT_P010 ? 256.0 / 65535.0 : 1.0 / 255.0;
	double y0, y_scale, c0 = 128 * unit, c_scale;
	double rv, gu, gv, bu;
	UINT m = matrix;

	if (range == MFNominalRange_0_255) {
		y0 = 0;
		y_scale = 1 / (255 * unit);
		c_scale = 1 / (255 * unit);
	} else {
		y0 = 16 * unit;
		y_scale = 1 / (219 * unit);
		c_scale = 1 / (224 * unit);
	}
	if (m == MFVideoTransferMatrix_Unknown)
		m = visible_height >= 720 ? MFVideoTransferMatrix_BT709 : MFVideoTransferMatrix_BT601;
	switch (m) {
	case MFVideoTransferMatrix_BT601:
		rv = 1.402; gu = -0.344136; gv = -0.714136; bu = 1.772;
		break;
	case MFVideoTransferMatrix_BT2020_10:
	case MFVideoTransferMatrix_BT2020_12:
		rv = 1.4746; gu = -0.164553; gv = -0.571353; bu = 1.8814;
		break;
	default:
		rv = 1.5748; gu = -0.187324; gv = -0.468124; bu = 1.8556;
		break;
	}

	c.to_r[0] = c.to_g[0] = c.to_b[0] = (float)y_scale;
	c.to_r[2] = (float)(rv * c_scale);
	c.to_g[1] = (float)(gu * c_scale);
	c.to_g[2] = (float)(gv * c_scale);
	c.to_b[1] = (float)(bu * c_scale);
	c.to_r[3] = (float)(-y0 * y_scale - rv * c_scale * c0);
	c.to_g[3] = (float)(-y0 * y_scale - (gu + gv) * c_scale * c0);
	c.to_b[3] = (float)(-y0 * y_scale - bu * c_scale * c0);
	c.origin[0] = (float)visible_x;
	c.origin[1] = (float)visible_y;
	c.texel_size[0] = 1.0f / coded_width;
	c.texel_size[1] = 1.0f / coded_height;
	// H.264, HEVC and AV1 have the chroma of 4:2:0 left of the centre
	// unless they say otherwise
	if (siting == MFVideoChromaSubsampling_Unknown)
		siting = MFVideoChromaSubsampling_MPEG2;
	if (siting & MFVideoChromaSubsampling_Horizontally_Cosited)
		c.chroma_shift[0] = 0.5f;
	if (siting & MFVideoChromaSubsampling_Vertically_Cosited)
		c.chroma_shift[1] = 0.5f;
	if (s->settings.alpha == VideoAlpha::STACKED) {
		const UINT color_height = visible_height / 2;
		c.alpha_rows = (float)color_height;
		// A chroma row that straddles the split already mixes colour and alpha.
		const UINT color_chroma_end = (visible_y + color_height) / 2;
		c.chroma_max_y = (float)(color_chroma_end ? 2 * color_chroma_end - 1 : 1);
	}
	c.alpha_offset = (float)y0;
	c.alpha_scale = (float)y_scale;
	c.scale[0] = (float)visible_width / s->width;
	c.scale[1] = (float)(s->settings.alpha == VideoAlpha::STACKED ? visible_height / 2 : visible_height) / s->height;

	desc.ByteWidth = sizeof(c);
	desc.Usage = D3D11_USAGE_IMMUTABLE;
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	constants.Reset();
	return SUCCEEDED(vdev->device->CreateBuffer(&desc, &data, &constants));
}

bool Decoder::make_slots()
{
	D3D11_TEXTURE2D_DESC desc = {};
	HRESULT hr;

	desc.Width = s->width;
	desc.Height = s->height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	if (!s->readback)
		desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

	for (VideoSlot &slot : s->slots) {
		ComPtr<IDXGIResource1> shared;

		hr = vdev->device->CreateTexture2D(&desc, NULL, &slot.texture);
		if (SUCCEEDED(hr))
			hr = vdev->device->CreateRenderTargetView(slot.texture.Get(), NULL, &slot.rtv);
		if (s->readback) {
			D3D11_TEXTURE2D_DESC staging = desc;
			staging.Usage = D3D11_USAGE_STAGING;
			staging.BindFlags = 0;
			staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			if (SUCCEEDED(hr))
				hr = vdev->device->CreateTexture2D(&staging, NULL, &slot.staging);
			if (SUCCEEDED(hr))
				slot.pixels.resize((size_t)s->width * s->height * 4);
		} else {
			if (SUCCEEDED(hr))
				hr = slot.texture.As(&shared);
			if (SUCCEEDED(hr))
				hr = shared->CreateSharedHandle(NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL, &slot.handle);
		}
		if (FAILED(hr)) {
			fail(s->readback ? "creating a frame texture" : "creating a shared frame texture", hr);
			return false;
		}
	}

	hr = vdev->device->CreateFence(0, s->readback ? D3D11_FENCE_FLAG_NONE : D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&s->fence));
	if (SUCCEEDED(hr) && !s->readback)
		hr = s->fence->CreateSharedHandle(NULL, GENERIC_ALL, NULL, &s->fence_handle);
	if (FAILED(hr))
		fail(s->readback ? "creating a fence" : "creating a shared fence", hr);
	return SUCCEEDED(hr);
}

bool Decoder::read_first_sample()
{
	for (;;) {
		ComPtr<IMFSample> sample;
		DWORD flags = 0;
		LONGLONG time = 0;
		HRESULT hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &time, &sample);

		if (s->stop)
			return false;
		if (FAILED(hr)) {
			fail("decoding", hr);
			return false;
		}
		if ((flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) && !read_type()) {
			fail("reading the changed video format", E_FAIL);
			return false;
		}
		if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
			fail("finding a video frame", MF_E_END_OF_STREAM);
			return false;
		}
		if (sample) {
			first_sample = sample;
			base_time = time;
			return true;
		}
	}
}

// The rate of the format. Media Foundation gives half the rate for some
// Matroska files, seen as a first frame half as long as the format says. A
// longer first frame is left alone: only the first frame of some files is.
void Decoder::set_frame_rate()
{
	LONGLONG duration = 0;
	double from_frame;

	if (FAILED(first_sample->GetSampleDuration(&duration)) || duration <= 0 || duration > UINT_MAX)
		duration = 0;
	from_frame = duration ? 10000000.0 / duration : 0;

	if (!type_fps_num || !type_fps_den) {
		if (duration) {
			s->fps_num = 10000000;
			s->fps_den = (UINT)duration;
		}
		return;
	}
	s->fps_num = type_fps_num;
	s->fps_den = type_fps_den;
	if (!duration || fabs(2.0 * type_fps_num / type_fps_den - from_frame) > from_frame / 100)
		return;
	LogInfo("Video texture %S: %.3f fps from the duration of its frames, the format gives %u/%u\n",
			s->path.c_str(), from_frame, type_fps_num, type_fps_den);
	if (type_fps_den % 2 == 0) {
		s->fps_den = type_fps_den / 2;
	} else if (type_fps_num <= UINT_MAX / 2) {
		s->fps_num = type_fps_num * 2;
	} else {
		s->fps_num = 10000000;
		s->fps_den = (UINT)duration;
	}
}

bool Decoder::open()
{
	ComPtr<IMFAttributes> attributes;
	PROPVARIANT duration;
	HRESULT hr;

	hr = mf.CreateAttributes(&attributes, 2);
	if (SUCCEEDED(hr))
		hr = attributes->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, vdev->manager.Get());
	if (SUCCEEDED(hr))
		hr = attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
	if (SUCCEEDED(hr))
		hr = mf.CreateSourceReaderFromURL(s->path.c_str(), attributes.Get(), &reader);
	if (FAILED(hr)) {
		fail("opening the file", hr);
		return false;
	}
	reader->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
	hr = reader->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
	if (FAILED(hr)) {
		fail("finding a video stream", hr);
		return false;
	}
	if (!set_output_type())
		return false;
	if (!read_type()) {
		fail("reading the video format", E_FAIL);
		return false;
	}
	if (s->stop || !read_first_sample())
		return false;
	set_frame_rate();

	PropVariantInit(&duration);
	if (SUCCEEDED(reader->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &duration))
	    && duration.vt == VT_UI8) {
		LONGLONG length = (LONGLONG)duration.uhVal.QuadPart;

		source_duration = length;
		// Matroska gives the end time, start offset included. MP4 gives the length, so this is
		// short by base_time for B-frame files and long by the offset of an empty edit, which MF
		// leaves out of the timestamps. It only bounds seeks until the first end of stream.
		if (length > base_time)
			length -= base_time;
		duration_hint = max(length, (LONGLONG)0);
	}
	PropVariantClear(&duration);

	s->width = visible_width;
	s->height = s->settings.alpha == VideoAlpha::STACKED ? visible_height / 2 : visible_height;
	s->seek_distance = (INT64)ceil(max((INT64)8, (INT64)(s->fps_num / s->fps_den / 2))
			* max(1.0, s->settings.speed));
	if (!s->width || !s->height) {
		fail("reading the video size", E_FAIL);
		return false;
	}
	return make_decoded_texture() && make_constants() && make_slots();
}

bool Decoder::paused()
{
	return G->frame_no.load(std::memory_order_relaxed) - s->last_used > s->settings.pause_unused_frames;
}

bool Decoder::seek_to(INT64 offset)
{
	PROPVARIANT position;

	PropVariantInit(&position);
	position.vt = VT_I8;
	position.hVal.QuadPart = base_time + offset;
	seek_error = reader->SetCurrentPosition(GUID_NULL, position);
	// An MP4 edit list that hides the B-frame delay gives an MF_PD_DURATION shorter than the
	// timestamps of the last frames, which start at base_time, and positions past it are refused.
	// An earlier position lands on the same or an earlier keyframe.
	if (seek_error == MF_E_INVALID_POSITION && source_duration > 0 && position.hVal.QuadPart >= source_duration) {
		position.hVal.QuadPart = source_duration - 1;
		seek_error = reader->SetCurrentPosition(GUID_NULL, position);
	}
	if (FAILED(seek_error))
		return false;

	seek_offset = max((INT64)0, position.hVal.QuadPart - base_time);
	first_sample.Reset();
	return true;
}

bool Decoder::read_sample(ComPtr<IMFSample> &sample, DWORD &flags, LONGLONG &time)
{
	if (first_sample) {
		sample = std::move(first_sample);
		time = base_time;
		return true;
	}
	HRESULT hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &flags, &time, &sample);
	if (SUCCEEDED(hr) && !(flags & MF_SOURCE_READERF_ERROR))
		return true;
	fail("decoding", FAILED(hr) ? hr : E_FAIL);
	if (FAILED(vdev->device->GetDeviceRemovedReason())) {
		std::lock_guard<std::mutex> lock(s->mutex);
		s->reopen = true;
	}
	return false;
}

bool Decoder::convert(IMFSample *sample, VideoSlot *slot)
{
	ID3D11DeviceContext4 *context = vdev->context.Get();
	ComPtr<IMFMediaBuffer> buffer;
	ComPtr<IMFDXGIBuffer> dxgi;
	ComPtr<IMF2DBuffer> buffer2d;
	ID3D11ShaderResourceView *views[2] = { luma.Get(), chroma.Get() };
	ID3D11ShaderResourceView *no_views[2] = {};
	ID3D11Buffer *cb = constants.Get();
	ID3D11SamplerState *sampler = vdev->sampler.Get();
	ID3D11RenderTargetView *rtv = slot->rtv.Get();
	D3D11_VIEWPORT viewport = { 0, 0, (float)s->width, (float)s->height, 0, 1 };

	if (FAILED(sample->GetBufferByIndex(0, &buffer)))
		return false;

	std::lock_guard<std::mutex> lock(vdev->conversion_mutex);

	if (SUCCEEDED(buffer.As(&dxgi))) {
		ComPtr<ID3D11Texture2D> texture;
		UINT subresource;
		D3D11_BOX box = { 0, 0, 0, coded_width, coded_height, 1 };

		if (FAILED(dxgi->GetResource(IID_PPV_ARGS(&texture))) || FAILED(dxgi->GetSubresourceIndex(&subresource)))
			return false;
		context->CopySubresourceRegion(decoded.Get(), 0, 0, 0, 0, texture.Get(), subresource, &box);
		if (!reported_decoder) {
			reported_decoder = true;
			LogInfo("Video texture %S: decoded on the GPU\n", s->path.c_str());
		}
	} else if (SUCCEEDED(buffer.As(&buffer2d))) {
		// A software decoder: the planes one after the other at the
		// same pitch, as UpdateSubresource takes them
		BYTE *data;
		LONG pitch;

		if (FAILED(buffer2d->Lock2D(&data, &pitch)))
			return false;
		context->UpdateSubresource(decoded.Get(), 0, NULL, data, (UINT)pitch, 0);
		if (!reported_decoder) {
			reported_decoder = true;
			LogInfo("Video texture %S: decoded on the CPU\n", s->path.c_str());
		}
		buffer2d->Unlock2D();
	} else {
		BYTE *data;

		if (FAILED(buffer->Lock(&data, NULL, NULL)))
			return false;
		context->UpdateSubresource(decoded.Get(), 0, NULL, data,
				coded_width * (format == DXGI_FORMAT_P010 ? 2 : 1), 0);
		buffer->Unlock();
	}

	context->IASetInputLayout(NULL);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->VSSetShader(vdev->vs.Get(), NULL, 0);
	context->PSSetShader(vdev->ps.Get(), NULL, 0);
	context->PSSetShaderResources(0, 2, views);
	context->PSSetSamplers(0, 1, &sampler);
	context->PSSetConstantBuffers(0, 1, &cb);
	context->RSSetState(NULL);
	context->RSSetViewports(1, &viewport);
	context->OMSetBlendState(NULL, NULL, 0xffffffff);
	context->OMSetDepthStencilState(NULL, 0);
	context->OMSetRenderTargets(1, &rtv, NULL);
	context->Draw(3, 0);
	context->PSSetShaderResources(0, 2, no_views);
	context->OMSetRenderTargets(0, NULL, NULL);
	context->Signal(s->fence.Get(), ++fence_value);
	slot->ready_value = fence_value;
	if (s->readback)
		return read_back(slot);
	context->Flush();
	return true;
}

// With the conversion mutex held. Map waits for the conversion.
bool Decoder::read_back(VideoSlot *slot)
{
	ID3D11DeviceContext4 *context = vdev->context.Get();
	D3D11_MAPPED_SUBRESOURCE mapped;
	const size_t row = (size_t)s->width * 4;

	context->CopyResource(slot->staging.Get(), slot->texture.Get());
	HRESULT hr = context->Map(slot->staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
	if (FAILED(hr)) {
		fail("reading back a frame", hr);
		if (FAILED(vdev->device->GetDeviceRemovedReason())) {
			std::lock_guard<std::mutex> lock(s->mutex);
			s->reopen = true;
		}
		return false;
	}
	for (UINT y = 0; y < s->height; y++)
		memcpy(slot->pixels.data() + y * row, (const BYTE*)mapped.pData + (size_t)y * mapped.RowPitch, row);
	context->Unmap(slot->staging.Get(), 0);
	return true;
}

bool Decoder::update_format()
{
	UINT width = coded_width, height = coded_height;
	UINT shown_width = visible_width, shown_height = visible_height;
	DXGI_FORMAT was = format;

	if (!read_type()) {
		fail("reading the changed video format", E_FAIL);
		return false;
	}
	if ((width != coded_width || height != coded_height || was != format) && !make_decoded_texture())
		return false;
	if (!make_constants())
		return false;
	if ((shown_width != visible_width || shown_height != visible_height) && !reported_size) {
		reported_size = true;
		LogInfo("Video texture %S: the video size changed from %ux%u to %ux%u, scaled to %ux%u\n",
				s->path.c_str(), shown_width, shown_height, visible_width, visible_height, s->width, s->height);
	}
	return true;
}

bool Decoder::publish_frame(IMFSample *sample, INT64 position, INT64 valid_until, bool wait_for_slot)
{
	int index;

	{
		std::unique_lock<std::mutex> lock(s->mutex);
		if (s->shown == position)
			return true;
		for (const VideoSlot &slot : s->slots) {
			if (slot.state == VideoSlot::State::READY && slot.position == position)
				return true;
		}
		index = free_slot(s);
		while (wait_for_slot && index < 0 && !s->stop) {
			s->cv.wait_for(lock, std::chrono::milliseconds(100));
			index = free_slot(s);
		}
	}
	if (index < 0 || !sample || !convert(sample, &s->slots[index]))
		return false;
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		s->slots[index].position = position;
		s->slots[index].valid_until = valid_until;
		s->slots[index].state = VideoSlot::State::READY;
	}
	s->cv.notify_all();
	return true;
}

// COPIED slots can still be in use by the engine after a rewind.
void invalidate_frames(VideoStream *s)
{
	for (VideoSlot &slot : s->slots) {
		if (slot.state == VideoSlot::State::READY)
			slot.state = VideoSlot::State::FREE;
	}
	s->shown = -1;
	s->shown_until = -1;
}

void Decoder::run_frames()
{
	ComPtr<IMFSample> last_sample;
	INT64 ordinal = 0;
	INT64 cycle = 0;
	INT64 previous_target = 0;
	bool ended = false;
	bool format_changed = false;

	for (;;) {
		bool restart;
		{
			std::unique_lock<std::mutex> lock(s->mutex);
			for (;;) {
				if (s->stop)
					return;
				const INT64 target = playback_target(s);
				const INT64 count = s->frame_count;
				const INT64 wanted_cycle = s->settings.loop && count ? target - target % count : 0;
				restart = target < previous_target && target < cycle + ordinal;
				if (!paused()) {
					previous_target = target;
					if (restart || wanted_cycle > cycle) {
						if (restart)
							invalidate_frames(s);
						cycle = wanted_cycle;
						restart = true;
						break;
					}
					if (!ended && free_slot(s) >= 0)
						break;
				}
				s->cv.wait_for(lock, std::chrono::milliseconds(100));
			}
		}
		if (restart) {
			if (!seek_to(0)) {
				fail("seeking to the start of the video", seek_error);
				return;
			}
			ordinal = 0;
			last_sample.Reset();
			ended = false;
		}

		ComPtr<IMFSample> sample;
		DWORD flags = 0;
		LONGLONG time = 0;
		if (!read_sample(sample, flags, time))
			return;
		format_changed |= (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0;
		if (sample && (ordinal || time >= base_time)) {
			if (format_changed && !update_format())
				return;
			format_changed = false;
			const INT64 position = cycle + ordinal++;
			if (position >= playback_target(s))
				publish_frame(sample.Get(), position, position + 1);
			if (!s->settings.loop)
				last_sample = std::move(sample);
		}
		if (!(flags & MF_SOURCE_READERF_ENDOFSTREAM))
			continue;
		if (!ordinal) {
			fail("finding a video frame", MF_E_END_OF_STREAM);
			return;
		}
		s->frame_count = ordinal;
		if (s->settings.loop) {
			const INT64 target = playback_target(s);
			cycle = max(cycle + ordinal, target - target % ordinal);
			if (!seek_to(0)) {
				fail("seeking to the next loop", seek_error);
				return;
			}
			ordinal = 0;
		} else {
			if (!publish_frame(last_sample.Get(), ordinal - 1, ordinal, true)) {
				if (!s->stop)
					fail("publishing the last video frame", E_FAIL);
				return;
			}
			last_sample.Reset();
			ended = true;
		}
		s->cv.notify_all();
	}
}

void Decoder::run_time()
{
	const INT64 seek_distance = max(frame_ticks(s, s->seek_distance), (INT64)1);
	ComPtr<IMFSample> last_sample;
	INT64 duration = 0;
	INT64 cycle = 0;
	INT64 last_pts = 0;
	INT64 last_duration = 0, fallback_duration = 0;
	INT64 seek_at = 0, backoff = 0;
	// An early landing on a forward seek can make us decode the same GOP again.
	INT64 seek_undershoot = 0;
	bool measure_undershoot = false;
	INT64 previous_target = 0;
	bool ended = false;
	bool format_changed = false;

	auto seek = [&](INT64 position) {
		if (!seek_to(position))
			return false;
		seek_at = seek_offset;
		seek_undershoot = 0;
		measure_undershoot = false;
		last_pts = 0;
		last_duration = 0;
		last_sample.Reset();
		ended = false;
		return true;
	};
	auto seek_earlier = [&] {
		if (!seek_at)
			return false;
		INT64 position = seek_at;
		if (!backoff)
			backoff = seek_distance;
		do {
			position -= min(position, backoff);
			backoff = min(backoff, INT64_MAX / 2) * 2;
			if (seek(position))
				return true;
		} while (position > 0);
		return false;
	};

	for (;;) {
		INT64 target, wanted_cycle;
		bool rewind;
		{
			std::unique_lock<std::mutex> lock(s->mutex);
			for (;;) {
				if (s->stop)
					return;
				target = playback_target(s);
				wanted_cycle = s->settings.loop && duration ? target - target % duration : 0;
				rewind = target < previous_target && target < cycle + max(last_pts, seek_at);
				if (!paused()) {
					previous_target = target;
					if (rewind)
						invalidate_frames(s);
					if (rewind || wanted_cycle > cycle || (!ended && free_slot(s) >= 0))
						break;
				}
				s->cv.wait_for(lock, std::chrono::milliseconds(100));
			}
		}

		const INT64 limit = duration ? duration : duration_hint;
		INT64 position = max(target - max(cycle, wanted_cycle), (INT64)0);
		if (limit)
			position = min(position, limit - 1);
		else
			position = 0;
		if (rewind || wanted_cycle > cycle) {
			if (rewind)
				position = limit ? min(target - wanted_cycle, limit - 1) : 0;
			if (!seek(position)) {
				fail("seeking to the requested time", seek_error);
				return;
			}
			cycle = wanted_cycle;
			backoff = 0;
		} else {
			const INT64 progress = last_pts - seek_at;
			if (!backoff && progress >= 0
			    && position - last_pts > max(seek_distance, seek_undershoot - progress)) {
				if (seek(position))
					measure_undershoot = true;
				else
					backoff = seek_distance;
			}
		}

		ComPtr<IMFSample> sample;
		DWORD flags = 0;
		LONGLONG time = 0;
		if (!read_sample(sample, flags, time))
			return;
		format_changed |= (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0;
		if (sample) {
			const INT64 pts = max(time - base_time, (LONGLONG)0);
			const INT64 clock = playback_target(s);
			if (!last_sample && seek_at && cycle + pts > clock) {
				if (seek_earlier())
					continue;
				fail("seeking to a sample at the requested time", FAILED(seek_error) ? seek_error : E_FAIL);
				return;
			}
			if (measure_undershoot) {
				seek_undershoot = max((INT64)0, seek_at - pts);
				measure_undershoot = false;
			}
			// The preceding sample still uses the old format when the reader changes formats.
			if (last_sample && pts > last_pts && cycle + pts > clock) {
				publish_frame(last_sample.Get(), cycle + last_pts, cycle + pts);
				backoff = 0;
			}
			if (format_changed && !update_format())
				return;
			format_changed = false;
			LONGLONG sample_duration = 0;
			if (SUCCEEDED(sample->GetSampleDuration(&sample_duration)) && sample_duration > 0)
				fallback_duration = sample_duration;
			last_duration = max(sample_duration, (LONGLONG)0);
			last_pts = pts;
			last_sample = std::move(sample);
		}
		if (!(flags & MF_SOURCE_READERF_ENDOFSTREAM))
			continue;
		if (!last_sample) {
			if (seek_earlier())
				continue;
			fail("finding a video frame", MF_E_END_OF_STREAM);
			return;
		}

		if (!duration)
			duration = last_pts + (last_duration ? last_duration : max(fallback_duration, max(frame_ticks(s, 1), (INT64)1)));
		const INT64 end = s->settings.loop ? cycle + duration : INT64_MAX;
		target = playback_target(s);
		if (target < end && !publish_frame(last_sample.Get(), cycle + last_pts, end, true)) {
			if (!s->stop)
				fail("publishing the last video frame", E_FAIL);
			return;
		}
		if (s->settings.loop) {
			const INT64 next_cycle = max(cycle + duration, target - target % duration);
			if (!seek(max(target - next_cycle, (INT64)0))) {
				fail("seeking to the next loop", seek_error);
				return;
			}
			cycle = next_cycle;
			backoff = 0;
		} else {
			last_sample.Reset();
			ended = true;
		}
		s->cv.notify_all();
	}
}

void Decoder::run()
{
	if (s->uses_time())
		run_time();
	else
		run_frames();
}

void run_stream(VideoStream *s)
{
	InitOnceExecuteOnce(&mf_once, load_media_foundation, NULL, NULL);
	if (!mf.loaded) {
		LogOverlay(LOG_WARNING, "Video textures need Media Foundation, which this system does not have\n");
		return;
	}

	const bool com = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED));
	const HRESULT hr = mf.Startup(MF_VERSION, MFSTARTUP_NOSOCKET);
	if (FAILED(hr)) {
		LogOverlay(LOG_WARNING, "Video textures: starting Media Foundation failed: 0x%x\n", hr);
	} else {
		if (!s->stop)
			s->vdev = get_video_device(s->adapter);
		if (s->vdev && !s->stop) {
			Decoder decoder(s);
			if (decoder.open()) {
				std::unique_lock<std::mutex> lock(s->mutex);
				s->status = VideoStream::Status::OPEN;
				s->cv.notify_all();
				s->cv.wait(lock, [s] { return s->started || s->stop; });
				lock.unlock();

				if (!s->stop) {
					decoder.run();
					lock.lock();
					const bool reopen = s->reopen;
					if (!reopen)
						s->status = VideoStream::Status::FAILED;
					lock.unlock();
					if (reopen)
						list_reopen(s);
					s->cv.notify_all();
				}
			}
		}
		mf.Shutdown();
	}
	if (com)
		CoUninitialize();
}

void release_decoder_handles(VideoStream *s)
{
	for (auto &slot : s->slots) {
		if (slot.handle)
			CloseHandle(slot.handle);
	}
	if (s->fence_handle)
		CloseHandle(s->fence_handle);
}

DWORD WINAPI video_worker(LPVOID arg)
{
	auto *s = static_cast<VideoStream*>(arg);
	run_stream(s);

	HMODULE module;
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		module = s->retired_module;
		if (!module) {
			s->worker_finished = true;
			if (s->status == VideoStream::Status::OPENING)
				s->status = VideoStream::Status::FAILED;
			s->cv.notify_all();
		}
	}
	if (module) {
		release_decoder_handles(s);
		delete s;
		FreeLibraryAndExitThread(module, 0);
	}
	return 0;
}

// The textures and fence of the decoding device opened on the engine's
bool open_shared(VideoStream *s, ID3D11Device *device)
{
	HRESULT hr = S_OK;

	if (s->readback)
		return true;
	if (s->shim) {
		ID3D12Device *device12 = dx12_shim->device;
		UINT64 signalled;

		for (VideoSlot &slot : s->slots) {
			hr = device12->OpenSharedHandle(slot.handle, IID_PPV_ARGS(&slot.source12));
			if (FAILED(hr))
				break;
			slot.source = ShimWrapTexture2D(slot.source12, D3D12_RESOURCE_STATE_COMMON);
		}
		if (SUCCEEDED(hr))
			hr = device12->OpenSharedHandle(s->fence_handle, IID_PPV_ARGS(&s->fence12));
		if (SUCCEEDED(hr)) {
			s->done12 = Dx12ShimFence(&signalled);
			s->done12->AddRef();
		}
	} else {
		ComPtr<ID3D11Device1> device1;
		ComPtr<ID3D11Device5> device5;
		ComPtr<ID3D11DeviceContext> immediate;

		hr = device->QueryInterface(IID_PPV_ARGS(&device1));
		if (SUCCEEDED(hr))
			hr = device->QueryInterface(IID_PPV_ARGS(&device5));
		for (VideoSlot &slot : s->slots) {
			if (FAILED(hr))
				break;
			hr = device1->OpenSharedResource1(slot.handle, IID_PPV_ARGS(&slot.source));
		}
		if (SUCCEEDED(hr))
			hr = device5->OpenSharedFence(s->fence_handle, IID_PPV_ARGS(&s->fence11));
		if (SUCCEEDED(hr))
			hr = device5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&s->done11));
		if (SUCCEEDED(hr)) {
			device->GetImmediateContext(&immediate);
			hr = immediate.As(&s->context4);
		}
		if (SUCCEEDED(hr))
			hr = immediate.As(&s->immediate);
	}
	if (FAILED(hr))
		LogOverlay(LOG_WARNING, "Video textures: opening the shared textures failed for %S: 0x%x\n", s->path.c_str(), hr);
	return SUCCEEDED(hr);
}

// With the mutex held
void copy_frame(VideoStream *s, ID3D11DeviceContext *context, int index)
{
	VideoSlot &slot = s->slots[index];

	if (s->readback) {
		context->UpdateSubresource(s->texture.Get(), 0, NULL, slot.pixels.data(), s->width * 4, 0);
	} else if (s->shim) {
		Dx12ShimWaitFence(s->fence12, slot.ready_value);
		// The decoder's wait, copy and release fence must be ordered on the same queue.
		ShimContext::CopyTextureOnShimList(ShimResourceOf(s->texture.Get()), ShimResourceOf(slot.source));
		// For the decoding device to write it again
		Dx12ShimTransition(ShimResourceOf(slot.source), D3D12_RESOURCE_STATE_COMMON);
		slot.release_value = Dx12ShimPendingFence();
	} else {
		s->context4->Wait(s->fence11.Get(), slot.ready_value);
		context->CopyResource(s->texture.Get(), slot.source);
		s->context4->Signal(s->done11.Get(), ++s->done_value);
		slot.release_value = s->done_value;
	}
	slot.state = VideoSlot::State::COPIED;
	s->shown = slot.position;
	s->shown_until = slot.valid_until;
	s->has_shown_frame = true;
	InterlockedIncrement((volatile LONG*)&Profiling::video_frames_shown);
}

// With the slot pinned by the stream mutex. Recorded command lists can be replayed.
HRESULT initialize_deferred_texture(VideoStream *s, ID3D11Device *device, const D3D11_TEXTURE2D_DESC &desc,
		int index, ComPtr<ID3D11Texture2D> &texture)
{
	VideoSlot &slot = s->slots[index];
	D3D11_TEXTURE2D_DESC staging_desc = desc;
	ComPtr<ID3D11Texture2D> staging;
	D3D11_MAPPED_SUBRESOURCE mapped;
	ID3D11DeviceContext4 *context = s->vdev->context.Get();

	staging_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	staging_desc.Usage = D3D11_USAGE_STAGING;
	staging_desc.BindFlags = 0;
	staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	HRESULT hr = s->vdev->device->CreateTexture2D(&staging_desc, NULL, &staging);
	if (FAILED(hr))
		return hr;

	std::lock_guard<std::mutex> lock(s->vdev->conversion_mutex);
	context->CopyResource(staging.Get(), slot.texture.Get());
	hr = context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
	if (FAILED(hr))
		return hr;
	D3D11_SUBRESOURCE_DATA data = { mapped.pData, mapped.RowPitch, 0 };
	hr = device->CreateTexture2D(&desc, &data, &texture);
	context->Unmap(staging.Get(), 0);
	if (SUCCEEDED(hr)) {
		s->shown = slot.position;
		s->shown_until = slot.valid_until;
		s->has_shown_frame = true;
		slot.state = VideoSlot::State::FREE;
		InterlockedIncrement((volatile LONG*)&Profiling::video_frames_shown);
	}
	return hr;
}

int wait_for_frame(VideoStream *s, std::unique_lock<std::mutex> &lock, bool first,
		VideoClockTime::time_point deadline)
{
	INT64 target;
	int index;
	auto needs_frame = [&] {
		reclaim(s);
		target = playback_target(s);
		index = ready_slot(s, target);
		if (s->uses_time()) {
			const bool ready = index >= 0 && target < s->slots[index].valid_until;
			const bool shown = s->shown >= 0 && s->shown <= target && target < s->shown_until;
			return !ready && (first || (s->settings.sync && !shown));
		}
		return first ? index < 0 : s->settings.sync && s->shown < target
				&& (index < 0 || s->slots[index].position < target);
	};

	if (needs_frame()) {
		auto wait = [&] {
			s->cv.notify_all();
			while (s->status != VideoStream::Status::FAILED && !s->reopen && !s->stop && needs_frame()) {
				const auto now = VideoClockTime::now();
				if (now >= deadline)
					break;
				// READY can be published before the decoder's GPU fence completes.
				s->cv.wait_until(lock, min(deadline, now + std::chrono::milliseconds(10)));
			}
		};
		if (first) {
			wait();
		} else {
			Profiling::Spike::Scope spike(Profiling::Spike::MOD_VIDEO_WAIT, s->path.c_str());
			wait();
		}
		if (needs_frame() && first)
			return -1;
	}
	return index;
}

bool failed_before_first_frame(const VideoStream *s)
{
	return s->status == VideoStream::Status::FAILED && !s->has_shown_frame;
}

bool show(VideoStream *s, std::unique_lock<std::mutex> &lock, ID3D11DeviceContext *context)
{
	int index = wait_for_frame(s, lock, false, VideoClockTime::now() + frame_wait);
	if (s->reopen)
		return true;
	if (s->status == VideoStream::Status::FAILED)
		return s->has_shown_frame;
	if (index >= 0 && s->slots[index].position != s->shown)
		copy_frame(s, context, index);
	else if (s->shown < playback_target(s) && (!s->uses_time() || s->shown_until <= playback_target(s)))
		InterlockedIncrement((volatile LONG*)&Profiling::video_frames_late);
	return true;
}

// VideoRelease takes this only after the owner's lock is released.
std::mutex frame_mutex;

using StreamSet = std::unordered_set<VideoStream*>;
std::mutex deferred_mutex;
std::unordered_map<IUnknown*, StreamSet> deferred_streams;
StreamSet native_reopens;
StreamSet shim_reopens;

enum FrameWork : unsigned { COPY_DEFERRED = 1, REOPEN_NATIVE = 2, REOPEN_SHIM = 4 };
std::atomic<unsigned> frame_work = 0;

void update_frame_work()
{
	frame_work = (deferred_streams.empty() ? 0u : COPY_DEFERRED)
		| (native_reopens.empty() ? 0u : REOPEN_NATIVE)
		| (shim_reopens.empty() ? 0u : REOPEN_SHIM);
}

void list_reopen(VideoStream *s)
{
	std::lock_guard<std::mutex> list_lock(deferred_mutex);
	if (!s->stop) {
		(s->shim ? shim_reopens : native_reopens).insert(s);
		update_frame_work();
	}
}

void list_deferred(VideoStream *s)
{
	std::lock_guard<std::mutex> list_lock(deferred_mutex);
	deferred_streams[s->immediate.Get()].insert(s);
	update_frame_work();
}

void erase_deferred(VideoStream *s)
{
	auto device = deferred_streams.find(s->immediate.Get());
	if (device == deferred_streams.end())
		return;
	device->second.erase(s);
	if (device->second.empty())
		deferred_streams.erase(device);
}

void unlist_deferred(VideoStream *s)
{
	std::lock_guard<std::mutex> list_lock(deferred_mutex);
	erase_deferred(s);
	update_frame_work();
}

void stop_stream(VideoStream *s)
{
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		s->stop = true;
	}
	s->cv.notify_all();

	std::lock_guard<std::mutex> list_lock(deferred_mutex);
	erase_deferred(s);
	(s->shim ? shim_reopens : native_reopens).erase(s);
	update_frame_work();
}

// With the owner's lock held and the stream's lock released.
VideoStream *detach_stream(VideoStream *s, bool reopen)
{
	CustomResource *resource = s->owner;
	if (VideoOwnsTexture(resource)) {
		resource->ResetVideoRuntimeState();
		resource->is_null = true;
	} else {
		resource->video = nullptr;
	}
	resource->substantiated = !reopen;
	stop_stream(s);
	return s;
}

VideoStream *retry_failed_stream(VideoStream *s)
{
	CustomResource *resource = s->owner;
	constexpr unsigned delays[] = {1, 4};
	if (resource->video_retries >= std::size(delays)) {
		LogInfo("Video texture %S: decoder retries exhausted, null until configuration reload\n", s->path.c_str());
		return detach_stream(s, false);
	}

	const unsigned delay = delays[resource->video_retries];
	resource->video_retry_due = VideoClockTime::now() + std::chrono::seconds(delay);
	LogInfo("Video texture %S: retry %u in %u s\n", s->path.c_str(), resource->video_retries + 1, delay);
	return detach_stream(s, true);
}

bool use(VideoStream *s, ID3D11DeviceContext *context, float time, unsigned frame_number)
{
	std::unique_lock<std::mutex> lock(s->mutex);

	if (s->reopen)
		return true;
	if (s->status == VideoStream::Status::FAILED)
		return s->has_shown_frame;
	if (!advance_target(s, time, frame_number))
		return true;

	if (!s->shim && context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
		s->pending = true;
		lock.unlock();
		s->cv.notify_all();
		list_deferred(s);
		return true;
	}

	const bool was_pending = std::exchange(s->pending, false);
	const bool keep = show(s, lock, context);
	lock.unlock();
	s->cv.notify_all();
	if (was_pending)
		unlist_deferred(s);
	return keep;
}

} // namespace

VideoStream *VideoSubstantiate(CustomResource *resource, ID3D11Device *device, ID3D11DeviceContext *context,
		D3D11_BIND_FLAG bind_flags, float time, unsigned frame_number)
{
	if (resource->filename.empty()) {
		resource->substantiated = true;
		return nullptr;
	}

	D3D11_TEXTURE2D_DESC desc = {};
	ComPtr<ID3D11Texture2D> texture;
	ComPtr<ID3D11ShaderResourceView> view;
	VideoStream *s = resource->video;
	const bool first_use = !s;
	const auto now = VideoClockTime::now();
	const bool retry = resource->video_retry_due != VideoClockTime::time_point{};
	if (retry && now < resource->video_retry_due)
		return nullptr;
	if (retry) {
		resource->video_retry_due = {};
		++resource->video_retries;
	}
	const auto deadline = first_use && !retry ? now + frame_wait : now;
	const bool shim = dx12_shim && device == static_cast<ID3D11Device*>(dx12_shim->shim_device);
	const bool deferred = !shim && context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE;
	LUID luid;

	Profiling::Spike::Scope spike(Profiling::Spike::MOD_VIDEO_WAIT, resource->filename.c_str());
	if (!adapter_luid(device, shim, &luid)) {
		resource->substantiated = true;
		return std::exchange(resource->video, nullptr);
	}

	resource->vk_buffer_binding.reset();
	resource->is_null = true;
	if (first_use) {
		InitD311();
		auto stream = std::make_unique<VideoStream>();
		stream->path = resource->filename;
		stream->settings = resource->video_settings;
		stream->shim = shim;
		stream->readback = shim && ShimNative();
		stream->adapter = luid;
		stream->owner = resource;
		stream->retry_opening = retry;
		stream->refreshed_frame = frame_number;
		stream->target = stream->uses_time() ? time_position(time, stream->settings.speed) : 0;
		stream->last_used = G->frame_no.load(std::memory_order_relaxed);
		stream->thread = CreateThread(NULL, 0, video_worker, stream.get(), 0, NULL);
		if (!stream->thread) {
			LogOverlay(LOG_WARNING, "Video texture %S: starting the decoder thread failed: %lu\n",
				resource->filename.c_str(), GetLastError());
			resource->substantiated = true;
			return nullptr;
		}
		s = resource->video = stream.release();
	} else if (s->shim != shim || s->adapter.HighPart != luid.HighPart || s->adapter.LowPart != luid.LowPart) {
		return detach_stream(s, true);
	}

	s->initial_bind_flags = (D3D11_BIND_FLAG)(s->initial_bind_flags | bind_flags);
	if (retry)
		return nullptr;

	VideoStream::Status status;
	{
		std::unique_lock<std::mutex> lock(s->mutex);
		if (!first_use)
			advance_target(s, time, frame_number);
		if (first_use) {
			s->cv.wait_until(lock, deadline, [s] { return s->status != VideoStream::Status::OPENING; });
		}
		status = s->status;
	}
	if (status == VideoStream::Status::OPENING) {
		if (first_use)
			LogInfo("Video texture %S: still opening after 3 s, null until the file opens\n", s->path.c_str());
		return nullptr;
	}
	if (status == VideoStream::Status::FAILED || (!s->started && !open_shared(s, device)))
		return retry_failed_stream(s);

	desc.Width = s->width;
	desc.Height = s->height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = resource->override_color_space == CustomColorSpace::LINEAR
		? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE
		| ((s->initial_bind_flags | resource->bind_flags) & D3D11_BIND_RENDER_TARGET);
	HRESULT hr = deferred || s->retry_opening ? S_OK : device->CreateTexture2D(&desc, NULL, &texture);
	bool timed_out = false;
	if (SUCCEEDED(hr)) {
		std::unique_lock<std::mutex> lock(s->mutex);
		s->started = true;
		int index = wait_for_frame(s, lock, true, deadline);

		if (s->reopen || failed_before_first_frame(s))
			hr = E_FAIL;
		else if (index < 0) {
			if (s->retry_opening)
				return nullptr;
			timed_out = true;
		} else if (deferred) {
			hr = initialize_deferred_texture(s, device, desc, index, texture);
		} else {
			if (s->retry_opening)
				hr = device->CreateTexture2D(&desc, NULL, &texture);
			if (SUCCEEDED(hr)) {
				s->texture = texture.Get();
				copy_frame(s, context, index);
			}
		}
	}
	if (timed_out) {
		// Bound until a later use copies in the first decoded frame
		std::vector<BYTE> zeros((size_t)desc.Width * desc.Height * 4);
		D3D11_SUBRESOURCE_DATA data = { zeros.data(), desc.Width * 4, 0 };

		texture.Reset();
		hr = device->CreateTexture2D(&desc, &data, &texture);
		if (SUCCEEDED(hr) && first_use)
			LogInfo("Video texture %S: no frame ready within 3 s, zeros until a frame is ready\n", s->path.c_str());
	}
	if (SUCCEEDED(hr))
		hr = device->CreateShaderResourceView(texture.Get(), nullptr, &view);
	bool reopen, failed;
	{
		std::lock_guard<std::mutex> lock(s->mutex);
		reopen = s->reopen;
		failed = failed_before_first_frame(s);
	}
	if (reopen)
		return detach_stream(s, true);
	if (failed)
		return retry_failed_stream(s);
	if (FAILED(hr)) {
		LogOverlay(LOG_WARNING, "Video textures: initializing the texture failed for %S: 0x%x\n", s->path.c_str(), hr);
		return detach_stream(s, false);
	}
	InterlockedIncrement((volatile LONG*)&Profiling::resources_created);
	s->texture = texture.Get();
	s->view = view.Get();
	s->device = device;
	resource->resource = texture.Detach();
	resource->view = view.Detach();
	resource->device = device;
	resource->is_null = false;
	resource->substantiated = true;
	LogInfo("Video texture %S: %ux%u, %u/%u fps\n", s->path.c_str(), s->width, s->height, s->fps_num, s->fps_den);

	s->cv.notify_all();
	return nullptr;
}

bool VideoOwnsTexture(const CustomResource *resource)
{
	return resource->video && resource->resource && resource->resource == resource->video->texture.Get();
}

void VideoResolveBinding(const VideoStream *stream, ID3D11Resource *&texture, ID3D11View *&view, ID3D11Device *&device)
{
	if (!stream || !stream->texture) {
		texture = nullptr;
		view = nullptr;
		device = nullptr;
	} else if (texture != stream->texture.Get()) {
		texture = stream->texture.Get();
		view = stream->view.Get();
		device = stream->device;
	}
}

VideoStream *VideoRefresh(CustomResource *resource, ID3D11DeviceContext *context, float time, unsigned frame_number)
{
	if (!resource->is_null && VideoOwnsTexture(resource) && !use(resource->video, context, time, frame_number))
		return retry_failed_stream(resource->video);
	return nullptr;
}

void VideoFrameEnd(ID3D11DeviceContext *immediate)
{
	// The shim's present holds its lock while restoring or releasing shim bindings.
	const unsigned relevant = immediate ? COPY_DEFERRED | REOPEN_NATIVE : REOPEN_NATIVE | REOPEN_SHIM;
	if (!(frame_work.load(std::memory_order_acquire) & relevant))
		return;

	ComPtr<IUnknown> identity;
	if (immediate)
		immediate->QueryInterface(IID_PPV_ARGS(&identity));
	{
		std::lock_guard<std::mutex> list_lock(deferred_mutex);
		if (native_reopens.empty() && (immediate || shim_reopens.empty()) && !deferred_streams.contains(identity.Get()))
			return;
	}

	std::vector<VideoStream*> released;
	{
		std::lock_guard<std::mutex> frame_lock(frame_mutex);
		StreamSet streams;
		{
			std::lock_guard<std::mutex> list_lock(deferred_mutex);
			streams.swap(native_reopens);
			if (!immediate)
				streams.merge(shim_reopens);
			auto device = deferred_streams.find(identity.Get());
			if (device != deferred_streams.end()) {
				streams.merge(device->second);
				deferred_streams.erase(device);
			}
			update_frame_work();
		}

		for (VideoStream *s : streams) {
			auto video_lock = s->owner->LockVideo();
			if (s->owner->video != s)
				continue;

			std::unique_lock<std::mutex> lock(s->mutex);
			if (s->reopen) {
				lock.unlock();
				released.push_back(detach_stream(s, true));
			} else if (std::exchange(s->pending, false)) {
				const bool keep = !VideoOwnsTexture(s->owner) || s->owner->is_null || show(s, lock, immediate);
				lock.unlock();
				s->cv.notify_all();
				if (keep)
					unlist_deferred(s);
				else
					released.push_back(retry_failed_stream(s));
			}
		}
	}

	for (VideoStream *s : released)
		VideoRelease(s);
}

namespace {

void release_engine_resources(VideoStream *s)
{
	if (s->shim)
		Dx12ShimLock();
	for (VideoSlot &slot : s->slots) {
		if (slot.source)
			slot.source->Release();
		if (slot.source12) {
			Dx12ShimDeferRelease(slot.source12);
			slot.source12->Release();
		}
	}
	if (s->fence12) {
		Dx12ShimDeferRelease(s->fence12);
		s->fence12->Release();
	}
	if (s->done12)
		s->done12->Release();
	if (s->shim) {
		s->view.Reset();
		s->texture.Reset();
		Dx12ShimUnlock();
	}
}

// The decoder cannot use the engine side before started is set.
bool retire_opening_worker(VideoStream *s)
{
	std::lock_guard<std::mutex> lock(s->mutex);
	if (s->worker_finished)
		return false;
	HMODULE module;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&video_worker, &module))
		return false;
	CloseHandle(s->thread);
	s->retired_module = module;
	return true;
}

} // namespace

void VideoRelease(VideoStream *s)
{
	if (!s)
		return;

	// The thread cannot finish while the loader lock is held, and a lock is
	// never released if the thread holding it was ended: the stream is left
	if (dx12_unloading) {
		s->stop = true;
		s->cv.notify_all();
		CloseHandle(s->thread);
		return;
	}

	{
		std::lock_guard<std::mutex> frame_lock(frame_mutex);
		stop_stream(s);
	}
	const bool started = s->started;
	if (!started) {
		release_engine_resources(s);
		if (retire_opening_worker(s))
			return;
	}
	WaitForSingleObject(s->thread, INFINITE);
	CloseHandle(s->thread);
	if (started)
		release_engine_resources(s);
	release_decoder_handles(s);
	delete s;
}
