// 渲染线程共用的 D3D11 小工具
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <cstring>
#include <cstdio>

#include "safe_probe.h"
#include "btd_core.h"
#include "gfx.h"

namespace btd {
namespace gfx {

ID3DBlob* Compile(const char* src, std::size_t len, const char* entry, const char* target) {
    static pD3DCompile fn = nullptr;
    if (!fn) {
        HMODULE m = GetModuleHandleW(L"d3dcompiler_47.dll");
        if (!m) m = LoadLibraryW(L"d3dcompiler_47.dll");
        fn = m ? reinterpret_cast<pD3DCompile>(reinterpret_cast<void*>(GetProcAddress(m, "D3DCompile"))) : nullptr;
        if (!fn) {
            Log("[btd] gfx: d3dcompiler_47.dll unavailable");
            return nullptr;
        }
    }
    ID3DBlob* code = nullptr;
    ID3DBlob* err = nullptr;
    const HRESULT hr = fn(src, len, nullptr, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr)) {
        Log("[btd] gfx: compile %s failed: %s", entry, err ? static_cast<const char*>(err->GetBufferPointer()) : "");
        SafeRelease(code);
    }
    SafeRelease(err);
    return code;
}

// 无类型的后备缓冲取一个具体格式；本来就有类型的（包括 sRGB）原样用
DXGI_FORMAT Typed(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        default: return f;
    }
}

void Saved::Capture(ID3D11DeviceContext* c) {
    c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, &dsv);
    c->OMGetBlendState(&blend, blendFactor, &sampleMask);
    c->OMGetDepthStencilState(&dss, &stencilRef);
    c->RSGetState(&rs);
    nViewports = nScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    c->RSGetViewports(&nViewports, viewports);
    c->RSGetScissorRects(&nScissors, scissors);
    c->IAGetInputLayout(&layout);
    c->IAGetPrimitiveTopology(&topo);
    c->IAGetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
    c->IAGetIndexBuffer(&ib, &ibFmt, &ibOffset);
    c->VSGetShader(&vs, vsInst, &vsInstN);
    c->PSGetShader(&ps, psInst, &psInstN);
    c->GSGetShader(&gs, nullptr, nullptr);
    c->HSGetShader(&hs, nullptr, nullptr);
    c->DSGetShader(&ds, nullptr, nullptr);
    c->PSGetShaderResources(0, 1, &psSrv);
    c->PSGetSamplers(0, 1, &psSmp);
    c->PSGetConstantBuffers(0, 1, &psCb);
    c->VSGetConstantBuffers(0, 1, &vsCb);
}

void Saved::Restore(ID3D11DeviceContext* c) {
    c->PSSetShaderResources(0, 1, &psSrv);
    c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtv, dsv);
    c->OMSetBlendState(blend, blendFactor, sampleMask);
    c->OMSetDepthStencilState(dss, stencilRef);
    c->RSSetState(rs);
    c->RSSetViewports(nViewports, viewports);
    c->RSSetScissorRects(nScissors, scissors);
    c->IASetInputLayout(layout);
    c->IASetPrimitiveTopology(topo);
    c->IASetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
    c->IASetIndexBuffer(ib, ibFmt, ibOffset);
    c->VSSetShader(vs, vsInst, vsInstN);
    c->PSSetShader(ps, psInst, psInstN);
    c->GSSetShader(gs, nullptr, 0);
    c->HSSetShader(hs, nullptr, 0);
    c->DSSetShader(ds, nullptr, 0);
    c->PSSetSamplers(0, 1, &psSmp);
    c->PSSetConstantBuffers(0, 1, &psCb);
    c->VSSetConstantBuffers(0, 1, &vsCb);
    for (auto*& p : rtv) SafeRelease(p);
    SafeRelease(dsv);
    SafeRelease(blend);
    SafeRelease(dss);
    SafeRelease(rs);
    SafeRelease(layout);
    SafeRelease(vb);
    SafeRelease(ib);
    SafeRelease(vs);
    for (UINT i = 0; i < vsInstN && i < 256; ++i) SafeRelease(vsInst[i]);
    SafeRelease(ps);
    for (UINT i = 0; i < psInstN && i < 256; ++i) SafeRelease(psInst[i]);
    SafeRelease(gs);
    SafeRelease(hs);
    SafeRelease(ds);
    SafeRelease(psSrv);
    SafeRelease(psSmp);
    SafeRelease(psCb);
    SafeRelease(vsCb);
}

