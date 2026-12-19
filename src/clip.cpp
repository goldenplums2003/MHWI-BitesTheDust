// 败者食尘的开场素材：plugins\BitesTheDust\bites_the_dust.mp4（绿幕前拍的视频）和 bites_the_dust.mp3（倒带时的声音）。
// 视频在后台线程用 Media Foundation 边解边放：NV12 帧进 10 格的环形缓冲，渲染线程按播放时间取帧、上传成
// Y / UV 两张纹理，着色器里转成 RGB 并抠掉绿幕（幕布的颜色从第一帧画面的边缘估出来）。
// 素材文件只在玩家的机器上读，插件本身不带、也不改动它们。
#include <windows.h>
#include <d3d11.h>
#include <objbase.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <new>

#include "btd_core.h"
#include "gfx.h"
#include "media.h"

namespace btd {
namespace {
#ifdef BTD_TEST
double NowQpcMsReal() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
}
#endif

using gfx::SafeRelease;

constexpr int kSlots = 10;
constexpr double kFadeInMs = 120.0, kFadeOutMs = 220.0;

// ---- 解码线程 → 渲染线程的帧队列 ----
// 待播的帧是 head 起的 count 格；解码线程只写 head+count 那一格，渲染线程只读 head 那一格，互不重叠
struct Queue {
    SRWLOCK lock = SRWLOCK_INIT;
    std::uint8_t* data[kSlots] = {};
    double pts[kSlots] = {};
    int head = 0, count = 0;
    bool eos = false;
    bool resetReq = false;  // 渲染线程：放完了，回到开头重新备好前几帧
};
Queue g_q;
HANDLE g_wake = nullptr;
std::atomic<int> g_state{0};  // 0 = 没加载 / 加载中，1 = 可用，-1 = 不可用
// 下面这些在 g_state 变成 1 之前写好，之后只读
int g_w = 0, g_h = 0;
double g_durMs = 0.0, g_frameMs = 1000.0 / 60.0;
bool g_full = false, g_601 = false;
float g_keyCb = 0.0f, g_keyCr = 0.0f, g_sim = 0.0f, g_smooth = 0.0f, g_spill = 0.0f;

void QLock() { AcquireSRWLockExclusive(&g_q.lock); }
void QUnlock() { ReleaseSRWLockExclusive(&g_q.lock); }

// 从第一帧画面边缘（四周 4% 的一圈）里偏绿的像素估计幕布的色度，再按它的饱和度和起伏定阈值
void EstimateKey(const std::uint8_t* nv12, int w, int h, bool full) {
    const std::uint8_t* uv = nv12 + static_cast<std::size_t>(w) * h;
    const int cw = w / 2, chh = h / 2;
    const int bx = cw * 4 / 100 > 2 ? cw * 4 / 100 : 2, by = chh * 4 / 100 > 2 ? chh * 4 / 100 : 2;
    const float scale = full ? 255.0f : 224.0f;
    int hu[256] = {}, hv[256] = {};
    int n = 0, total = 0;
    auto border = [&](int x, int y) { return y < by || y >= chh - by || x < bx || x >= cw - bx; };
    for (int y = 0; y < chh; ++y)
        for (int x = 0; x < cw; ++x) {
            if (!border(x, y)) continue;
            const int u = uv[static_cast<std::size_t>(y) * w + 2 * x], v = uv[static_cast<std::size_t>(y) * w + 2 * x + 1];
            ++total;
            if ((u - 128) / scale < -0.04f && (v - 128) / scale < -0.04f) {
                ++hu[u];
                ++hv[v];
                ++n;
            }
        }
    auto median = [&](const int* hist) {
        int acc = 0;
        for (int i = 0; i < 256; ++i)
            if ((acc += hist[i]) * 2 >= n) return i;
        return 128;
    };
    float s90 = 0.0f;
    if (n >= total / 10 && n > 0) {
        g_keyCb = (median(hu) - 128) / scale;
        g_keyCr = (median(hv) - 128) / scale;
        int hd[256] = {};
        for (int y = 0; y < chh; ++y)
            for (int x = 0; x < cw; ++x) {
                if (!border(x, y)) continue;
                const float cb = (uv[static_cast<std::size_t>(y) * w + 2 * x] - 128) / scale;
                const float cr = (uv[static_cast<std::size_t>(y) * w + 2 * x + 1] - 128) / scale;
                if (cb >= -0.04f || cr >= -0.04f) continue;
                const int bin = static_cast<int>(std::hypot(cb - g_keyCb, cr - g_keyCr) * 512.0f);
                ++hd[bin < 255 ? bin : 255];
            }
        int acc = 0;
        for (int i = 0; i < 256; ++i)
            if ((acc += hd[i]) * 10 >= n * 9) {
                s90 = i / 512.0f;
                break;
            }
    } else {
        g_keyCb = -0.17f;  // 边缘找不到绿幕：按常见的绿幕颜色
        g_keyCr = -0.23f;
        Log("[btd] clip: no green screen found at the edges of the first frame; using a default key");
    }
    const float sat = std::hypot(g_keyCb, g_keyCr);
    float sim = std::fmax(0.42f * sat, 1.5f * s90 + 0.01f);
    sim = std::fmin(sim, 0.62f * sat);
    g_sim = std::fmax(sim, 0.03f);
    g_smooth = std::fmax(0.18f * sat, 0.015f);
    g_spill = std::fmax(0.30f * sat, 0.02f);
    Log("[btd] clip: key cb %.3f cr %.3f (spread %.3f, %d%% of the edge), threshold %.3f + %.3f, spill %.3f", g_keyCb,
        g_keyCr, s90, total ? n * 100 / total : 0, g_sim, g_smooth, g_spill);
}

void LoadSound(const wchar_t* path, SfxMaterial m, const char* what) {
    float* d = nullptr;
    int frames = 0, ch = 0, rate = 0;
    if (!media::DecodeAudio(path, d, frames, ch, rate, 30)) {
        Log("[btd] clip: %s: no usable audio", what);
        return;
    }
    SfxSetMaterial(m, d, frames, ch, rate);
    delete[] d;
    Log("[btd] clip: %s: %.2f s, %d ch, %d Hz", what, static_cast<double>(frames) / rate, ch, rate);
}

// 把队列补满（或到结尾）；中途渲染线程要求重来就停下
void Fill(media::Video& v) {
    static bool loggedErr = false;
    for (;;) {
        QLock();
        const bool stop = g_q.resetReq || g_q.eos || g_q.count >= kSlots;
        const int idx = (g_q.head + g_q.count) % kSlots;
        QUnlock();
        if (stop) return;
        double pts = 0.0;
        const int r = v.Read(g_q.data[idx], pts);
        QLock();
        if (!g_q.resetReq) {
            if (r == 1) {
                g_q.pts[idx] = pts;
                ++g_q.count;
            } else {
                g_q.eos = true;
            }
        }
        QUnlock();
        if (r < 0 && !loggedErr) {
            loggedErr = true;
            Log("[btd] clip: decode error; the clip ends early");
        }
    }
}

DWORD WINAPI LoadThread(void*) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    wchar_t video[MAX_PATH], audio[MAX_PATH];
    std::swprintf(video, MAX_PATH, L"%lsBitesTheDust\\bites_the_dust.mp4", PluginDir());
    std::swprintf(audio, MAX_PATH, L"%lsBitesTheDust\\bites_the_dust.mp3", PluginDir());
    if (GetFileAttributesW(audio) != INVALID_FILE_ATTRIBUTES) LoadSound(audio, SfxMaterial::BtdRewind, "bites_the_dust.mp3");
    if (GetFileAttributesW(video) == INVALID_FILE_ATTRIBUTES) {
        g_state.store(-1);
        return 0;
    }
    media::Video v;
    if (!v.Open(video)) {
        g_state.store(-1);
        return 0;
    }
    LoadSound(video, SfxMaterial::BtdIntro, "bites_the_dust.mp4 audio");
    const std::size_t bytes = static_cast<std::size_t>(v.w) * v.h * 3 / 2;
    for (int i = 0; i < kSlots; ++i) {
        g_q.data[i] = new (std::nothrow) std::uint8_t[bytes];
        if (!g_q.data[i]) {
            Log("[btd] clip: out of memory");
            g_state.store(-1);
            return 0;
        }
    }
    double pts = 0.0;
    if (v.Read(g_q.data[0], pts) != 1) {
        Log("[btd] clip: cannot decode the first frame");
        g_state.store(-1);
        return 0;
    }
    EstimateKey(g_q.data[0], v.w, v.h, v.fullRange);
    g_q.pts[0] = pts;
    g_q.count = 1;
    g_w = v.w;
    g_h = v.h;
    g_full = v.fullRange;
    g_601 = v.bt601;
    if (v.fps > 1.0) g_frameMs = 1000.0 / v.fps;
    g_durMs = v.durMs;
    Fill(v);
    Log("[btd] clip: bites_the_dust.mp4 %dx%d, %.2f s, %.1f fps, %s range, BT.%s", g_w, g_h, g_durMs / 1000.0, v.fps,
        g_full ? "full" : "limited", g_601 ? "601" : "709");
    g_state.store(1, std::memory_order_release);
    for (;;) {
        WaitForSingleObject(g_wake, 200);
        QLock();
        const bool reset = g_q.resetReq;
        if (reset) {
            g_q.head = g_q.count = 0;
            g_q.eos = false;
            g_q.resetReq = false;
        }
        QUnlock();
        if (reset && !v.Rewind()) {
            QLock();
            g_q.eos = true;
            QUnlock();
            Log("[btd] clip: cannot seek back to the start");
        }
        Fill(v);
    }
}

