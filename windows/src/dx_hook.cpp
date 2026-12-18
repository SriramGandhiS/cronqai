#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstring>

#include "dx_frame.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;

namespace {

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using ResizeFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

PresentFn g_origPresent = nullptr;
ResizeFn g_origResize = nullptr;
void** g_vtable = nullptr;

HANDLE g_activeEvent = nullptr;
HANDLE g_map = nullptr;
const dx_frame::SharedDxFrame* g_frame = nullptr;
std::atomic<bool> g_unloading{false};

// D3D11 render state cached for the active device/swapchain
ComPtr<ID3D11Device> g_dev;
ComPtr<ID3D11DeviceContext> g_ctx;
ComPtr<IDXGISwapChain> g_sc;
ComPtr<ID3D11RenderTargetView> g_rtv;
ComPtr<ID3D11VertexShader> g_vs;
ComPtr<ID3D11PixelShader> g_ps;
ComPtr<ID3D11InputLayout> g_il;
ComPtr<ID3D11Buffer> g_vb;
ComPtr<ID3D11SamplerState> g_samp;
ComPtr<ID3D11BlendState> g_blend;
ComPtr<ID3D11RasterizerState> g_rast;
ComPtr<ID3D11DepthStencilState> g_dss;
ComPtr<ID3D11Texture2D> g_tex;
ComPtr<ID3D11ShaderResourceView> g_srv;
uint32_t g_texW = 0;
uint32_t g_texH = 0;
LONG g_lastSeq = -1;

struct Vertex {
    float x, y, u, v;
};

constexpr char kShaderSrc[] = R"(
struct VSIn { float2 pos : POSITION; float2 uv : TEXCOORD0; };
struct PSIn { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
Texture2D tex0 : register(t0);
SamplerState samp0 : register(s0);
PSIn VSMain(VSIn i) {
    PSIn o;
    o.pos = float4(i.pos, 0.0f, 1.0f);
    o.uv = i.uv;
    return o;
}
float4 PSMain(PSIn i) : SV_TARGET {
    float4 c = tex0.Sample(samp0, i.uv);
    if (c.a < 0.01f && (c.r + c.g + c.b) > 0.01f) c.a = 1.0f;
    return c;
}
)";

void ReleaseRenderCache() {
    g_srv.Reset();
    g_tex.Reset();
    g_rtv.Reset();
    g_dss.Reset();
    g_rast.Reset();
    g_blend.Reset();
    g_samp.Reset();
    g_vb.Reset();
    g_il.Reset();
    g_ps.Reset();
    g_vs.Reset();
    g_ctx.Reset();
    g_dev.Reset();
    g_sc.Reset();
    g_texW = g_texH = 0;
    g_lastSeq = -1;
}

bool EnsureShaders(ID3D11Device* dev) {
    if (g_vs && g_ps && g_il && g_vb && g_samp && g_blend && g_rast && g_dss) return true;

    static HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
    using CompileFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR,
                                       LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    auto compile = compiler ? reinterpret_cast<CompileFn>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
    if (!compile) return false;

    ComPtr<ID3DBlob> vsBlob, psBlob;
    if (FAILED(compile(kShaderSrc, sizeof(kShaderSrc) - 1, nullptr, nullptr, nullptr, "VSMain", "vs_4_0", 0, 0,
                       vsBlob.GetAddressOf(), nullptr)))
        return false;
    if (FAILED(compile(kShaderSrc, sizeof(kShaderSrc) - 1, nullptr, nullptr, nullptr, "PSMain", "ps_4_0", 0, 0,
                       psBlob.GetAddressOf(), nullptr)))
        return false;

    if (FAILED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr,
                                       g_vs.ReleaseAndGetAddressOf())))
        return false;
    if (FAILED(dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr,
                                      g_ps.ReleaseAndGetAddressOf())))
        return false;

    D3D11_INPUT_ELEMENT_DESC ied[2] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    if (FAILED(dev->CreateInputLayout(ied, 2, vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(),
                                      g_il.ReleaseAndGetAddressOf())))
        return false;

    D3D11_BUFFER_DESC vbd{};
    vbd.ByteWidth = sizeof(Vertex) * 4;
    vbd.Usage = D3D11_USAGE_DYNAMIC;
    vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->CreateBuffer(&vbd, nullptr, g_vb.ReleaseAndGetAddressOf()))) return false;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    if (FAILED(dev->CreateSamplerState(&sd, g_samp.ReleaseAndGetAddressOf()))) return false;

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(dev->CreateBlendState(&bd, g_blend.ReleaseAndGetAddressOf()))) return false;

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    if (FAILED(dev->CreateRasterizerState(&rd, g_rast.ReleaseAndGetAddressOf()))) return false;

    D3D11_DEPTH_STENCIL_DESC dsd{};
    dsd.DepthEnable = FALSE;
    dsd.StencilEnable = FALSE;
    if (FAILED(dev->CreateDepthStencilState(&dsd, g_dss.ReleaseAndGetAddressOf()))) return false;

    return true;
}