// 地址所在的模块名（不在模块里就写内存类型），日志用
static void Where(std::uintptr_t addr, char* out, std::size_t cap) {
    HMODULE m = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(addr), &m) &&
        m) {
        char path[MAX_PATH] = {};
        GetModuleFileNameA(m, path, MAX_PATH);
        const char* base = std::strrchr(path, '\\');
        std::snprintf(out, cap, "%s+0x%llx", base ? base + 1 : path,
                      static_cast<unsigned long long>(addr - reinterpret_cast<std::uintptr_t>(m)));
        return;
    }
    MEMORY_BASIC_INFORMATION mi{};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &mi, sizeof mi))
        std::snprintf(out, cap, "no-module(state %lx type %lx prot %lx alloc %p)", mi.State, mi.Type, mi.Protect,
                      mi.AllocationBase);
    else
        std::snprintf(out, cap, "unqueryable");
}

static bool Executable(std::uintptr_t addr) {
    MEMORY_BASIC_INFORMATION mi{};
    if (!addr || !VirtualQuery(reinterpret_cast<const void*>(addr), &mi, sizeof mi)) return false;
    return mi.State == MEM_COMMIT && (mi.Protect & PAGE_GUARD) == 0 &&
           (mi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

// 像 COM 对象：虚表可读，前三项（QueryInterface、AddRef、Release）指向可执行内存。
// 不要求虚表在模块里：有的叠加层（录屏、帧数显示）会把虚表换成自己堆上的副本
static bool ComLike(const void* obj) {
    std::uintptr_t vt = 0;
    if (!probe::Read(reinterpret_cast<std::uintptr_t>(obj), vt) || !vt) return false;
    for (int i = 0; i < 3; ++i) {
        std::uintptr_t fn = 0;
        if (!probe::Read(vt + i * sizeof(void*), fn) || !Executable(fn)) return false;
    }
    return true;
}

static bool IsA(IUnknown* o, REFIID iid) {
    void* p = nullptr;
    if (FAILED(o->QueryInterface(iid, &p)) || !p) return false;
    static_cast<IUnknown*>(p)->Release();
    return true;
}

static void Describe(const char* name, const void* obj) {
    std::uintptr_t vt = 0, fn = 0;
    probe::Read(reinterpret_cast<std::uintptr_t>(obj), vt);
    if (vt) probe::Read(vt, fn);
    char a[160], b[160];
    Where(vt, a, sizeof a);
    Where(fn, b, sizeof b);
    Log("[btd] render: %s %p vtable %p (%s) [0] %p (%s)", name, obj, reinterpret_cast<void*>(vt), a,
        reinterpret_cast<void*>(fn), b);
}

// 游戏的 device / context / swapchain 能不能用：像 COM 对象，并且 QueryInterface 认得对应接口
bool RendererObjectsOk(ID3D11Device* dev, ID3D11DeviceContext* ctx, IDXGISwapChain* swap, bool log) {
    const bool com = dev && ctx && swap && ComLike(dev) && ComLike(ctx) && ComLike(swap);
    const bool typed = com && IsA(dev, __uuidof(ID3D11Device)) && IsA(ctx, __uuidof(ID3D11DeviceContext)) &&
                       IsA(swap, __uuidof(IDXGISwapChain));
    if (log) {
        Describe("device", dev);
        Describe("context", ctx);
        Describe("swapchain", swap);
        if (!typed) Log("[btd] render: renderer objects not usable (com %d); drawing disabled", com ? 1 : 0);
    }
    return typed;
}

}  // namespace gfx

}  // namespace btd