// ---- 渲染 ----
const char kHlsl[] = R"(
Texture2D<float> ty : register(t0);
Texture2D<float2> tc : register(t1);
SamplerState sm : register(s0);
cbuffer P : register(b0) {
    float4 rect;   // 素材在屏幕上的范围（0~1）：x0 y0 x1 y1
    float4 key;    // 幕布色度 cb cr、阈值、过渡宽度
    float4 opt;    // 去绿边的范围、不透明度、全范围 YUV、BT.601
    float4 texel;  // 色度纹理一个像素的 uv 大小
};
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs_main(uint id : SV_VertexID) {
    V o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.uv = p;
    o.pos = float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float2 Chroma(float2 uv) {
    float2 c = tc.SampleLevel(sm, uv, 0) - 128.0 / 255.0;
    return opt.z > 0.5 ? c : c * (255.0 / 224.0);
}
float Dist(float2 uv) { return distance(Chroma(uv), key.xy); }
float4 ps_main(V i) : SV_Target {
    float2 uv = (i.uv - rect.xy) / (rect.zw - rect.xy);
    if (any(uv < 0) || any(uv > 1)) discard;
    float y = ty.SampleLevel(sm, uv, 0);
    if (opt.z < 0.5) y = (y - 16.0 / 255.0) * (255.0 / 219.0);
    float2 c = Chroma(uv);
    // 色度距离做个小范围平均，边缘不毛
    float d = (distance(c, key.xy) * 2 + Dist(uv + float2(texel.x, 0)) + Dist(uv - float2(texel.x, 0)) +
               Dist(uv + float2(0, texel.y)) + Dist(uv - float2(0, texel.y))) / 6;
    float base = d - key.z;
    float a = pow(saturate(base / key.w), 1.5);
    float sp = pow(saturate(base / opt.x), 1.5);
    float3 rgb = opt.w > 0.5 ? float3(y + 1.402 * c.y, y - 0.344136 * c.x - 0.714136 * c.y, y + 1.772 * c.x)
                             : float3(y + 1.5748 * c.y, y - 0.187324 * c.x - 0.468124 * c.y, y + 1.8556 * c.x);
    // 靠近幕布颜色的地方去饱和，去掉人物边缘反上来的绿光
    float l = dot(rgb, float3(0.2126, 0.7152, 0.0722));
    rgb = saturate(lerp(l.xxx, rgb, sp));
    return float4(rgb, a * opt.y);
}
)";

