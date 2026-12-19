// 渲染线程共用的 D3D11 小工具：着色器编译、管线状态保存与恢复、当前帧
#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <cstdint>

namespace btd {
namespace gfx {

template <class T>
void SafeRelease(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

// 用 d3dcompiler_47.dll（运行时加载）编译 HLSL；失败返回 nullptr 并写日志
ID3DBlob* Compile(const char* src, std::size_t len, const char* entry, const char* target);

// 这一帧画画要用的东西（render_hook.cpp 准备好，只在当次回调里有效）
struct Frame {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11Texture2D* bb = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;  // 后备缓冲
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;   // 有类型的格式
    UINT w = 0, h = 0, samples = 1;
    bool hdr = false;
    float scale = 1.0f;  // 界面缩放：高度 / 1080，限制在 0.85~2.5
    double nowMs = 0.0;  // QPC 毫秒
};

DXGI_FORMAT Typed(DXGI_FORMAT f);

// 管线状态的保存与恢复（只管我们会动到的部分）
struct Saved {
    ID3D11RenderTargetView* rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11BlendState* blend = nullptr;
    float blendFactor[4] = {};
    UINT sampleMask = 0;
    ID3D11DepthStencilState* dss = nullptr;
    UINT stencilRef = 0;
    ID3D11RasterizerState* rs = nullptr;
    UINT nViewports = 0;
    D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    UINT nScissors = 0;
    D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
    ID3D11InputLayout* layout = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11Buffer* vb = nullptr;
    UINT vbStride = 0, vbOffset = 0;
    ID3D11Buffer* ib = nullptr;
    DXGI_FORMAT ibFmt = DXGI_FORMAT_UNKNOWN;
    UINT ibOffset = 0;
    ID3D11VertexShader* vs = nullptr;
    ID3D11ClassInstance* vsInst[256] = {};
    UINT vsInstN = 256;
    ID3D11PixelShader* ps = nullptr;
    ID3D11ClassInstance* psInst[256] = {};
    UINT psInstN = 256;
    ID3D11GeometryShader* gs = nullptr;
    ID3D11HullShader* hs = nullptr;
    ID3D11DomainShader* ds = nullptr;
    ID3D11ShaderResourceView* psSrv = nullptr;
    ID3D11SamplerState* psSmp = nullptr;
    ID3D11Buffer* psCb = nullptr;
    ID3D11Buffer* vsCb = nullptr;

    void Capture(ID3D11DeviceContext* c);
    void Restore(ID3D11DeviceContext* c);
};

// 游戏的 device / context / swapchain 能不能用（log = 把三个对象虚表的来历写进日志）
bool RendererObjectsOk(ID3D11Device* dev, ID3D11DeviceContext* ctx, IDXGISwapChain* swap, bool log);
}  // namespace gfx

// ---- 各模块在画面钩子里的入口（渲染线程，状态已保存、锁已拿） ----
void FrameRingOnPresent(const gfx::Frame& f);  // 采集、倒放
void HudOnPresent(const gfx::Frame& f);        // 倒带界面、提示、水印
void ClipOnPresent(const gfx::Frame& f);       // 败者食尘的开场视频
void FrameRingReset();                          // 设备丢失 / 卸载
void HudReset();
void ClipReset();

}  // namespace btd