bool EnsureRtv(IDXGISwapChain* sc) {
    if (g_sc.Get() != sc) {
        ReleaseRenderCache();
        g_sc = sc;
        if (FAILED(sc->GetDevice(IID_PPV_ARGS(g_dev.ReleaseAndGetAddressOf())))) return false;
        g_dev->GetImmediateContext(g_ctx.ReleaseAndGetAddressOf());
    }
    if (!g_dev || !g_ctx) return false;
    if (!g_rtv) {
        ComPtr<ID3D11Texture2D> bb;
        if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(bb.GetAddressOf())))) return false;
        if (FAILED(g_dev->CreateRenderTargetView(bb.Get(), nullptr, g_rtv.ReleaseAndGetAddressOf()))) return false;
    }
    return EnsureShaders(g_dev.Get());
}

void OpenSharedFrame() {
    if (g_frame) return;
    if (!g_map) g_map = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\CronqDxFrame");
    if (!g_map) return;
    g_frame = static_cast<const dx_frame::SharedDxFrame*>(MapViewOfFile(g_map, FILE_MAP_READ, 0, 0, 0));
    if (!g_frame) {
        CloseHandle(g_map);
        g_map = nullptr;
    }
}

void DrawOverlay(IDXGISwapChain* sc) {
    OpenSharedFrame();
    if (!g_frame || g_frame->magic != dx_frame::kMagic || g_frame->visible == 0) return;

    const uint32_t w = g_frame->width;
    const uint32_t h = g_frame->height;
    if (w == 0 || h == 0 || w > dx_frame::kMaxW || h > dx_frame::kMaxH) return;
    if (!EnsureRtv(sc)) return;

    if (!g_tex || !g_srv || g_texW != w || g_texH != h) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DYNAMIC;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(g_dev->CreateTexture2D(&td, nullptr, g_tex.ReleaseAndGetAddressOf()))) return;
        if (FAILED(g_dev->CreateShaderResourceView(g_tex.Get(), nullptr, g_srv.ReleaseAndGetAddressOf()))) return;
        g_texW = w;
        g_texH = h;
        g_lastSeq = -1;
    }

    const LONG curSeq = g_frame->seq;
    if (curSeq != g_lastSeq) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(g_ctx->Map(g_tex.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            const uint8_t* src = g_frame->bgra;
            uint8_t* dst = static_cast<uint8_t*>(mapped.pData);
            const size_t rowBytes = static_cast<size_t>(w) * 4;
            for (uint32_t row = 0; row < h; ++row) {
                std::memcpy(dst + row * mapped.RowPitch, src + row * rowBytes, rowBytes);
            }
            g_ctx->Unmap(g_tex.Get(), 0);
            g_lastSeq = curSeq;
        }
    }

    DXGI_SWAP_CHAIN_DESC desc{};
    if (FAILED(sc->GetDesc(&desc)) || desc.BufferDesc.Width == 0 || desc.BufferDesc.Height == 0) return;

    const float sw = static_cast<float>(desc.BufferDesc.Width);
    const float sh = static_cast<float>(desc.BufferDesc.Height);
    const float x0 = (static_cast<float>(g_frame->x) / sw) * 2.0f - 1.0f;
    const float y0 = 1.0f - (static_cast<float>(g_frame->y) / sh) * 2.0f;
    const float x1 = (static_cast<float>(g_frame->x + static_cast<int32_t>(w)) / sw) * 2.0f - 1.0f;
    const float y1 = 1.0f - (static_cast<float>(g_frame->y + static_cast<int32_t>(h)) / sh) * 2.0f;

    D3D11_MAPPED_SUBRESOURCE vmap{};
    if (SUCCEEDED(g_ctx->Map(g_vb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &vmap))) {
        Vertex* v = static_cast<Vertex*>(vmap.pData);
        v[0] = {x0, y0, 0.0f, 0.0f};
        v[1] = {x1, y0, 1.0f, 0.0f};
        v[2] = {x0, y1, 0.0f, 1.0f};
        v[3] = {x1, y1, 1.0f, 1.0f};
        g_ctx->Unmap(g_vb.Get(), 0);
    }

    // Save pipeline state
    ComPtr<ID3D11RenderTargetView> oldRtv;
    ComPtr<ID3D11DepthStencilView> oldDsv;
    g_ctx->OMGetRenderTargets(1, oldRtv.GetAddressOf(), oldDsv.GetAddressOf());
    UINT numVp = 1;
    D3D11_VIEWPORT oldVp{};
    g_ctx->RSGetViewports(&numVp, &oldVp);
    ComPtr<ID3D11BlendState> oldBlend;
    float oldBlendFactor[4]{};
    UINT oldSampleMask = 0xFFFFFFFF;
    g_ctx->OMGetBlendState(oldBlend.GetAddressOf(), oldBlendFactor, &oldSampleMask);
    ComPtr<ID3D11RasterizerState> oldRast;
    g_ctx->RSGetState(oldRast.GetAddressOf());
    ComPtr<ID3D11DepthStencilState> oldDss;
    UINT oldStencilRef = 0;
    g_ctx->OMGetDepthStencilState(oldDss.GetAddressOf(), &oldStencilRef);
    ComPtr<ID3D11InputLayout> oldIl;
    g_ctx->IAGetInputLayout(oldIl.GetAddressOf());
    D3D11_PRIMITIVE_TOPOLOGY oldTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    g_ctx->IAGetPrimitiveTopology(&oldTopo);
    ComPtr<ID3D11VertexShader> oldVs;
    ComPtr<ID3D11PixelShader> oldPs;
    g_ctx->VSGetShader(oldVs.GetAddressOf(), nullptr, nullptr);
    g_ctx->PSGetShader(oldPs.GetAddressOf(), nullptr, nullptr);
    ComPtr<ID3D11ShaderResourceView> oldSrv;
    g_ctx->PSGetShaderResources(0, 1, oldSrv.GetAddressOf());
    ComPtr<ID3D11SamplerState> oldSamp;
    g_ctx->PSGetSamplers(0, 1, oldSamp.GetAddressOf());

    // Render Cronq quad
    ID3D11RenderTargetView* rtvs[1] = {g_rtv.Get()};
    g_ctx->OMSetRenderTargets(1, rtvs, nullptr);
    D3D11_VIEWPORT vp{0.0f, 0.0f, sw, sh, 0.0f, 1.0f};
    g_ctx->RSSetViewports(1, &vp);
    const float bf[4] = {0, 0, 0, 0};
    g_ctx->OMSetBlendState(g_blend.Get(), bf, 0xFFFFFFFF);
    g_ctx->RSSetState(g_rast.Get());
    g_ctx->OMSetDepthStencilState(g_dss.Get(), 0);
    g_ctx->IASetInputLayout(g_il.Get());
    UINT stride = sizeof(Vertex), offset = 0;
    ID3D11Buffer* vbs[1] = {g_vb.Get()};
    g_ctx->IASetVertexBuffers(0, 1, vbs, &stride, &offset);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    g_ctx->VSSetShader(g_vs.Get(), nullptr, 0);
    g_ctx->PSSetShader(g_ps.Get(), nullptr, 0);
    ID3D11ShaderResourceView* srvs[1] = {g_srv.Get()};
    g_ctx->PSSetShaderResources(0, 1, srvs);
    ID3D11SamplerState* samps[1] = {g_samp.Get()};
    g_ctx->PSSetSamplers(0, 1, samps);
    g_ctx->Draw(4, 0);

    // Restore pipeline state
    ID3D11RenderTargetView* rOld[1] = {oldRtv.Get()};
    g_ctx->OMSetRenderTargets(1, rOld, oldDsv.Get());
    if (numVp > 0) g_ctx->RSSetViewports(1, &oldVp);
    g_ctx->OMSetBlendState(oldBlend.Get(), oldBlendFactor, oldSampleMask);
    g_ctx->RSSetState(oldRast.Get());
    g_ctx->OMSetDepthStencilState(oldDss.Get(), oldStencilRef);
    g_ctx->IASetInputLayout(oldIl.Get());
    g_ctx->IASetPrimitiveTopology(oldTopo);
    g_ctx->VSSetShader(oldVs.Get(), nullptr, 0);
    g_ctx->PSSetShader(oldPs.Get(), nullptr, 0);
    ID3D11ShaderResourceView* sOld[1] = {oldSrv.Get()};
    g_ctx->PSSetShaderResources(0, 1, sOld);
    ID3D11SamplerState* smOld[1] = {oldSamp.Get()};
    g_ctx->PSSetSamplers(0, 1, smOld);
}

HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!g_unloading.load()) DrawOverlay(sc);
    HRESULT hr = g_origPresent(sc, sync, flags);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        ReleaseRenderCache();
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE HookResize(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
    if (g_sc.Get() == sc) g_rtv.Reset();
    return g_origResize(sc, count, w, h, fmt, flags);
}

bool PatchVtable(void** vt, size_t idx, void* hook, void** origOut) {
    DWORD oldProt = 0;
    if (!VirtualProtect(&vt[idx], sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
    if (origOut) *origOut = vt[idx];
    vt[idx] = hook;
    VirtualProtect(&vt[idx], sizeof(void*), oldProt, &oldProt);
    return true;
}

DWORD WINAPI InitThread(LPVOID) {
    SECURITY_DESCRIPTOR sd{};
    InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
    SetSecurityDescriptorDacl(&sd, TRUE, nullptr, FALSE);
    SECURITY_ATTRIBUTES sa{sizeof(sa), &sd, FALSE};
    g_activeEvent = CreateEventW(&sa, TRUE, TRUE, L"Local\\CronqDxHookActive");

    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"CronqDxDummy";
    RegisterClassW(&wc);
    HWND dummy = CreateWindowExW(0, L"CronqDxDummy", L"", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr,
                                 wc.hInstance, nullptr);
    if (!dummy) return 0;

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount = 1;
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = dummy;
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;

    ComPtr<ID3D11Device> dev;
    ComPtr<IDXGISwapChain> sc;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    if (SUCCEEDED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1,
                                                D3D11_SDK_VERSION, &scd, sc.GetAddressOf(), dev.GetAddressOf(),
                                                nullptr, nullptr)) &&
        sc) {
        g_vtable = *reinterpret_cast<void***>(sc.Get());
        PatchVtable(g_vtable, 8, reinterpret_cast<void*>(&HookPresent), reinterpret_cast<void**>(&g_origPresent));
        PatchVtable(g_vtable, 13, reinterpret_cast<void*>(&HookResize), reinterpret_cast<void**>(&g_origResize));
    }

    DestroyWindow(dummy);
    UnregisterClassW(L"CronqDxDummy", wc.hInstance);
    return 0;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(mod);
        HANDLE t = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    } else if (reason == DLL_PROCESS_DETACH) {
        g_unloading.store(true);
        if (g_vtable) {
            if (g_origPresent) PatchVtable(g_vtable, 8, reinterpret_cast<void*>(g_origPresent), nullptr);
            if (g_origResize) PatchVtable(g_vtable, 13, reinterpret_cast<void*>(g_origResize), nullptr);
        }
        ReleaseRenderCache();
        if (g_frame) { UnmapViewOfFile(g_frame); g_frame = nullptr; }
        if (g_map) { CloseHandle(g_map); g_map = nullptr; }
        if (g_activeEvent) { CloseHandle(g_activeEvent); g_activeEvent = nullptr; }
    }
    return TRUE;
}
