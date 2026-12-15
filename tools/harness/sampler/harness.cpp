// Checks the ps-s0 = ResourceSampler bindings of d3d11.dll without a game.
// Loads the d3d11.dll next to the run folder given, makes a device and swap
// chain through it, binds "game" state (a point/wrap sampler on every slot the
// ini touches, a 2x1 texture with texels 0 and 1, an 8x1 float render target and
// an 8 element RWBuffer), presents (which runs the ini's [Present]) and prints
// what the custom shaders sampled and which samplers are bound afterwards,
// then checks those of the last frame against what case/d3dx.ini asks for.
// It also checks the views of two ->Region() buffer copies, and [Filter]
// matching against two 9x8 textures bound at ps-t2 and ps-t3 of a "game"
// pixel shader, whose dHashes the harness works out itself.
//
//   harness.exe <run folder> [frames] [warp|hash|hash-warp]
//
// Exits with 2 when a check fails, 1 when the DLL or D3D11 fails.

#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include "../common/window.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <float.h>
#include <intrin.h>

#pragma comment(lib, "user32.lib")

typedef HRESULT (WINAPI *CreateFn)(IDXGIAdapter*, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL*, UINT, UINT,
		const DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, ID3D11Device**, D3D_FEATURE_LEVEL*, ID3D11DeviceContext**);

#define CHECK(call) do { HRESULT hr_ = (call); if (FAILED(hr_)) { printf("FAILED %s = 0x%08x\n", #call, (unsigned)hr_); exit(1); } } while (0)

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static int failures;

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	return DefWindowProcW(hwnd, msg, wp, lp);
}

static void expect(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "PASS" : "FAIL", what);
	failures += !ok;
}

static bool close_to(float a, float b)
{
	return a > b - 0.01f && a < b + 0.01f;
}

static void write_hash_region(ID3D11Buffer *buffer, D3D11_MAP mode, int value)
{
	D3D11_MAPPED_SUBRESOURCE mapped;
	CHECK(ctx->Map(buffer, 0, mode, 0, &mapped));
	if (mode == D3D11_MAP_WRITE_DISCARD)
		memset(mapped.pData, 0, 32);
	memset(static_cast<char*>(mapped.pData) + 16, value, 16);
	ctx->Unmap(buffer, 0);
}

static void check_hash_results(ID3D11Buffer *marker)
{
	ID3D11Buffer *results[6] = {};
	ctx->CSGetConstantBuffers(8, 6, results);
	expect("new reference region differs from the original", results[0] == marker);
	expect("NO_OVERWRITE matches the new reference region", results[1] == marker);
	expect("DISCARD matches the new reference region", results[2] == marker);
	expect("DISCARD reference tracks the source and its byte range", results[3] == marker);
	expect("NO_OVERWRITE reference tracks the source", results[4] == marker);
	expect("copy keeps the original region", results[5] == marker);
	for (auto *buffer : results)
		if (buffer) buffer->Release();
	ID3D11Buffer *empty[6] = {};
	ctx->CSSetConstantBuffers(8, 6, empty);
}

static Microsoft::WRL::ComPtr<ID3DBlob> compile_shader(const char *source, const char *profile)
{
	static HMODULE compiler = LoadLibraryA("d3dcompiler_47.dll");
	static auto compile = compiler ? reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
	if (!compile) {
		printf("cannot load D3DCompile from d3dcompiler_47.dll\n");
		exit(1);
	}
	Microsoft::WRL::ComPtr<ID3DBlob> code;
	CHECK(compile(source, strlen(source), nullptr, nullptr, nullptr, "main", profile, 0, 0, &code, nullptr));
	return code;
}

