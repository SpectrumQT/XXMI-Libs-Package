// Game-independent command-list scope reproduction. No game assets or hashes.
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dbghelp.h>
#include <atomic>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <filesystem>
#include <fstream>
#include <vector>
#include <string>
#include <string_view>
#include <iostream>
#include <stdexcept>
#include <cstring>
#include <memory>
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;
static void check(HRESULT hr) { if (FAILED(hr)) throw std::runtime_error("HRESULT " + std::to_string((unsigned)hr)); }
static std::vector<char> read(const fs::path &p) { std::ifstream f(p, std::ios::binary); if (!f) throw std::runtime_error("read"); return {std::istreambuf_iterator<char>(f), {}}; }
static void write(const fs::path &p, const void *v, size_t n) { std::ofstream f(p, std::ios::binary); f.write((const char *)v, n); if (!f) throw std::runtime_error("write"); }
static const char *vs_source = "float4 main(uint id:SV_VertexID):SV_Position { float2 p[3]={float2(-1,-1),float2(-1,3),float2(3,-1)}; return float4(p[id],0.5,1); }";
static const char *ps_source = "float4 main():SV_Target { return float4(1,0,0,1); }";
static void compile(const char *s, const char *model, const fs::path &out, UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3) {
    ComPtr<ID3DBlob> b, error;
    HRESULT hr = D3DCompile(s, strlen(s), "synthetic", nullptr, nullptr, "main", model, flags, 0, &b, &error);
    if (FAILED(hr) && error) std::cerr << (char *)error->GetBufferPointer();
    check(hr); write(out, b->GetBufferPointer(), b->GetBufferSize());
}
static HWND window() {
    WNDCLASSW wc = {}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"ScopeReproHidden";
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        throw std::runtime_error("RegisterClass");
    HWND w = CreateWindowW(wc.lpszClassName, L"Offline scope reproduction", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    if (!w) throw std::runtime_error("CreateWindow"); return w;
}
static ComPtr<ID3D12Resource> buffer(ID3D12Device *d, UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state,
        D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_HEAP_PROPERTIES h = {}; h.Type = type; h.CreationNodeMask = h.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC r = {}; r.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; r.Width = bytes; r.Height = 1; r.DepthOrArraySize = r.MipLevels = 1; r.SampleDesc.Count = 1; r.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR; r.Flags = flags;
    ComPtr<ID3D12Resource> p; check(d->CreateCommittedResource(&h, D3D12_HEAP_FLAG_NONE, &r, state, nullptr, IID_PPV_ARGS(&p))); return p;
}
static void upload(ID3D12Resource *r, const void *b, size_t n) { void *p; D3D12_RANGE empty = {}; check(r->Map(0, &empty, &p)); memcpy(p, b, n); r->Unmap(0, nullptr); }
static void transition(ID3D12GraphicsCommandList *l, ID3D12Resource *r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x = {}; x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; x.Transition.pResource = r; x.Transition.StateBefore = a; x.Transition.StateAfter = b; x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; l->ResourceBarrier(1, &x);
}
static void wait(ID3D12CommandQueue *q, ID3D12Fence *f, UINT64 value, HANDLE e) {
    check(q->Signal(f, value)); check(f->SetEventOnCompletion(value, e));
    if (WaitForSingleObject(e, 30000) != WAIT_OBJECT_0) throw std::runtime_error("fence timeout");
}
struct Pixels { unsigned red = 0, green = 0, black = 0, other = 0; };
static Pixels pixels(const unsigned char *data, UINT pitch) {
    Pixels p;
    for (unsigned y = 0; y < 16; y++) for (unsigned x = 0; x < 16; x++) {
        const auto *c = data + y * pitch + x * 4;
        if (c[0] == 255 && c[1] == 0 && c[2] == 0) p.red++;
        else if (c[0] == 0 && c[1] == 255 && c[2] == 0) p.green++;
        else if (!c[0] && !c[1] && !c[2]) p.black++;
        else p.other++;
    }
    return p;
}

struct ConstantDispatches {
    ComPtr<ID3D12CommandSignature> indirect;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12DescriptorHeap> heap;
    ComPtr<ID3D12Resource> constants, unreadable, offsets;

    void record(ID3D12Device *device, ID3D12GraphicsCommandList *list, const fs::path &shader, bool slices, std::wstring_view api, IDXGISwapChain *swap) {
        const bool indirect_cb = api == L"dx12-cb-indirect";
        const bool warmup = indirect_cb || api == L"dx12-dispatch" || api == L"dx12-dispatch-indirect" || api == L"dx12-cb-warm";
        D3D12_DESCRIPTOR_RANGE range = {};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 1;
        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &range};
        D3D12_ROOT_SIGNATURE_DESC desc = {2, params};
        ComPtr<ID3DBlob> signature;
        check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &signature, nullptr));
        check(device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&root)));

        const auto cs = read(shader);
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso = {};
        pso.pRootSignature = root.Get();
        pso.CS = {cs.data(), cs.size()};
        check(device->CreateComputePipelineState(&pso, IID_PPV_ARGS(&pipeline)));
        if (warmup)
            check(swap->Present(0, 0));

        constexpr size_t stride = 1280 / sizeof(UINT);
        constexpr size_t base = 256 / sizeof(UINT);
        UINT words[base + 4 * stride] = {};
        words[0] = words[1] = words[2] = 1;
        words[3] = words[4] = words[5] = words[6] = 1;
        for (UINT i = 0; i < 4; i++) {
            UINT *cb = words + base + i * stride;
            cb[0] = 10;
            cb[1] = 11;
            cb[2] = 12;
            cb[3] = i == 2 ? 56 : 21;
            cb[4] = 0x40200000; // 2.5f
            cb[65 * 4 + 1] = 701 + i;
        }
        constants = buffer(device, sizeof(words), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (indirect_cb || api == L"dx12-indirect" || api == L"dx12-dispatch-indirect") {
            D3D12_INDIRECT_ARGUMENT_DESC args[] = {{D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW},
                                                   {D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH}};
            D3D12_COMMAND_SIGNATURE_DESC command = {sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &args[1]};
            if (indirect_cb) {
                const auto cb = constants->GetGPUVirtualAddress() + base * sizeof(UINT);
                memcpy(words, &cb, sizeof(cb));
                command = {sizeof(cb) + sizeof(D3D12_DISPATCH_ARGUMENTS), 2, args};
            }
            check(device->CreateCommandSignature(&command, indirect_cb ? root.Get() : nullptr, IID_PPV_ARGS(&indirect)));
        }
        upload(constants.Get(), words, sizeof(words));
        unreadable = buffer(device, stride * sizeof(UINT), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        offsets = buffer(device, slices ? 192 : 64, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

        D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {};
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heap_desc.NumDescriptors = slices ? 3 : 1;
        heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        check(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
        uav.Format = DXGI_FORMAT_R32_UINT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = 16;
        auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
        const UINT step = device->GetDescriptorHandleIncrementSize(heap_desc.Type);
        for (UINT i = 0; i < heap_desc.NumDescriptors; ++i) {
            uav.Buffer.FirstElement = 16 * i;
            device->CreateUnorderedAccessView(offsets.Get(), nullptr, &uav, cpu);
            cpu.ptr += step;
        }
        ID3D12DescriptorHeap *heaps[] = {heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetPipelineState(pipeline.Get());
        list->SetComputeRootSignature(root.Get());
        if (indirect_cb) {
            list->SetComputeRootDescriptorTable(1, heap->GetGPUDescriptorHandleForHeapStart());
            list->SetComputeRootConstantBufferView(0, constants->GetGPUVirtualAddress() + (base + stride) * sizeof(UINT));
            list->ExecuteIndirect(indirect.Get(), 1, constants.Get(), 0, nullptr, 0);
            list->Dispatch(1, 1, 1);
            return;
        }
        constexpr UINT targets[] = {1, 2, 1, 0};
        for (UINT i = 0; i < (slices ? 4u : 5u); i++) {
            auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
            if (slices) gpu.ptr += targets[i] * step;
            list->SetComputeRootDescriptorTable(1, gpu);
            const auto address = i == 4 ? unreadable->GetGPUVirtualAddress()
                : constants->GetGPUVirtualAddress() + (base + i * stride) * sizeof(UINT);
            list->SetComputeRootConstantBufferView(0, address);
            if (indirect && warmup && i == 2) {
                D3D12_RESOURCE_BARRIER barrier = {};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barrier.UAV.pResource = offsets.Get();
                list->ResourceBarrier(1, &barrier);
                list->ExecuteIndirect(indirect.Get(), 2, constants.Get(), 16, constants.Get(), 12);
            } else if (indirect && !warmup && i == 3)
                list->ExecuteIndirect(indirect.Get(), 1, constants.Get(), 0, nullptr, 0);
            else
                list->Dispatch(i + 1, 24, 1);
        }
        if (slices) {
            transition(list, offsets.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
            const auto start = offsets->GetGPUVirtualAddress();
            // The dispatch replacement test broadcasts the first result to all three vertices.
            const UINT vertexStride = warmup ? 0 : 32;
            D3D12_VERTEX_BUFFER_VIEW streams[] = {{start + 64, 64, vertexStride}, {start + 128, 64, vertexStride}};
            list->IASetVertexBuffers(0, 2, streams);
        }
    }
};

static Pixels dx12(HWND w, const fs::path &dir, bool constants, bool slices, std::wstring_view api) {
    const bool early = api == L"dx12-early";
    ComPtr<IDXGIFactory4> f; check(CreateDXGIFactory2(0, IID_PPV_ARGS(&f)));
    ComPtr<IDXGIAdapter> a; check(f->EnumWarpAdapter(IID_PPV_ARGS(&a)));
    ComPtr<ID3D12Device> d; check(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d)));
    D3D12_COMMAND_QUEUE_DESC qd = {}; ComPtr<ID3D12CommandQueue> q; check(d->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)));
    ComPtr<ID3D12Fence> fence; check(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    auto close_event = [](HANDLE handle) { CloseHandle(handle); };
    std::unique_ptr<void, decltype(close_event)> event(CreateEventW(nullptr, FALSE, FALSE, nullptr), close_event);
    if (!event) throw std::runtime_error("event"); UINT64 tick = 0;
    DXGI_SWAP_CHAIN_DESC1 sd = {}; sd.Width = sd.Height = 32; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGISwapChain1> swap; check(f->CreateSwapChainForHwnd(q.Get(), w, &sd, nullptr, nullptr, &swap));
    if (!early) {
        check(swap->Present(0, 0)); wait(q.Get(), fence.Get(), ++tick, event.get());
    }
    D3D12_ROOT_SIGNATURE_DESC rd = {}; rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ComPtr<ID3DBlob> sig, error; check(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &error));
    ComPtr<ID3D12RootSignature> root; check(d->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&root)));
    auto vs = read(dir / (slices ? "slices.bin" : "vs.bin")), ps = read(dir / "ps.bin");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {}; pd.pRootSignature = root.Get(); pd.VS = {vs.data(), vs.size()}; pd.PS = {ps.data(), ps.size()};
    D3D12_INPUT_ELEMENT_DESC streams[] = {{"DATA", 0, DXGI_FORMAT_R32_UINT, 0}, {"DATA", 1, DXGI_FORMAT_R32_UINT, 1}};
    if (slices) pd.InputLayout = {streams, 2};
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; pd.RasterizerState.DepthClipEnable = TRUE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL; pd.SampleMask = UINT_MAX; pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE; pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; pd.SampleDesc.Count = 1;
    const bool tessellation = api == L"dx12-patch";
    std::vector<char> hs, ds, gs;
    if (tessellation) {
        hs = read(dir / "hs.bin");
        ds = read(dir / "ds.bin");
        gs = read(dir / "gs.bin");
        pd.HS = { hs.data(), hs.size() };
        pd.DS = { ds.data(), ds.size() };
        pd.GS = { gs.data(), gs.size() };
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    }
    ComPtr<ID3D12PipelineState> pso; check(d->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso)));
    const int warmup = early ? 2 : (api == L"dx12-warm" || tessellation) ? 1 : 0;
    for (int frame = 0; frame < warmup; ++frame) {
        check(swap->Present(0, 0));
        wait(q.Get(), fence.Get(), ++tick, event.get());
    }
    D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_DEFAULT; hp.CreationNodeMask = hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC tr = {}; tr.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; tr.Width = tr.Height = 16; tr.DepthOrArraySize = tr.MipLevels = 1; tr.Format = DXGI_FORMAT_R8G8B8A8_UNORM; tr.SampleDesc.Count = 1; tr.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> target; check(d->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &tr, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)));
    D3D12_DESCRIPTOR_HEAP_DESC hd = {}; hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> heap; check(d->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))); auto rtv = heap->GetCPUDescriptorHandleForHeapStart(); d->CreateRenderTargetView(target.Get(), nullptr, rtv);
    unsigned original[] = {0, 0, 0, 0, 1, 2};
    auto up = buffer(d.Get(), sizeof(original), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ); upload(up.Get(), original, sizeof(original));
    auto ib = buffer(d.Get(), sizeof(original), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12CommandAllocator> alloc; check(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)));
    ComPtr<ID3D12GraphicsCommandList> l; check(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), pso.Get(), IID_PPV_ARGS(&l)));
    ConstantDispatches dispatches;
    if (constants) {
        dispatches.record(d.Get(), l.Get(), dir / "cb_cs.bin", slices, api, swap.Get());
        l->SetPipelineState(pso.Get());
    }
    l->CopyBufferRegion(ib.Get(), 0, up.Get(), 0, sizeof(original)); transition(l.Get(), ib.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);
    l->SetGraphicsRootSignature(root.Get()); D3D12_VIEWPORT vp = {0, 0, 16, 16, 0, 1}; D3D12_RECT sc = {0, 0, 16, 16}; l->RSSetViewports(1, &vp); l->RSSetScissorRects(1, &sc); l->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    float clear[] = {0, 0, 0, 1}; l->ClearRenderTargetView(rtv, clear, 0, nullptr); l->IASetPrimitiveTopology(tessellation ? D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST); D3D12_INDEX_BUFFER_VIEW iv = {ib->GetGPUVirtualAddress(), sizeof(original), DXGI_FORMAT_R32_UINT}; l->IASetIndexBuffer(&iv);
    if (slices) {
        D3D12_RECT left = {0, 0, 8, 16};
        l->RSSetScissorRects(1, &left);
        l->DrawIndexedInstanced(3, 1, 3, 0, 0);
        auto *offsets = dispatches.offsets.Get();
        if (api == L"dx12-indirect") {
            transition(l.Get(), offsets, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            l->SetPipelineState(dispatches.pipeline.Get());
            auto gpu = dispatches.heap->GetGPUDescriptorHandleForHeapStart();
            gpu.ptr += 2 * d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            l->SetComputeRootDescriptorTable(1, gpu);
            l->ExecuteIndirect(dispatches.indirect.Get(), 1, dispatches.constants.Get(), 0, nullptr, 0);
            l->SetPipelineState(pso.Get());
            transition(l.Get(), offsets, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        } else {
            transition(l.Get(), offsets, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER, D3D12_RESOURCE_STATE_COPY_DEST);
            l->CopyBufferRegion(offsets, 160, dispatches.constants.Get(), 0, 4);
            transition(l.Get(), offsets, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        }
        D3D12_RECT right = {8, 0, 16, 16};
        l->RSSetScissorRects(1, &right);
    }
    l->DrawIndexedInstanced(3, 1, 3, 0, 0);
    transition(l.Get(), target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT foot = {}; UINT64 bytes = 0; d->GetCopyableFootprints(&tr, 0, 1, 0, &foot, nullptr, nullptr, &bytes);
    auto rb = buffer(d.Get(), bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION src = {}, dst = {}; src.pResource = target.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.pResource = rb.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = foot; l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    check(l->Close()); ID3D12CommandList *lists[] = {l.Get()}; q->ExecuteCommandLists(1, lists); wait(q.Get(), fence.Get(), ++tick, event.get()); check(d->GetDeviceRemovedReason());
    void *mapped; D3D12_RANGE range = {0, (SIZE_T)bytes}; check(rb->Map(0, &range, &mapped)); Pixels result = pixels((unsigned char *)mapped + foot.Offset, foot.Footprint.RowPitch); D3D12_RANGE empty = {}; rb->Unmap(0, &empty);
    check(swap->Present(0, 0)); wait(q.Get(), fence.Get(), ++tick, event.get()); return result;
}
static Pixels dx11(HWND w, const fs::path &dir, DXGI_FORMAT secondary_format, std::wstring_view api) {
    const bool early = api == L"dx11-early";
    const bool music = api == L"dx11-music";
    const bool reload = api == L"dx11-reload";
    const bool collision = api.starts_with(L"dx11-collision");
    const bool mrt = secondary_format != DXGI_FORMAT_UNKNOWN;
    DXGI_SWAP_CHAIN_DESC sd = {}; sd.BufferDesc.Width = sd.BufferDesc.Height = 32; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.OutputWindow = w; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    ComPtr<IDXGISwapChain> swap; ComPtr<ID3D11Device> d; ComPtr<ID3D11DeviceContext> c;
    check(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &swap, &d, nullptr, &c));
    if (!early) check(swap->Present(0, 0));
    if (api == L"dx11-sync") {
        std::cout << "sync" << std::endl;
        std::cin.get();
    }
    auto vb = read(dir / (music ? "material-vs.bin" : "vs.bin")), pb = read(dir / "ps.bin"); ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps; check(d->CreateVertexShader(vb.data(), vb.size(), nullptr, &vs)); check(d->CreatePixelShader(pb.data(), pb.size(), nullptr, &ps));
    D3D11_TEXTURE2D_DESC td = {}; td.Width = td.Height = 16; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> target; check(d->CreateTexture2D(&td, nullptr, &target)); ComPtr<ID3D11RenderTargetView> rtv; check(d->CreateRenderTargetView(target.Get(), nullptr, &rtv));
    ComPtr<ID3D11Texture2D> second;
    ComPtr<ID3D11RenderTargetView> auxiliary;
    if (mrt) {
        td.Format = secondary_format;
        check(d->CreateTexture2D(&td, nullptr, &second));
        check(d->CreateRenderTargetView(second.Get(), nullptr, &auxiliary));
    }
    td.BindFlags = 0; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; ComPtr<ID3D11Texture2D> rb; check(d->CreateTexture2D(&td, nullptr, &rb));
    unsigned original[] = {0, 0, 0, 0, 1, 2}; D3D11_BUFFER_DESC bd = {}; bd.ByteWidth = sizeof(original); bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_INDEX_BUFFER; D3D11_SUBRESOURCE_DATA initial = {original, 0, 0}; ComPtr<ID3D11Buffer> ib; check(d->CreateBuffer(&bd, &initial, &ib));
    D3D11_RASTERIZER_DESC rs = {}; rs.FillMode = D3D11_FILL_SOLID; rs.CullMode = D3D11_CULL_NONE; rs.DepthClipEnable = TRUE; ComPtr<ID3D11RasterizerState> raster; check(d->CreateRasterizerState(&rs, &raster)); c->RSSetState(raster.Get());
    D3D11_VIEWPORT vp = {0, 0, 16, 16, 0, 1}; c->RSSetViewports(1, &vp);
    ID3D11RenderTargetView *rtvs[] = {rtv.Get(), auxiliary.Get()};
    c->OMSetRenderTargets(mrt ? 2 : 1, rtvs, nullptr);
    float clear[] = {0, 0, 0, 1}; c->ClearRenderTargetView(rtv.Get(), clear);
    if (mrt) c->ClearRenderTargetView(auxiliary.Get(), clear);
    c->VSSetShader(vs.Get(), nullptr, 0); c->PSSetShader(ps.Get(), nullptr, 0); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); c->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R32_UINT, 0);
    if (api == L"dx11-patch") {
        auto hs = read(dir / "hs.bin"), ds = read(dir / "ds.bin"), gs = read(dir / "gs.bin");
        ComPtr<ID3D11HullShader> hull;
        ComPtr<ID3D11DomainShader> domain;
        ComPtr<ID3D11GeometryShader> geometry;
        check(d->CreateHullShader(hs.data(), hs.size(), nullptr, &hull));
        check(d->CreateDomainShader(ds.data(), ds.size(), nullptr, &domain));
        check(d->CreateGeometryShader(gs.data(), gs.size(), nullptr, &geometry));
        c->HSSetShader(hull.Get(), nullptr, 0);
        c->DSSetShader(domain.Get(), nullptr, 0);
        c->GSSetShader(geometry.Get(), nullptr, 0);
        c->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
    }
    if (early || api == L"dx11-patch") check(swap->Present(0, 0));
    ComPtr<ID3D11ShaderResourceView> original_view;
    if (music) {
        D3D11_TEXTURE2D_DESC image = {};
        image.Width = image.Height = 16;
        image.MipLevels = image.ArraySize = image.SampleDesc.Count = 1;
        image.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        image.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        std::vector<unsigned> texels(256);
        for (auto color : {0xff0000ffu, 0xff00ff00u}) {
            std::fill(texels.begin(), texels.end(), color);
            D3D11_SUBRESOURCE_DATA data = {texels.data(), 64};
            ComPtr<ID3D11Texture2D> texture;
            ComPtr<ID3D11ShaderResourceView> view;
            check(d->CreateTexture2D(&image, &data, &texture));
            check(d->CreateShaderResourceView(texture.Get(), nullptr, &view));
            if (!original_view) {
                original_view = view;
                c->PSSetShaderResources(0, 1, view.GetAddressOf());
                c->PSSetShaderResources(1, 1, view.GetAddressOf());
            } else
                c->PSSetShaderResources(3, 1, view.GetAddressOf());
        }
        const float values[] = {0, 0, 2, 2, 0, 0, 1, 1};
        D3D11_BUFFER_DESC desc = {sizeof(values), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
        D3D11_SUBRESOURCE_DATA data = {values};
        ComPtr<ID3D11Buffer> buffer;
        check(d->CreateBuffer(&desc, &data, &buffer));
        c->PSSetConstantBuffers(0, 1, buffer.GetAddressOf());
        D3D11_SAMPLER_DESC sampling = {};
        sampling.AddressU = sampling.AddressV = sampling.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampling.ComparisonFunc = D3D11_COMPARISON_NEVER;
        ComPtr<ID3D11SamplerState> sampler;
        check(d->CreateSamplerState(&sampling, &sampler));
        c->PSSetSamplers(2, 1, sampler.GetAddressOf());
    }
    ComPtr<ID3D11PixelShader> second_shader;
    if (reload || collision) {
        c->DrawIndexedInstanced(3, 1, 3, 0, 0);
        c->CopyResource(rb.Get(), target.Get());
        D3D11_MAPPED_SUBRESOURCE initial_image{};
        check(c->Map(rb.Get(), 0, D3D11_MAP_READ, 0, &initial_image));
        auto before = pixels(static_cast<unsigned char *>(initial_image.pData), initial_image.RowPitch);
        c->Unmap(rb.Get(), 0);
        if (collision) {
            if (before.red) throw std::runtime_error("initial fingerprint action not applied");
            auto stripped = read(dir / "stripped.dxbc");
            check(d->CreatePixelShader(stripped.data(), stripped.size(), nullptr, &second_shader));
            c->ClearRenderTargetView(rtv.Get(), clear);
        } else if (before.other != 256) throw std::runtime_error("initial fix not applied");
    }
    if (reload) {
        const auto file = fs::path("Mods") / "replace.dxbc";
        if (fs::exists("Mods/next.dxbc"))
            fs::copy_file("Mods/next.dxbc", file, fs::copy_options::overwrite_existing);
        else
            fs::remove(file);
    }
    if (reload || api == L"dx11-collision-reload") {
        for (int frame = 0; frame < 5; ++frame)
            check(swap->Present(0, 0));
        c->ClearRenderTargetView(rtv.Get(), clear);
    }
    if (api == L"dx11-signal") {
        const float values[] = {0, 0, 0, 0, 1, 1, 1, 1};
        D3D11_BUFFER_DESC desc = {sizeof(values), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
        D3D11_SUBRESOURCE_DATA data = {values};
        ComPtr<ID3D11Buffer> buffer;
        check(d->CreateBuffer(&desc, &data, &buffer));
        c->PSSetConstantBuffers(0, 1, buffer.GetAddressOf());
        c->DrawIndexedInstanced(3, 1, 3, 0, 0);
        c->CopyResource(rb.Get(), target.Get());
        D3D11_MAPPED_SUBRESOURCE completed;
        check(c->Map(rb.Get(), 0, D3D11_MAP_READ, 0, &completed));
        c->Unmap(rb.Get(), 0);
        check(swap->Present(0, 0));
        ID3D11Buffer *empty = nullptr;
        c->PSSetConstantBuffers(0, 1, &empty);
        c->ClearRenderTargetView(rtv.Get(), clear);
    }
    c->DrawIndexedInstanced(3, 1, 3, 0, 0);
    if (music) {
        ComPtr<ID3D11ShaderResourceView> restored;
        c->PSGetShaderResources(1, 1, &restored);
        if (restored.Get() != original_view.Get())
            throw std::runtime_error("filtered texture was not restored");
    }
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    Pixels result;
    for (UINT index = 0; index < (mrt ? 2u : 1u); ++index) {
        c->CopyResource(rb.Get(), index ? second.Get() : target.Get());
        check(c->Map(rb.Get(), 0, D3D11_MAP_READ, 0, &mapped));
        if (!index) result = pixels(static_cast<unsigned char *>(mapped.pData), mapped.RowPitch);
        if (mrt) {
            std::ofstream file(index ? "secondary.rgba" : "primary.rgba", std::ios::binary);
            for (UINT row = 0; row < td.Height; ++row)
                file.write(static_cast<const char *>(mapped.pData) + row * mapped.RowPitch, td.Width * 4);
            if (!file) throw std::runtime_error("failed to write color attachment");
        }
        c->Unmap(rb.Get(), 0);
    }
    check(swap->Present(0, 0)); check(d->GetDeviceRemovedReason()); return result;
}
#include "shim.inc"

int wmain(int argc, wchar_t **argv) { try {
    if (argc == 3 && !wcscmp(argv[1], L"compile")) {
        fs::path out = argv[2];
        compile(vs_source, "vs_5_0", out / "vs.bin");
        compile("cbuffer GameBatch : register(b0) { uint4 batch[66]; } RWBuffer<uint> offsets : register(u0);"
                "[numthreads(1,1,1)] void main(uint3 id : SV_DispatchThreadID) {"
                "if (id.x == 0 && id.y == 0) offsets[0] = batch[0].x + batch[1].x + batch[65].y; }",
                "cs_5_0", out / "cb_cs.bin");
        compile("float4 main(uint id:SV_VertexID, uint a:DATA0, uint b:DATA1):SV_Position {"
                "float2 p[3]={float2(-1,-1),float2(-1,3),float2(3,-1)};"
                "return float4(a==1404 && b==702 ? p[id] : float2(-1,-1),0.5,1); }",
                "vs_5_0", out / "slices.bin");
        compile(ps_source, "ps_5_0", out / "ps.bin");
        compile("struct V { float2 uv:TEXCOORD0; float4 pos:SV_Position; }; V main(uint id:SV_VertexID) { float2 p[3]={float2(-1,-1),float2(-1,3),float2(3,-1)}; V v; v.uv=p[id]; v.pos=float4(v.uv,0.5,1); return v; }",
                "vs_5_0", out / "material-vs.bin");
        for (bool bounded : {false, true}) {
            std::string source = "Texture2D t:register(t3); SamplerState s:register(s0); float4 main(sample float2 uv:TEXCOORD0):SV_Target0 {"
                                 "float4 c=t.Sample(s,uv); float a=";
            source += bounded ? "min(c.r,1.0); float m=min(a,c.g);" : "min(c.g,1.0); float m=min(a,c.r);";
            source += "float q=(m-0.333 >= 0.000667) ? 1.0 : 0.0; return float4(q,1-q,0,1); }";
            compile(source.c_str(), "ps_5_0", out / (bounded ? "prior-bounded.bin" : "prior-free.bin"));
        }
        compile("Texture2D t:register(t3); SamplerState s:register(s0); float4 main(sample float2 uv:TEXCOORD0, out float4 second:SV_Target1):SV_Target0 { second=float4(1,0,0,1); return t.SampleLevel(s,frac(uv),0)*float4(0.75,0.5,0.25,1); }",
                "ps_5_0", out / "material-color.bin");
        compile("Texture2D t:register(t3); SamplerState s:register(s0); float4 main(sample float2 uv:TEXCOORD0):SV_Target0 {"
                "float4 a=t.SampleLevel(s,uv,0,int2(1,0)); float4 b=t.SampleLevel(s,uv+a.xy,0); return float4(b.g,a.g,0,1); }",
                "ps_5_0", out / "material-offset.bin");
        compile("Texture2D t:register(t3); SamplerState s:register(s0); float4 main(sample float2 uv:TEXCOORD0):SV_Target0 {"
                "return t.SampleLevel(s,uv,0); }", "ps_5_0", out / "material-output.bin");
        compile("Texture2D t:register(t3); SamplerState s:register(s0); float4 main(sample float2 uv:TEXCOORD0):SV_Target0 { float4 a=t.SampleBias(s,uv,-1), b=t.SampleBias(s,uv,1); if(a.r+b.b>1.25) discard; return (a+b+t.SampleLevel(s,uv+a.xy,0))/3; }",
                "ps_5_0", out / "material-bias.bin");
        compile(R"(
Texture2D sharedMap : register(t3);
SamplerState sam : register(s0);
float4 main(float2 uv : TEXCOORD0, out float4 aux : SV_Target3) : SV_Target0 {
    aux = uv.xyxy;
    float4 base = sharedMap.SampleLevel(sam, uv, 0);
    float4 result = 0;
    [branch] if (uv.x > -4) {
        float4 a = sharedMap.SampleLevel(sam, uv + 1, 0);
        float4 b = sharedMap.SampleLevel(sam, uv + 2, 0);
        result = float4(0, a.r * b.r * base.g, 0, 1);
    }
    return result;
})", "ps_5_0", out / "material-branch.bin", D3DCOMPILE_SKIP_OPTIMIZATION);
        compile(R"(
Texture2D sharedMap : register(t3);
SamplerState sam : register(s0);
float4 main(float2 uv : TEXCOORD0, out float4 aux : SV_Target3) : SV_Target0 {
    aux = sharedMap.SampleLevel(sam, uv, 0);
    float4 result = 0;
    [branch] if (uv.x > -4) {
        float4 a = sharedMap.SampleLevel(sam, uv + 1, 0);
        float4 b = sharedMap.SampleLevel(sam, uv + 2, 0);
        result = float4(0, a.r * b.r, 0, 1);
    }
    return result;
})", "ps_5_0", out / "material-branch-direct.bin");
        compile("cbuffer A:register(b0){float4 a[27];}; cbuffer B:register(b1){float4 b[13];}; "
                "Texture2D t:register(t0); SamplerState s:register(s0); float4 main(float2 uv:TEXCOORD0):SV_Target0 {"
                "float4 mask=t.SampleBias(s,uv,1); if(mask.a+a[26].x+b[12].x<0.5) discard; return mask; }",
                "ps_5_0", out / "material-shadow.bin");
        compile(R"(
cbuffer A:register(b0){float4 a[45];};
cbuffer B:register(b1){float4 b[141];};
cbuffer C:register(b2){float4 c[4094];};
cbuffer D:register(b3){float4 d[2054];};
cbuffer E:register(b4){float4 e[4];};
cbuffer F:register(b5){float4 f[66];};
cbuffer G:register(b6){float4 g[23];};
Texture2D first:register(t14), second:register(t15), diffuse:register(t11), detail:register(t17);
SamplerState s:register(s0);
float4 main(float2 uv:TEXCOORD0, out float4 other:SV_Target1):SV_Target0 {
    other=a[44]+b[140]+c[4093]+d[2053]+e[3]+f[65]+g[22];
    float4 mask=first.SampleBias(s,uv,1);
    if(mask.g>0.5) discard;
    float4 edge=second.SampleBias(s,uv+mask.xy,-1);
    if(edge.r>0.5) discard;
    float4 color=diffuse.SampleLevel(s,uv+edge.xy,0);
    other+=detail.SampleLevel(s,uv+color.xy,0);
    return color;
})", "ps_5_0", out / "material-clipped.bin");
        compile(R"(
cbuffer A:register(b0){float4 a[286];};
cbuffer B:register(b1){float4 b[4];};
cbuffer C:register(b2){float4 c[43];};
cbuffer D:register(b3){float4 d[43];};
cbuffer E:register(b4){float4 e[5];};
cbuffer F:register(b5){float4 f[136];};
Texture2D base:register(t0), mask:register(t1), iris:register(t2), detail:register(t3);
SamplerState s:register(s0);
float4 main(float2 uv:TEXCOORD0, out float4 o1:SV_Target1, out float4 o2:SV_Target2,
            out float4 o3:SV_Target3, out float4 o4:SV_Target4, out float4 o5:SV_Target5,
            out float4 o6:SV_Target6):SV_Target0 {
    o1=a[285]+b[3]+c[42]+d[42]+e[4]+f[135];
    o2=base.SampleBias(s,uv,1);
    o3=mask.SampleBias(s,uv+o2.xy,-1);
    o4=mask.SampleBias(s,uv+o3.xy,1);
    float4 color=iris.SampleBias(s,uv+o4.xy,1);
    o5=iris.SampleBias(s,uv+color.xy,-1);
    o6=detail.Sample(s,uv+o5.xy);
    return color;
})", "ps_5_0", out / "material-eye.bin");
        compile(R"(
cbuffer A:register(b0){float4 a[204];};
cbuffer B:register(b1){float4 b[29];};
cbuffer C:register(b2){float4 c[41];};
cbuffer D:register(b3){float4 d[132];};
struct Entity { float4 data[8]; };
StructuredBuffer<Entity> entities:register(t1);
Texture2D shadow:register(t0), lookup:register(t2), base:register(t3), normal:register(t4),
          light:register(t5), material:register(t6);
SamplerState s:register(s0);
float4 main(float2 uv:TEXCOORD0, out float4 o1:SV_Target1, out float4 o2:SV_Target2,
            out float4 o3:SV_Target3):SV_Target0 {
    float4 color=base.SampleBias(s,uv,1);
    float4 n=normal.SampleBias(s,uv+color.xy,1);
    float4 l=light.SampleBias(s,uv+n.xy,1);
    o2=material.SampleBias(s,uv+l.xy,1);
    o3=lookup.SampleBias(s,uv+o2.xy,1);
    o1=shadow.Sample(s,uv+o3.xy)+entities[0].data[0]+a[203]+b[28]+c[40]+d[131];
    return float4(color.rgb,1);
})", "ps_5_0", out / "material-toon.bin");
        compile("Texture2D t:register(t3); float4 main(sample float2 uv:TEXCOORD0, out uint4 second:SV_Target1):SV_Target0 { second = uint4(11,22,33,44); return float4(t.Load(int3(int2(abs(uv)),0)).rgb,1); }",
                "ps_5_0", out / "material-integer.bin");
        compile("Texture2D t:register(t3); float4 main(sample float2 uv:TEXCOORD0, out float4 second:SV_Target1):SV_Target0 { second = float4(1,0,0,1); return t.Load(int3(int2(abs(uv)),0)).a > 0 ? float4(0,1,0,1) : float4(1,0,0,1); }",
                "ps_5_0", out / "material.bin");
        return 0;
    }
    if (argc != 4) throw std::runtime_error("usage: scope_repro <dx11|dx12> <DLL|none> <shader-directory>");
    if (!wcscmp(argv[1], L"compile-shim")) {
        auto source = read(argv[2]);
        source.push_back(0);
        compile(source.data(), "cs_5_0", argv[3]);
        return 0;
    }
    if (!wcsncmp(argv[1], L"shim-", 5)) {
        shim_probe(argv[1] + 5, argv[2], argv[3]);
        return 0;
    }
    const std::wstring_view api = argv[1];
    const bool indirect = api == L"dx12-indirect" || api == L"dx12-dispatch-indirect";
    const bool slices = indirect || api == L"dx12-slices" || api == L"dx12-dispatch";
    const bool constants = slices || api == L"dx12-cb" || api == L"dx12-cb-warm" || api == L"dx12-cb-indirect";
    const bool d3d12 = constants || api == L"dx12-patch" || api == L"dx12" || api == L"dx12-warm" || api == L"dx12-early";
    DXGI_FORMAT secondary = DXGI_FORMAT_UNKNOWN;
    if (api == L"dx11-signal" || api == L"dx11-mrt") secondary = DXGI_FORMAT_R8G8B8A8_UNORM;
    else if (api == L"dx11-mrt-uint") secondary = DXGI_FORMAT_R8G8B8A8_UINT;
    else if (!d3d12 && api != L"dx11-patch" && api != L"dx11" && api != L"dx11-early" && api != L"dx11-reload" && api != L"dx11-music" &&
             api != L"dx11-sync" && api != L"dx11-cache" && api != L"dx11-collision" && api != L"dx11-collision-reload")
        throw std::runtime_error("API must be dx11 or dx12");
    if (wcscmp(argv[2], L"none") && !LoadLibraryExW(argv[2], nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) throw std::runtime_error("DLL load");
    HWND w = window();
    Pixels p = d3d12 ? dx12(w, argv[3], constants, slices, api) : dx11(w, argv[3], secondary, api);
    if (api == L"dx11-cache") {
        std::cout << "sync" << std::endl;
        std::cin.get();
    }
    DestroyWindow(w);
    std::cout << "{\"red\":" << p.red << ",\"green\":" << p.green << ",\"black\":" << p.black << ",\"other\":" << p.other << "}\n"; return 0;
} catch (const std::exception &e) { std::cerr << e.what() << "\n"; return 1; } }
