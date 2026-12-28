#include <windows.h>
#include <d3d11.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <cstdio>

using namespace winrt;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;

int main(int argc, char **argv) try
{
	if (argc != 5)
		return 2;
	auto hwnd = reinterpret_cast<HWND>(strtoull(argv[1], nullptr, 10));
	wchar_t name[80]{};
	if (!GetClassNameW(hwnd, name, 80) || (wcscmp(name, L"cpu-harness") && wcscmp(name, L"Dx12Harness") && wcscmp(name, L"MenuProbeTest")))
		return 3;
	UINT x = atoi(argv[2]), y = atoi(argv[3]);
	auto expected = strtoul(argv[4], nullptr, 16);
	init_apartment();
	com_ptr<ID3D11Device> device;
	com_ptr<ID3D11DeviceContext> context;
	check_hresult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
		nullptr, 0, D3D11_SDK_VERSION, device.put(), nullptr, context.put()));
	auto dxgi = device.as<IDXGIDevice>();
	com_ptr<::IInspectable> inspect;
	check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), inspect.put()));
	auto capture = get_activation_factory<GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
	GraphicsCaptureItem item{nullptr};
	check_hresult(capture->CreateForWindow(hwnd, guid_of<GraphicsCaptureItem>(), put_abi(item)));
	auto pool = Direct3D11CaptureFramePool::CreateFreeThreaded(inspect.as<Direct3D11::IDirect3DDevice>(),
		DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, item.Size());
	auto session = pool.CreateCaptureSession(item);
	session.IsCursorCaptureEnabled(false);
	session.StartCapture();
	D3D11_TEXTURE2D_DESC desc{1, 1, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
	com_ptr<ID3D11Texture2D> pixel;
	check_hresult(device->CreateTexture2D(&desc, nullptr, pixel.put()));
	DWORD start = GetTickCount();
	unsigned value = 0;
	while (GetTickCount() - start < 2000) {
		Sleep(16);
		auto frame = pool.TryGetNextFrame();
		if (!frame)
			continue;
		auto access = frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
		com_ptr<ID3D11Texture2D> texture;
		check_hresult(access->GetInterface(__uuidof(ID3D11Texture2D), texture.put_void()));
		D3D11_BOX box{x, y, 0, x + 1, y + 1, 1};
		context->CopySubresourceRegion(pixel.get(), 0, 0, 0, 0, texture.get(), 0, &box);
		D3D11_MAPPED_SUBRESOURCE mapped{};
		check_hresult(context->Map(pixel.get(), 0, D3D11_MAP_READ, 0, &mapped));
		value = *static_cast<const unsigned *>(mapped.pData) & 0xffffff;
		context->Unmap(pixel.get(), 0);
		if (abs(GetRValue(value) - GetRValue(expected)) + abs(GetGValue(value) - GetGValue(expected)) +
				abs(GetBValue(value) - GetBValue(expected)) < 24)
			return 0;
	}
	printf("Actual %06x, expected %06lx\n", value, expected);
	return 1;
} catch (hresult_error const &error) {
	printf("Graphics capture failed with %08x\n", unsigned(error.code().value));
	return 4;
}