static void check_partial_copy(ID3D11RenderTargetView *rtv, bool warm)
{
	using Microsoft::WRL::ComPtr;
	unsigned char expected[512];
	memset(expected, 73, sizeof(expected));
	D3D11_BUFFER_DESC desc = {};
	desc.ByteWidth = sizeof(expected);
	desc.Usage = D3D11_USAGE_DYNAMIC;
	desc.BindFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
	srv_desc.Format = DXGI_FORMAT_R32_UINT;
	srv_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	srv_desc.Buffer.NumElements = sizeof(expected) / 4;

	ComPtr<ID3D11Buffer> buffers[3];
	ComPtr<ID3D11ShaderResourceView> views[3];
	for (int i = 0; i < 3; ++i) {
		CHECK(dev->CreateBuffer(&desc, nullptr, &buffers[i]));
		CHECK(dev->CreateShaderResourceView(buffers[i].Get(), &srv_desc, &views[i]));
		D3D11_MAPPED_SUBRESOURCE map;
		CHECK(ctx->Map(buffers[i].Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map));
		memset(map.pData, i == 1 ? 99 : 73, sizeof(expected));
		ctx->Unmap(buffers[i].Get(), 0);
	}
	float clear[4] = {};
	ctx->CSSetShaderResources(5, 1, views[0].GetAddressOf());
	ctx->CSSetShaderResources(7, 1, views[2].GetAddressOf());
	if (warm)
		ctx->ClearRenderTargetView(rtv, clear);

	D3D11_MAPPED_SUBRESOURCE map;
	CHECK(ctx->Map(buffers[0].Get(), 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &map));
	memset(static_cast<char*>(map.pData) + 256, 42, 16);
	ctx->Unmap(buffers[0].Get(), 0);
	D3D11_BOX box = {0, 0, 0, 16, 1, 1};
	ctx->CopySubresourceRegion(buffers[0].Get(), 0, 128, 0, 0, buffers[1].Get(), 0, &box);

	memset(expected + 128, 99, 16);
	memset(expected + 256, 42, 16);
	CHECK(ctx->Map(buffers[2].Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map));
	memcpy(map.pData, expected, sizeof(expected));
	ctx->Unmap(buffers[2].Get(), 0);
	desc.Usage = D3D11_USAGE_STAGING;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	desc.BindFlags = 0;
	ComPtr<ID3D11Buffer> staging;
	CHECK(dev->CreateBuffer(&desc, nullptr, &staging));
	ctx->CopyResource(staging.Get(), buffers[0].Get());
	CHECK(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map));
	expect("GPU bytes after NO_OVERWRITE and partial copy", !memcmp(map.pData, expected, sizeof(expected)));
	ctx->Unmap(staging.Get(), 0);

	srv_desc.Buffer.FirstElement = 32;
	srv_desc.Buffer.NumElements = 4;
	ComPtr<ID3D11ShaderResourceView> subview;
	CHECK(dev->CreateShaderResourceView(buffers[2].Get(), &srv_desc, &subview));
	ctx->CSSetShaderResources(9, 1, subview.GetAddressOf());
	ID3D11ShaderResourceView *empty = nullptr;
	ID3D11ShaderResourceView *view_results[4] = {};
	ctx->CSSetShaderResources(11, 4, view_results);
	ctx->CSSetShaderResources(8, 1, &empty);
	ctx->ClearRenderTargetView(rtv, clear);
	ComPtr<ID3D11ShaderResourceView> result;
	ctx->CSGetShaderResources(8, 1, &result);
	expect(warm ? "partial copy to a cached buffer" : "partial copy to an uncached buffer", result == views[2]);
	ctx->CSGetShaderResources(11, 4, view_results);
	expect("scalar, pool and nested refs keep the SRV byte range", view_results[0] == views[2].Get());
	expect("region copy from a pool SRV ref hashes the selected bytes", view_results[1] == views[2].Get());
	expect("full copy of an offset SRV hashes from byte zero", view_results[2] == views[2].Get());
	expect("copy_desc exposes no hash for a previously copied buffer", view_results[3] == views[2].Get());
	for (auto *view : view_results)
		if (view) view->Release();
	ctx->CSSetShaderResources(9, 1, &empty);
}

static void check_gpu_buffer_write(ID3D11RenderTargetView *rtv)
{
	using Microsoft::WRL::ComPtr;
	auto code = compile_shader("RWBuffer<uint> data : register(u0); [numthreads(1,1,1)] void main() { data[0] = 0; }", "cs_5_0");
	ComPtr<ID3D11ComputeShader> shader;
	CHECK(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader));
	UINT expected[128] = {1};
	D3D11_BUFFER_DESC desc = {};
	desc.ByteWidth = sizeof(expected);
	desc.BindFlags = D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
	uav_desc.Format = DXGI_FORMAT_R32_UINT;
	uav_desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	uav_desc.Buffer.NumElements = ARRAYSIZE(expected);
	D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
	srv_desc.Format = DXGI_FORMAT_R32_UINT;
	srv_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	srv_desc.Buffer.NumElements = ARRAYSIZE(expected);
	D3D11_SUBRESOURCE_DATA initial = {expected};
	ComPtr<ID3D11Buffer> target;
	ComPtr<ID3D11ShaderResourceView> srv;
	ComPtr<ID3D11UnorderedAccessView> uav;
	CHECK(dev->CreateBuffer(&desc, &initial, &target));
	CHECK(dev->CreateShaderResourceView(target.Get(), &srv_desc, &srv));
	CHECK(dev->CreateUnorderedAccessView(target.Get(), &uav_desc, &uav));
	desc.BindFlags &= ~D3D11_BIND_UNORDERED_ACCESS;
	auto verify = [&](const char *label) {
		ComPtr<ID3D11Buffer> reference;
		ComPtr<ID3D11ShaderResourceView> view, result;
		CHECK(dev->CreateBuffer(&desc, &initial, &reference));
		CHECK(dev->CreateShaderResourceView(reference.Get(), &srv_desc, &view));
		ID3D11ShaderResourceView *inputs[] = {srv.Get(), nullptr, view.Get(), nullptr};
		ctx->CSSetShaderResources(5, ARRAYSIZE(inputs), inputs);
		const float clear[4] = {};
		ctx->ClearRenderTargetView(rtv, clear);
		ctx->CSGetShaderResources(8, 1, &result);
		expect(label, result == view);
		ID3D11ShaderResourceView *empty[4] = {};
		ctx->CSSetShaderResources(5, ARRAYSIZE(empty), empty);
	};
	verify("initial HashRegion of a GPU-writable buffer");
	ctx->CSSetShader(shader.Get(), nullptr, 0);
	ctx->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
	ctx->Dispatch(1, 1, 1);
	ID3D11UnorderedAccessView *unbound = nullptr;
	ctx->CSSetUnorderedAccessViews(0, 1, &unbound, nullptr);
	ctx->CSSetShader(nullptr, nullptr, 0);
	expected[0] = 0;
	expected[32] = 77;
	D3D11_BOX update = {128, 0, 0, 132, 1, 1};
	ctx->UpdateSubresource(target.Get(), 0, &update, expected + 32, 0, 0);
	verify("HashRegion includes the GPU write outside the partial CPU upload");
}