struct Gpu {
    ID3D11Device* dev = nullptr;
    ID3D11Texture2D *ty = nullptr, *tc = nullptr;
    ID3D11ShaderResourceView *sy = nullptr, *sc = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11SamplerState* smp = nullptr;
    ID3D11BlendState* blend = nullptr;
    ID3D11RasterizerState* rs = nullptr;
    ID3D11DepthStencilState* dss = nullptr;
    ID3D11Buffer* cb = nullptr;
    bool failed = false;
};
Gpu g;

void ReleaseGpu() {
    SafeRelease(g.sy);
    SafeRelease(g.sc);
    SafeRelease(g.ty);
    SafeRelease(g.tc);
    SafeRelease(g.vs);
    SafeRelease(g.ps);
    SafeRelease(g.smp);
    SafeRelease(g.blend);
    SafeRelease(g.rs);
    SafeRelease(g.dss);
    SafeRelease(g.cb);
    g.dev = nullptr;
    g.failed = false;
}

bool EnsureGpu(const gfx::Frame& f) {
    if (g.dev == f.dev && (g.ps || g.failed)) return !g.failed;
    ReleaseGpu();
    g.dev = f.dev;
    g.failed = true;
    ID3D11Device* d = f.dev;
    ID3DBlob* vsb = gfx::Compile(kHlsl, sizeof kHlsl - 1, "vs_main", "vs_4_0");
    ID3DBlob* psb = gfx::Compile(kHlsl, sizeof kHlsl - 1, "ps_main", "ps_4_0");
    bool ok = vsb && psb &&
              SUCCEEDED(d->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g.vs)) &&
              SUCCEEDED(d->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g.ps));
    SafeRelease(vsb);
    SafeRelease(psb);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(g_w);
    td.Height = static_cast<UINT>(g_h);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ok = ok && SUCCEEDED(d->CreateTexture2D(&td, nullptr, &g.ty)) &&
         SUCCEEDED(d->CreateShaderResourceView(g.ty, nullptr, &g.sy));
    td.Width /= 2;
    td.Height /= 2;
    td.Format = DXGI_FORMAT_R8G8_UNORM;
    ok = ok && SUCCEEDED(d->CreateTexture2D(&td, nullptr, &g.tc)) &&
         SUCCEEDED(d->CreateShaderResourceView(g.tc, nullptr, &g.sc));
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    ok = ok && SUCCEEDED(d->CreateSamplerState(&sd, &g.smp));
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    ok = ok && SUCCEEDED(d->CreateBlendState(&bd, &g.blend));
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    ok = ok && SUCCEEDED(d->CreateRasterizerState(&rd, &g.rs));
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = FALSE;
    dd.StencilEnable = FALSE;
    ok = ok && SUCCEEDED(d->CreateDepthStencilState(&dd, &g.dss));
    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = 64;
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    ok = ok && SUCCEEDED(d->CreateBuffer(&cbd, nullptr, &g.cb));
    if (!ok) {
        Log("[btd] clip: cannot create GPU resources; the intro clip is skipped");
        ID3D11Device* keep = g.dev;
        ReleaseGpu();
        g.dev = keep;
        g.failed = true;
        return false;
    }
    g.failed = false;
    return true;
}