static void write_bytes(ID3D11DeviceContext *context, ID3D11Buffer *buffer, D3D11_MAP mode,
		const unsigned char *bytes, UINT offset, UINT count)
{
	D3D11_MAPPED_SUBRESOURCE mapped;
	CHECK(context->Map(buffer, 0, mode, 0, &mapped));
	memcpy(static_cast<unsigned char*>(mapped.pData) + offset, bytes + offset, count);
	context->Unmap(buffer, 0);
}

static void check_buffer_history(ID3D11RenderTargetView *rtv)
{
	using Microsoft::WRL::ComPtr;
	constexpr UINT width = 64;
	unsigned char expected[width], future[width];
	memset(expected, 73, width);
	memset(future, 99, width);
	D3D11_BUFFER_DESC desc = {};
	desc.ByteWidth = width;
	desc.Usage = D3D11_USAGE_DYNAMIC;
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	ComPtr<ID3D11Buffer> source, reference, staging;
	CHECK(dev->CreateBuffer(&desc, nullptr, &source));
	CHECK(dev->CreateBuffer(&desc, nullptr, &reference));
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	CHECK(dev->CreateBuffer(&desc, nullptr, &staging));
	ID3D11Buffer *pair[] = {source.Get(), reference.Get()};
	ctx->CSSetConstantBuffers(0, 2, pair);

	const float clear[4] = {};
	auto verify = [&](const char *label) {
		write_bytes(ctx, reference.Get(), D3D11_MAP_WRITE_DISCARD, expected, 0, width);
		ctx->CopyResource(staging.Get(), source.Get());
		D3D11_MAPPED_SUBRESOURCE mapped;
		CHECK(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
		const bool bytes_match = !memcmp(mapped.pData, expected, width);
		ctx->Unmap(staging.Get(), 0);
		ID3D11Buffer *empty = nullptr;
		ctx->CSSetConstantBuffers(8, 1, &empty);
		ctx->ClearRenderTargetView(rtv, clear);
		ComPtr<ID3D11Buffer> marker;
		ctx->CSGetConstantBuffers(8, 1, &marker);
		expect(label, bytes_match && marker.Get() == reference.Get());
	};

	write_bytes(ctx, source.Get(), D3D11_MAP_WRITE_DISCARD, expected, 0, width);
	verify("initial GPU bytes and hash");
	ComPtr<ID3D11DeviceContext> deferred;
	CHECK(dev->CreateDeferredContext(0, &deferred));
	ComPtr<ID3D11CommandList> list;
	write_bytes(deferred.Get(), source.Get(), D3D11_MAP_WRITE_DISCARD, future, 0, width);
	CHECK(deferred->FinishCommandList(FALSE, &list));
	verify("recording alone preserves immediate bytes and hash");
	memset(expected + 16, 99, 16);
	write_bytes(ctx, source.Get(), D3D11_MAP_WRITE_NO_OVERWRITE, expected, 16, 16);
	verify("immediate write before execution reaches GPU");
	for (unsigned i = 0; i < 2; ++i) {
		ctx->ExecuteCommandList(list.Get(), TRUE);
		memcpy(expected, future, width);
		verify(i ? "replaying the list updates bytes and hash" : "executing the list updates bytes and hash");
		memset(expected, 73, width);
		write_bytes(ctx, source.Get(), D3D11_MAP_WRITE_DISCARD, expected, 0, width);
		verify("immediate overwrite after list execution");
	}
	list.Reset();
	write_bytes(deferred.Get(), source.Get(), D3D11_MAP_WRITE_DISCARD, future, 0, width);
	CHECK(deferred->FinishCommandList(FALSE, &list));
	list.Reset();
	verify("dropping an unexecuted list preserves bytes and hash");

	{
		D3D11_BUFFER_DESC fixed = {};
		fixed.ByteWidth = width;
		fixed.Usage = D3D11_USAGE_DEFAULT;
		fixed.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		D3D11_SUBRESOURCE_DATA before = {expected}, after = {future};
		ComPtr<ID3D11Buffer> target, replacement;
		CHECK(dev->CreateBuffer(&fixed, &before, &target));
		CHECK(dev->CreateBuffer(&fixed, &after, &replacement));
		ID3D11Buffer *bound[] = {target.Get(), reference.Get()};
		ID3D11Buffer *empty = nullptr;
		ctx->CSSetConstantBuffers(0, 2, bound);
		ctx->CSSetConstantBuffers(8, 1, &empty);
		ctx->ClearRenderTargetView(rtv, clear);
		ComPtr<ID3D11Buffer> marker;
		ctx->CSGetConstantBuffers(8, 1, &marker);
		expect("immediate hash of a default buffer before a deferred copy", marker.Get() == reference.Get());

		deferred->CSSetConstantBuffers(0, 2, bound);
		deferred->CopyResource(target.Get(), replacement.Get());
		deferred->ClearRenderTargetView(rtv, clear);
		marker.Reset();
		deferred->CSGetConstantBuffers(8, 1, &marker);
		expect("deferred hash skips a buffer the list wrote", !marker);
		CHECK(deferred->FinishCommandList(FALSE, &list));
		list.Reset();
		ctx->CSSetConstantBuffers(0, 2, pair);
		ctx->CSSetConstantBuffers(8, 1, &empty);
	}

	write_bytes(ctx, source.Get(), D3D11_MAP_WRITE_DISCARD, expected, 0, width);
	write_bytes(ctx, reference.Get(), D3D11_MAP_WRITE_DISCARD, future, 0, width);
	ctx->CSSetConstantBuffers(4, 1, reference.GetAddressOf());
	ctx->CSSetConstantBuffers(7, 1, reference.GetAddressOf());
	ctx->ClearRenderTargetView(rtv, clear);
	ctx->ClearRenderTargetView(rtv, clear);
	ComPtr<ID3D11Buffer> alias, copy, pool, alias_match, pool_match;
	ctx->CSGetConstantBuffers(3, 1, &alias);
	ctx->CSGetConstantBuffers(5, 1, &copy);
	ctx->CSGetConstantBuffers(6, 1, &pool);
	ctx->CSGetConstantBuffers(9, 1, &alias_match);
	ctx->CSGetConstantBuffers(10, 1, &pool_match);
	expect("pool range ref replaces the old copy's binding and hash",
		pool.Get() == source.Get() && pool_match.Get() == source.Get());
	bool correct = alias && alias.Get() == copy.Get();
	if (correct) {
		ctx->CopyResource(staging.Get(), alias.Get());
		D3D11_MAPPED_SUBRESOURCE mapped;
		CHECK(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped));
		correct = !memcmp(mapped.pData, future, width);
		ctx->Unmap(staging.Get(), 0);
	}
	expect("ref follows GPU bytes when a copy reuses its allocation", correct && alias_match.Get() == reference.Get());

	unsigned char larger[2 * width];
	memset(larger, 41, sizeof(larger));
	reference->GetDesc(&desc);
	desc.ByteWidth = sizeof(larger);
	ComPtr<ID3D11Buffer> replacement;
	CHECK(dev->CreateBuffer(&desc, nullptr, &replacement));
	write_bytes(ctx, replacement.Get(), D3D11_MAP_WRITE_DISCARD, larger, 0, sizeof(larger));
	ctx->CSSetConstantBuffers(1, 1, replacement.GetAddressOf());
	ctx->ClearRenderTargetView(rtv, clear);
	ComPtr<ID3D11Buffer> new_copy, retained_alias;
	ctx->CSGetConstantBuffers(5, 1, &new_copy);
	ctx->CSGetConstantBuffers(3, 1, &retained_alias);
	alias_match.Reset();
	ctx->CSGetConstantBuffers(9, 1, &alias_match);
	expect("ref keeps its allocation and hash when a copy changes size", retained_alias.Get() == alias.Get()
		&& new_copy && new_copy.Get() != retained_alias.Get() && alias_match.Get() == reference.Get());
}

static void check_command_list_values(ID3D11RenderTargetView *rtv)
{
	using Microsoft::WRL::ComPtr;
	const float values[] = {42.0f, 0.0f, 0.0f, 0.0f};
	D3D11_SUBRESOURCE_DATA data = {values};
	D3D11_BUFFER_DESC desc = {};
	desc.ByteWidth = sizeof(values);
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	ComPtr<ID3D11Buffer> source, vertex, marker, range_first, range_second;
	CHECK(dev->CreateBuffer(&desc, &data, &source));
	D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
	srv_desc.Format = DXGI_FORMAT_R32_FLOAT;
	srv_desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	srv_desc.Buffer.NumElements = ARRAYSIZE(values);
	ComPtr<ID3D11ShaderResourceView> view;
	CHECK(dev->CreateShaderResourceView(source.Get(), &srv_desc, &view));
	ctx->CSSetShaderResources(20, 1, view.GetAddressOf());

	desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
	CHECK(dev->CreateBuffer(&desc, nullptr, &vertex));
	const UINT stride = 8, offset = 0;
	ctx->IASetVertexBuffers(0, 1, vertex.GetAddressOf(), &stride, &offset);
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	CHECK(dev->CreateBuffer(&desc, nullptr, &marker));
	CHECK(dev->CreateBuffer(&desc, nullptr, &range_first));
	CHECK(dev->CreateBuffer(&desc, &data, &range_second));
	ID3D11Buffer *inputs[] = {marker.Get(), range_first.Get(), range_second.Get()};
	ctx->CSSetConstantBuffers(0, ARRAYSIZE(inputs), inputs);
	ID3D11Buffer *results[6] = {};
	ctx->CSSetConstantBuffers(8, ARRAYSIZE(results), results);

	const float clear[4] = {};
	view->AddRef();
	const ULONG refs_before = view->Release();
	ctx->ClearRenderTargetView(rtv, clear);
	view->AddRef();
	expect("store releases its source SRV on readback and out-of-bounds paths", view->Release() == refs_before);
	ctx->CSGetConstantBuffers(8, ARRAYSIZE(results), results);
	expect("store reads the source value and zeroes an out-of-bounds read", results[0] == marker.Get());
	expect("a custom resource reports the actual stride of its source buffer", results[1] == marker.Get());
	expect("ring index -1 selects the last element of a three-element pool", results[2] == marker.Get());
	expect("a fractional range that selects five elements is rejected in a four-element pool", !results[3]);
	expect("INI float values preserve signed zero and subnormals on underflow", results[4] == marker.Get());
	expect("expression floats preserve underflow and overflow results", results[5] == marker.Get());
	for (auto *buffer : results)
		if (buffer) buffer->Release();

	ID3D11Buffer *range_results[5] = {};
	ctx->CSGetConstantBuffers(3, ARRAYSIZE(range_results), range_results);
	expect("pool range ref wraps negative bounds and preserves elements outside the range",
		range_results[0] == range_first.Get() && range_results[1] == range_second.Get() && range_results[2] == marker.Get());
	expect("overlapping pool ranges keep the original source order", range_results[3] == range_second.Get());
	expect("pool range copy defaults to copying the buffer contents",
		range_results[4] && range_results[4] != range_second.Get());
	for (auto *buffer : range_results)
		if (buffer) buffer->Release();
}