void Upload(ID3D11DeviceContext* c, const std::uint8_t* nv12) {
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(c->Map(g.ty, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        for (int r = 0; r < g_h; ++r)
            std::memcpy(static_cast<std::uint8_t*>(m.pData) + static_cast<std::size_t>(r) * m.RowPitch,
                        nv12 + static_cast<std::size_t>(r) * g_w, g_w);
        c->Unmap(g.ty, 0);
    }
    const std::uint8_t* uv = nv12 + static_cast<std::size_t>(g_w) * g_h;
    if (SUCCEEDED(c->Map(g.tc, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        for (int r = 0; r < g_h / 2; ++r)
            std::memcpy(static_cast<std::uint8_t*>(m.pData) + static_cast<std::size_t>(r) * m.RowPitch,
                        uv + static_cast<std::size_t>(r) * g_w, g_w);
        c->Unmap(g.tc, 0);
    }
}

void Draw(const gfx::Frame& f, float alpha) {
    ID3D11DeviceContext* c = f.ctx;
    // 素材按比例放满屏幕（比例不同时两边或上下留空）
    const float va = static_cast<float>(g_w) / g_h, sa = static_cast<float>(f.w) / (f.h ? f.h : 1);
    float x0 = 0.0f, y0 = 0.0f, x1 = 1.0f, y1 = 1.0f;
    if (sa > va) {
        const float k = va / sa;
        x0 = (1.0f - k) * 0.5f;
        x1 = x0 + k;
    } else {
        const float k = sa / va;
        y0 = (1.0f - k) * 0.5f;
        y1 = y0 + k;
    }
    const float p[16] = {x0,      y0,      x1,         y1,         g_keyCb, g_keyCr, g_sim,           g_smooth,
                         g_spill, alpha,   g_full ? 1.0f : 0.0f, g_601 ? 1.0f : 0.0f, 2.0f / g_w, 2.0f / g_h, 0.0f, 0.0f};
    c->UpdateSubresource(g.cb, 0, nullptr, p, 0, 0);
    ID3D11ShaderResourceView* prev[2] = {};
    c->PSGetShaderResources(0, 2, prev);
    c->OMSetRenderTargets(1, &f.rtv, nullptr);
    c->OMSetBlendState(g.blend, nullptr, 0xFFFFFFFFu);
    c->OMSetDepthStencilState(g.dss, 0);
    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(f.w), static_cast<float>(f.h), 0.0f, 1.0f};
    c->RSSetViewports(1, &vp);
    c->RSSetState(g.rs);
    c->IASetInputLayout(nullptr);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(g.vs, nullptr, 0);
    c->GSSetShader(nullptr, nullptr, 0);
    c->HSSetShader(nullptr, nullptr, 0);
    c->DSSetShader(nullptr, nullptr, 0);
    c->PSSetShader(g.ps, nullptr, 0);
    ID3D11ShaderResourceView* srv[2] = {g.sy, g.sc};
    c->PSSetShaderResources(0, 2, srv);
    c->PSSetSamplers(0, 1, &g.smp);
    c->PSSetConstantBuffers(0, 1, &g.cb);
    c->Draw(3, 0);
    c->PSSetShaderResources(0, 2, prev);
    for (auto* s : prev) SafeRelease(s);
}

enum class Play { Idle, Waiting, Playing, Done };
Play g_play = Play::Idle;
std::uint32_t g_seenGen = 0;
double g_t0 = 0.0, g_waitT = 0.0, g_uploaded = -1.0;

void RequestReset() {
    QLock();
    g_q.resetReq = true;
    QUnlock();
    if (g_wake) SetEvent(g_wake);
}

void Finish() {
    Rw().introDone.store(true, std::memory_order_release);
    if (g_play == Play::Waiting || g_play == Play::Playing) RequestReset();
    g_play = Play::Done;
}

}  // namespace

void ClipInit() {
    if (g_wake) return;
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE t = CreateThread(nullptr, 0, LoadThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
    else g_state.store(-1);
}

bool ClipReady() { return g_state.load(std::memory_order_acquire) == 1; }
double ClipDurationMs() { return ClipReady() ? g_durMs : 0.0; }

void ClipReset() { ReleaseGpu(); }

#ifdef BTD_TEST
// 离线测试：只统计数字，不输出画面。解完整段视频，按和着色器相同的算法（不含边缘平均）算每隔 10 帧的透明比例
extern "C" int BtdTest_ClipStats(const wchar_t* path) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    media::Video v;
    if (!v.Open(path)) return 0;
    std::uint8_t* buf = new std::uint8_t[static_cast<std::size_t>(v.w) * v.h * 3 / 2];
    const double t0 = NowQpcMsReal();
    int frames = 0;
    double pts = 0.0, lastPts = 0.0;
    double clear = 0, partial = 0, solid = 0;
    int sampled = 0;
    for (;;) {
        const int r = v.Read(buf, pts);
        if (r != 1) {
            if (r < 0) std::printf("    解码出错（第 %d 帧）\n", frames);
            break;
        }
        if (frames == 0) EstimateKey(buf, v.w, v.h, v.fullRange);
        if (frames % 10 == 0) {
            const float scale = v.fullRange ? 255.0f : 224.0f;
            const std::uint8_t* uv = buf + static_cast<std::size_t>(v.w) * v.h;
            int c0 = 0, c1 = 0, c2 = 0;
            for (int y = 0; y < v.h / 2; y += 2)
                for (int x = 0; x < v.w / 2; x += 2) {
                    const float cb = (uv[static_cast<std::size_t>(y) * v.w + 2 * x] - 128) / scale;
                    const float cr = (uv[static_cast<std::size_t>(y) * v.w + 2 * x + 1] - 128) / scale;
                    const float base = std::hypot(cb - g_keyCb, cr - g_keyCr) - g_sim;
                    const float a = std::pow(std::fmax(0.0f, std::fmin(1.0f, base / g_smooth)), 1.5f);
                    if (a < 0.05f) ++c0;
                    else if (a > 0.95f) ++c2;
                    else ++c1;
                }
            const double n = c0 + c1 + c2;
            clear += c0 / n;
            partial += c1 / n;
            solid += c2 / n;
            ++sampled;
        }
        lastPts = pts;
        ++frames;
    }
    const double ms = NowQpcMsReal() - t0;
    std::printf("    %dx%d，%d 帧，时长 %.2f 秒（最后一帧 %.3f 秒），%.1f fps，%s，BT.%s\n", v.w, v.h, frames, v.durMs / 1000.0,
                lastPts / 1000.0, v.fps, v.fullRange ? "全范围" : "有限范围", v.bt601 ? "601" : "709");
    std::printf("    解码速度 %.0f 帧/秒（实时需要 %.0f）\n", frames / (ms / 1000.0), v.fps);
    std::printf("    幕布色度 cb %.3f cr %.3f，阈值 %.3f + %.3f\n", g_keyCb, g_keyCr, g_sim, g_smooth);
    if (sampled)
        std::printf("    抽样 %d 帧：抠掉 %.1f%%，半透明 %.1f%%，保留 %.1f%%\n", sampled, clear * 100 / sampled,
                    partial * 100 / sampled, solid * 100 / sampled);
    delete[] buf;
    v.Close();
    return frames;
}
#endif

void ClipOnPresent(const gfx::Frame& f) {
    RewindShared& s = Rw();
    if (CurPhase() != Phase::Intro) {
        if (g_play == Play::Waiting || g_play == Play::Playing) RequestReset();  // 中途中止
        g_play = Play::Idle;
        return;
    }
    const std::uint32_t gen = s.gen.load(std::memory_order_acquire);
    if (gen != g_seenGen) {
        g_seenGen = gen;
        g_play = Play::Waiting;
        g_waitT = f.nowMs;
        g_uploaded = -1.0;
    }
    if (g_play == Play::Idle || g_play == Play::Done) return;
    if (!ClipReady() || !EnsureGpu(f)) {
        Finish();
        return;
    }
    if (g_play == Play::Waiting) {
        bool have = false;
        for (int i = 0;; ++i) {
            QLock();
            have = g_q.count > 0 && !g_q.resetReq && g_q.pts[g_q.head] < 1.0;
            QUnlock();
#ifdef BTD_TEST
            if (!have && i < 2000) {  // 离线测试的时钟比真实时间快：等解码线程回到开头
                Sleep(1);
                continue;
            }
#else
            (void)i;
#endif
            break;
        }
        if (!have) {
            if (f.nowMs - g_waitT > 1500.0) {
                Log("[btd] clip: the first frame is not ready; skipping the intro clip");
                Finish();
            }
            return;
        }
        g_play = Play::Playing;
        g_t0 = f.nowMs;
        s.introStarted.store(true, std::memory_order_release);
    }
    const double el = f.nowMs - g_t0;
#ifdef BTD_TEST
    // 离线测试的时钟比真实时间快：等解码线程跟上，结果才稳定
    for (int i = 0; i < 2000; ++i) {
        QLock();
        const bool caught = g_q.eos || g_q.count >= kSlots ||
                            (g_q.count > 0 && g_q.pts[(g_q.head + g_q.count - 1) % kSlots] >= el);
        QUnlock();
        if (caught) break;
        Sleep(1);
    }
#endif
    int pick = -1;
    double pts = 0.0, last = 0.0;
    bool freed = false, ended = false;
    QLock();
    while (g_q.count >= 2 && g_q.pts[(g_q.head + 1) % kSlots] <= el) {
        g_q.head = (g_q.head + 1) % kSlots;
        --g_q.count;
        freed = true;
    }
    if (g_q.count >= 1) {
        pick = g_q.head;
        pts = g_q.pts[pick];
        last = g_q.pts[(g_q.head + g_q.count - 1) % kSlots];
    }
    ended = g_q.eos && g_q.count <= 1;
    QUnlock();
    if (freed && g_wake) SetEvent(g_wake);
    if (pick >= 0 && pts != g_uploaded) {
        Upload(f.ctx, g_q.data[pick]);
        g_uploaded = pts;
    }
    double dur = g_durMs;
    if (ended && (dur <= 0.0 || last + g_frameMs < dur)) dur = last + g_frameMs;  // 文件没记时长，或提前读完
    if (dur > 0.0 && el >= dur) {
        Finish();
        return;
    }
    if (g_uploaded < 0.0) return;
    float a = static_cast<float>(el / kFadeInMs);
    if (dur > 0.0) a = std::fmin(a, static_cast<float>((dur - el) / kFadeOutMs));
    a = std::fmax(0.0f, std::fmin(1.0f, a));
    Draw(f, a);
}

}  // namespace btd