static void check_mapped_hashes(IDXGISwapChain *swap)
{
	ID3D11Texture2D *back_buffer;
	ID3D11RenderTargetView *rtv;
	CHECK(swap->GetBuffer(0, IID_PPV_ARGS(&back_buffer)));
	CHECK(dev->CreateRenderTargetView(back_buffer, nullptr, &rtv));
	back_buffer->Release();
	D3D11_BUFFER_DESC desc = {};
	desc.ByteWidth = 32;
	desc.Usage = D3D11_USAGE_DYNAMIC;
	desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	ID3D11Buffer *buffers[3] = {};
	for (unsigned i = 0; i < 2; ++i) {
		CHECK(dev->CreateBuffer(&desc, nullptr, &buffers[i]));
		write_hash_region(buffers[i], D3D11_MAP_WRITE_DISCARD, 41);
	}
	ctx->CSSetConstantBuffers(5, 2, buffers);
	float clear[4] = {};
	ctx->ClearRenderTargetView(rtv, clear);

	write_hash_region(buffers[0], D3D11_MAP_WRITE_NO_OVERWRITE, 42);
	write_hash_region(buffers[1], D3D11_MAP_WRITE_DISCARD, 42);
	CHECK(dev->CreateBuffer(&desc, nullptr, &buffers[2]));
	write_hash_region(buffers[2], D3D11_MAP_WRITE_DISCARD, 42);
	ctx->CSSetConstantBuffers(7, 1, &buffers[2]);
	ctx->ClearRenderTargetView(rtv, clear);
	puts("same frame");
	check_hash_results(buffers[2]);
	CHECK(swap->Present(0, 0));
	puts("after Present");
	check_hash_results(buffers[2]);
	check_partial_copy(rtv, false);
	check_partial_copy(rtv, true);
	check_gpu_buffer_write(rtv);
	check_buffer_history(rtv);
	check_command_list_values(rtv);
	for (auto *buffer : buffers)
		buffer->Release();
	rtv->Release();
}

// A 9x8 pattern whose texel centres are exactly where the dHash shader
// samples, so the hash follows from the bytes: bit y * 8 + x is set when
// texel (x, y) is brighter than texel (x + 1, y). Must match the
// match_dhash values of case/d3dx.ini.
static void filter_pattern(int a, int b, int c, unsigned char out[8][9][4])
{
	for (int y = 0; y < 8; y++)
		for (int x = 0; x < 9; x++)
			for (int i = 0; i < 4; i++)
				out[y][x][i] = (unsigned char)((x * a + y * b + c) % 200 + 20);
}

static unsigned long long filter_dhash(unsigned char texels[8][9][4])
{
	unsigned long long hash = 0;

	for (int y = 0; y < 8; y++)
		for (int x = 0; x < 8; x++)
			if (texels[y][x][0] > texels[y][x + 1][0])
				hash |= 1ull << (y * 8 + x);
	return hash;
}

// The game's pixel shader of the filter checks, declaring t2 and t3
static ID3D11PixelShader *filter_game_shader()
{
	static const char source[] =
		"Texture2D<float4> a : register(t2);\n"
		"Texture2D<float4> b : register(t3);\n"
		"float4 main(float4 pos : SV_Position) : SV_Target0 { return a.Load(int3(0, 0, 0)) + b.Load(int3(0, 0, 0)); }\n";
	auto code = compile_shader(source, "ps_5_0");
	ID3D11PixelShader *shader;
	CHECK(dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), NULL, &shader));
	return shader;
}

typedef void (STDMETHODCALLTYPE ID3D11DeviceContext::*GetSamplersFn)(UINT, UINT, ID3D11SamplerState**);
typedef void (STDMETHODCALLTYPE ID3D11DeviceContext::*SetSamplersFn)(UINT, UINT, ID3D11SamplerState*const*);

static const struct {
	const char *name;
	GetSamplersFn get;
	SetSamplersFn set;
} stages[] = {
	{ "vs", &ID3D11DeviceContext::VSGetSamplers, &ID3D11DeviceContext::VSSetSamplers },
	{ "hs", &ID3D11DeviceContext::HSGetSamplers, &ID3D11DeviceContext::HSSetSamplers },
	{ "ds", &ID3D11DeviceContext::DSGetSamplers, &ID3D11DeviceContext::DSSetSamplers },
	{ "gs", &ID3D11DeviceContext::GSGetSamplers, &ID3D11DeviceContext::GSSetSamplers },
	{ "ps", &ID3D11DeviceContext::PSGetSamplers, &ID3D11DeviceContext::PSSetSamplers },
	{ "cs", &ID3D11DeviceContext::CSGetSamplers, &ID3D11DeviceContext::CSSetSamplers },
};

static ID3D11SamplerState *bound(int stage, UINT slot)
{
	ID3D11SamplerState *s = NULL;
	(ctx->*stages[stage].get)(slot, 1, &s);
	if (s)
		s->Release();
	return s;
}

static void describe(int stage, UINT slot, ID3D11SamplerState *game)
{
	ID3D11SamplerState *s = bound(stage, slot);
	D3D11_SAMPLER_DESC d;

	if (!s) {
		printf("  %s-s%u: null\n", stages[stage].name, slot);
		return;
	}
	if (s == game) {
		printf("  %s-s%u: game sampler\n", stages[stage].name, slot);
		return;
	}
	s->GetDesc(&d);
	printf("  %s-s%u: filter=0x%x address=%d/%d/%d bias=%g aniso=%u cmp=%d border=%g,%g,%g,%g lod=%g..%g\n",
		stages[stage].name, slot, d.Filter, d.AddressU, d.AddressV, d.AddressW, d.MipLODBias, d.MaxAnisotropy,
		d.ComparisonFunc, d.BorderColor[0], d.BorderColor[1], d.BorderColor[2], d.BorderColor[3], d.MinLOD, d.MaxLOD);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		printf("harness.exe <run folder> [frames] [warp|hash|hash-warp]\n");
		return 1;
	}
	int frames = argc > 2 ? atoi(argv[2]) : 2;
	setvbuf(stdout, NULL, _IONBF, 0);

	char dll[MAX_PATH];
	_snprintf(dll, MAX_PATH, "%s\\d3d11.dll", argv[1]);
	HMODULE lib = LoadLibraryA(dll);
	if (!lib) {
		printf("cannot load %s: %lu\n", dll, GetLastError());
		return 1;
	}
	CreateFn create = (CreateFn)GetProcAddress(lib, "D3D11CreateDeviceAndSwapChain");
	if (!create) {
		printf("%s does not export D3D11CreateDeviceAndSwapChain\n", dll);
		return 1;
	}

	WNDCLASSW wc = {};
	wc.lpfnWndProc = window_proc;
	wc.hInstance = GetModuleHandleW(NULL);
	wc.lpszClassName = L"sampler-harness";
	RegisterClassW(&wc);
	HWND window = CreateWindowW(wc.lpszClassName, L"sampler-harness", WS_OVERLAPPEDWINDOW, 40, 40, 320, 120, NULL, NULL, wc.hInstance, NULL);
	show_harness_window(window);

	DXGI_SWAP_CHAIN_DESC scd = {};
	scd.BufferDesc.Width = 64;
	scd.BufferDesc.Height = 16;
	scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	scd.SampleDesc.Count = 1;
	scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	scd.BufferCount = 2;
	scd.OutputWindow = window;
	scd.Windowed = TRUE;
	scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
	D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
	IDXGISwapChain *swap;
	const bool hash_case = argc > 3 && (!strcmp(argv[3], "hash") || !strcmp(argv[3], "hash-warp"));
	const auto driver = argc > 3 && (!strcmp(argv[3], "warp") || !strcmp(argv[3], "hash-warp")) ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE;
	CHECK(create(NULL, driver, NULL, 0, &level, 1, D3D11_SDK_VERSION, &scd, &swap, &dev, NULL, &ctx));
	if (hash_case) {
		check_mapped_hashes(swap);
		return failures ? 2 : 0;
	}

	// Texels 0 and 1: linear at u = 0.6 gives 0.7, point gives 1
	float texels[8] = { 0, 0, 0, 0, 1, 1, 1, 1 };
	D3D11_TEXTURE2D_DESC td = {};
	td.Width = 2; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1;
	td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	td.SampleDesc.Count = 1;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA init = { texels, sizeof(texels), 0 };
	ID3D11Texture2D *tex;
	ID3D11ShaderResourceView *srv;
	CHECK(dev->CreateTexture2D(&td, &init, &tex));
	CHECK(dev->CreateShaderResourceView(tex, NULL, &srv));

	td.Width = 8;
	td.BindFlags = D3D11_BIND_RENDER_TARGET;
	ID3D11Texture2D *rt, *rt_staging;
	ID3D11RenderTargetView *rtv;
	CHECK(dev->CreateTexture2D(&td, NULL, &rt));
	CHECK(dev->CreateRenderTargetView(rt, NULL, &rtv));
	td.BindFlags = 0;
	td.Usage = D3D11_USAGE_STAGING;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	CHECK(dev->CreateTexture2D(&td, NULL, &rt_staging));

	D3D11_BUFFER_DESC bd = {};
	bd.ByteWidth = 16 * 16;
	bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	ID3D11Buffer *buf, *buf_staging;
	CHECK(dev->CreateBuffer(&bd, NULL, &buf));
	bd.BindFlags = 0;
	bd.Usage = D3D11_USAGE_STAGING;
	bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	CHECK(dev->CreateBuffer(&bd, NULL, &buf_staging));
	D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
	ud.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	ud.Buffer.NumElements = 16;
	ID3D11UnorderedAccessView *uav;
	CHECK(dev->CreateUnorderedAccessView(buf, &ud, &uav));

	// The game's constant buffer at cs-cb1 for CustomShaderRegion: float4 i
	// holds i, so byte 256 starts the value 16
	float constants[32][4];
	for (int i = 0; i < 32; i++)
		constants[i][0] = constants[i][1] = constants[i][2] = constants[i][3] = (float)i;
	bd = {};
	bd.ByteWidth = sizeof(constants);
	bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	D3D11_SUBRESOURCE_DATA cb_init = { constants, 0, 0 };
	ID3D11Buffer *cb;
	CHECK(dev->CreateBuffer(&bd, &cb_init, &cb));

	D3D11_SAMPLER_DESC sd = {};
	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	sd.MaxAnisotropy = 1;
	sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
	sd.MaxLOD = 7.0f;  // Unlike anything the ini makes
	ID3D11SamplerState *game;
	CHECK(dev->CreateSamplerState(&sd, &game));

	static unsigned char pattern_a[8][9][4], pattern_b[8][9][4];
	filter_pattern(37, 91, 11, pattern_a);
	filter_pattern(53, 29, 7, pattern_b);
	unsigned long long dhash_a = filter_dhash(pattern_a), dhash_b = filter_dhash(pattern_b);
	unsigned distance_ab = (unsigned)__popcnt64(dhash_a ^ dhash_b);
	printf("filter textures: dhash a=%016llx b=%016llx, distance %u\n", dhash_a, dhash_b, distance_ab);
	td = {};
	td.Width = 9; td.Height = 8; td.MipLevels = 1; td.ArraySize = 1;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	ID3D11Texture2D *tex_a, *tex_b;
	ID3D11ShaderResourceView *filter_srvs[2];
	D3D11_SUBRESOURCE_DATA init_a = { pattern_a, 9 * 4, 0 }, init_b = { pattern_b, 9 * 4, 0 };
	CHECK(dev->CreateTexture2D(&td, &init_a, &tex_a));
	CHECK(dev->CreateTexture2D(&td, &init_b, &tex_b));
	CHECK(dev->CreateShaderResourceView(tex_a, NULL, &filter_srvs[0]));
	CHECK(dev->CreateShaderResourceView(tex_b, NULL, &filter_srvs[1]));
	ID3D11PixelShader *filter_game = filter_game_shader();

	for (int frame = 0; frame < frames; frame++) {
		ID3D11SamplerState *games[16];
		for (int i = 0; i < 16; i++)
			games[i] = game;
		for (int stage = 0; stage < 6; stage++)
			(ctx->*stages[stage].set)(0, 16, games);

		float clear[4] = { -1, -1, -1, -1 };
		UINT clear_uav[4] = { 0xbf800000, 0xbf800000, 0xbf800000, 0xbf800000 };
		ctx->ClearRenderTargetView(rtv, clear);
		ctx->ClearUnorderedAccessViewUint(uav, clear_uav);
		ctx->OMSetRenderTargets(1, &rtv, NULL);
		D3D11_VIEWPORT vp = { 0, 0, 8, 1, 0, 1 };
		ctx->RSSetViewports(1, &vp);
		ctx->PSSetShaderResources(0, 1, &srv);
		ctx->PSSetShaderResources(2, 2, filter_srvs);
		ctx->PSSetShader(filter_game, NULL, 0);
		ctx->CSSetShaderResources(0, 1, &srv);
		ctx->CSSetShaderResources(13, 2, filter_srvs);
		ID3D11ShaderResourceView *empty[3] = {};
		ctx->CSSetShaderResources(20, 3, empty);
		ctx->CSSetUnorderedAccessViews(0, 1, &uav, NULL);
		ctx->CSSetConstantBuffers(1, 1, &cb);

		CHECK(swap->Present(0, 0));

		ID3D11UnorderedAccessView *no_uav = NULL;
		ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, NULL);
		ctx->CopyResource(rt_staging, rt);
		ctx->CopyResource(buf_staging, buf);
		D3D11_MAPPED_SUBRESOURCE map;
		float px[8][4], cs[16][4];
		CHECK(ctx->Map(rt_staging, 0, D3D11_MAP_READ, 0, &map));
		memcpy(px, map.pData, sizeof(px));
		ctx->Unmap(rt_staging, 0);
		CHECK(ctx->Map(buf_staging, 0, D3D11_MAP_READ, 0, &map));
		memcpy(cs, map.pData, sizeof(cs));
		ctx->Unmap(buf_staging, 0);

		printf("frame %d\n", frame);
		printf("  ps columns:");
		for (int i = 0; i < 8; i++)
			printf(" %.3f", px[i][0]);
		printf("\n  cs elements:");
		for (int i = 0; i < 8; i++)
			printf(" %.3f", cs[i][0]);
		printf("\n");
		describe(4, 0, game); describe(4, 1, game); describe(4, 2, game); describe(4, 3, game);
		describe(5, 0, game); describe(0, 1, game); describe(1, 0, game); describe(2, 0, game);
		describe(3, 15, game);

		if (frame == frames - 1) {
			ID3D11ShaderResourceView *before_guard[3] = {};
			ctx->CSGetShaderResources(20, 3, before_guard);
			expect("range and batch bind the marker before dispatch",
				before_guard[0] == srv && before_guard[1] == srv && before_guard[2] == srv);
			for (auto *view : before_guard)
				if (view) view->Release();
			ID3D11ShaderResourceView *guarded[5] = {};
			ctx->CSGetShaderResources(11, 5, guarded);
			expect("range guard clears both assigned textures", !guarded[0] && !guarded[1]);
			expect("unless_null preserves the game's SRV", guarded[2] == filter_srvs[0]);
			expect("a gap in the batch preserves the game's SRV", guarded[3] == filter_srvs[1]);
			expect("batch guard clears the assigned texture", !guarded[4]);
			for (auto *view : guarded)
				if (view) view->Release();
			expect("bound texture width and height", cs[11][0] == 9 && cs[11][1] == 8);
			expect("custom resource width and height overrides", cs[11][2] == 4 && cs[11][3] == 7);
			expect("a buffer has no texture dimensions", cs[12][0] == -4 && cs[12][1] == -4);
			expect("missing pool element dimensions", cs[12][2] == -2 && cs[12][3] == -2);
			expect("ps-s0 linear clamp samples 0.7", close_to(px[0][0], 0.7f));
			// The game's point/wrap sampler would give texel 0 there
			expect("ps-s1 point clamp samples 1.0 at u = 1.2", close_to(px[1][0], 1.0f));
			expect("legacy sampler = linear_filter alone samples 0.7", close_to(px[2][0], 0.7f));
			expect("legacy point_filter + ps-s0 linear: the new line wins (0.7)", close_to(px[3][0], 0.7f));
			expect("ps-s2 bound in an if block samples 0.7", close_to(px[4][0], 0.7f));
			expect("border colour 0.25 at u = 1.5", close_to(px[5][0], 0.25f));
			expect("ps-s0 = null in a custom shader samples with the default sampler (0.7)", close_to(px[6][0], 0.7f));
			expect("cs-s0 linear clamp samples 0.7", close_to(cs[0][0], 0.7f));
			// Bytes 16..31 of data = 1 2 3 4 5 6 7 8 are 5 6 7 8
			printf("  region: %g %g %g %g of %g, clamped: %g %g %g %g of %g\n", cs[1][0], cs[1][1], cs[1][2], cs[1][3], cs[2][0],
				cs[3][0], cs[3][1], cs[3][2], cs[3][3], cs[4][0]);
			expect("copy Region(16, 16) gives a view of 4 elements 5..8", cs[2][0] == 4
				&& cs[1][0] == 5 && cs[1][1] == 6 && cs[1][2] == 7 && cs[1][3] == 8);
			expect("copy Region(0, 1024) gives a view of the 8 elements of the source", cs[4][0] == 8
				&& cs[3][0] == 1 && cs[3][1] == 2 && cs[3][2] == 3 && cs[3][3] == 4);
			printf("  ref start: %g elements %g..%g, ref middle: %g elements %g %g, cb: %g\n", cs[5][0], cs[5][1], cs[5][2],
				cs[6][0], cs[6][1], cs[6][2], cs[7][0]);
			expect("ref Region(0, 16) gives a view of 4 elements 1..4", cs[5][0] == 4 && cs[5][1] == 1 && cs[5][2] == 4);
			expect("ref Region(8, 8) gives a view of 2 elements 3 4", cs[6][0] == 2 && cs[6][1] == 3 && cs[6][2] == 4);
			expect("copy cs-cb1->Region(256, 256) of a 512 byte constant buffer starts with 16", cs[7][0] == 16);
			// Texel (1, 0): 68 / 255 in a, 80 / 255 in b, 1 in the 2x1 marker
			printf("  filter: %g %g %g %g | %g %g | %g %g %g\n", cs[8][0], cs[8][1], cs[8][2], cs[8][3],
				cs[9][0], cs[9][1], cs[10][0], cs[10][1], cs[10][2]);
			expect("ps-t2->HammingDistance(FilterA) is 0", cs[8][0] == 0);
			expect("ps-t2->HammingDistance(FilterB) is the distance of the two patterns", cs[8][1] == (float)distance_ab);
			expect("@FilterA is not 0 and @FilterEmpty is", cs[8][2] != 0 && cs[8][3] == 0);
			expect("FilterProxy = ref FilterB matches ps-t3", cs[9][0] == 0);
			expect("FilterProxy = null uses its own match_dhash again", cs[9][1] == (float)distance_ab);
			// Only meaningful when the filter lines ran, as the replacement of ps-t3 shows
			expect("ps-t2 is kept: FilterFar is over its confidence, FilterWrongFormat has another format",
				close_to(cs[10][1], 1.0f) && close_to(cs[10][0], 68 / 255.0f));
			expect("ps-t[FilterB] = ref ResourceMarker replaces ps-t3", close_to(cs[10][1], 1.0f));
			expect("an equally close filter can replace the texture again", cs[9][2] == 9);
			expect("the filter clears and then rebinds the same slot", cs[9][3] == -2 && cs[10][3] == 2);
			expect("RestoreInitialTextures puts the original back in ps-t3",
				close_to(cs[10][1], 1.0f) && close_to(cs[10][2], 80 / 255.0f));
			expect("ps-s0..s2 restored after the custom shaders", bound(4, 0) == game && bound(4, 1) == game && bound(4, 2) == game);
			expect("cs-s0 restored after the compute custom shader", bound(5, 0) == game);
			expect("ps-s3 = null in [Present] leaves the slot empty", bound(4, 3) == NULL);
			expect("vs-s1, hs-s0, ds-s0 bound from [Present] stay bound",
				bound(0, 1) && bound(0, 1) != game && bound(1, 0) && bound(1, 0) != game && bound(2, 0) && bound(2, 0) != game);
			ID3D11SamplerState *all = bound(3, 15);
			D3D11_SAMPLER_DESC d = {};
			if (all)
				all->GetDesc(&d);
			expect("gs-s15 has every key of ResourceAll", all && d.Filter == D3D11_FILTER_COMPARISON_ANISOTROPIC
				&& d.AddressU == D3D11_TEXTURE_ADDRESS_WRAP && d.AddressV == D3D11_TEXTURE_ADDRESS_MIRROR
				&& d.AddressW == D3D11_TEXTURE_ADDRESS_BORDER && close_to(d.MipLODBias, -0.5f) && d.MaxAnisotropy == 4
				&& d.ComparisonFunc == D3D11_COMPARISON_LESS_EQUAL && close_to(d.BorderColor[2], 0.5f)
				&& close_to(d.MinLOD, 1.0f) && close_to(d.MaxLOD, 2.0f));
			ID3D11SamplerState *aniso = bound(0, 1);
			if (aniso)
				aniso->GetDesc(&d);
			expect("vs-s1 anisotropic defaults (16x, clamp, lod 0..FLT_MAX)", aniso && d.Filter == D3D11_FILTER_ANISOTROPIC
				&& d.MaxAnisotropy == 16 && d.AddressU == D3D11_TEXTURE_ADDRESS_CLAMP && d.MinLOD == 0.0f && d.MaxLOD == FLT_MAX);
		}
	}

	printf(failures ? "%d FAILED\n" : "done\n", failures);
	return failures ? 2 : 0;
}
