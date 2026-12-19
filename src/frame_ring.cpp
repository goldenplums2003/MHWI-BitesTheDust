// 倒放画面（渲染线程）：把游戏画面按固定频率缩小存进显存里的环形缓冲，倒带时倒着画回屏幕。
// 倒放按「游戏时间」走：每张画面记下累计的游戏时间（暂停、倒带期间不算），倒放位置按 实际经过时间 × 倍速 往回挪，
// 所以倍速不受帧数高低、中途暂停的影响。
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstring>

#include "btd_core.h"
#include "btd_engine.h"
#include "gfx.h"

namespace btd {
namespace {

using gfx::SafeRelease;

constexpr int kMaxSlots = 600;

const char kHlsl[] = R"(
struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VO vs_main(uint id : SV_VertexID) {
    VO o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.uv = uv;
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}
cbuffer Params : register(b0) {
    float4 p0;  // 前一张, 后一张, 混合比例, 不透明度
    float4 p1;  // 时间(秒), 效果强度, HDR, 样式
    float4 p2;  // 这次倒带开始后的秒数, 宽高比, 已倒回秒数, 0
    float4 p3;  // 屏幕宽, 屏幕高, 1/采集宽, 1/采集高
};
SamplerState smp : register(s0);

Texture2D grab : register(t0);
float4 ps_down(VO i) : SV_Target {
    float2 d = p0.xy;
    float3 c = grab.Sample(smp, i.uv + float2(-d.x, -d.y)).rgb + grab.Sample(smp, i.uv + float2(d.x, -d.y)).rgb +
               grab.Sample(smp, i.uv + float2(-d.x, d.y)).rgb + grab.Sample(smp, i.uv + float2(d.x, d.y)).rgb;
    return float4(c * 0.25, 1.0);
}

Texture2DArray ring : register(t0);
float3 S(float2 uv) {
    float3 a = ring.SampleLevel(smp, float3(uv, p0.x), 0).rgb;
    float3 b = ring.SampleLevel(smp, float3(uv, p0.y), 0).rgb;
    return lerp(a, b, p0.z);
}
float Luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float Hash(float n) { return frac(sin(n * 12.9898) * 43758.5453); }

// 默认：褪色、偏冷、暗角、缓慢上移的亮带
float3 Horizon(float2 uv, float k) {
    float3 c = S(uv);
    c = lerp(c, Luma(c).xxx, 0.55 * k);
    c = lerp(c, c * float3(0.90, 0.98, 1.10), k);
    float2 q = uv - 0.5;
    c *= lerp(1.0, saturate(1.0 - dot(q, q) * 1.35), k);
    float band = frac(uv.y * 0.6 - p1.x * 0.45);
    c += (p1.z > 0.5 ? 0.0 : 0.045) * k * smoothstep(0.965, 1.0, band);
    return c;
}

// 败者食尘：粉紫双色、开头负片闪光与冲击波、径向缩放模糊、色差、心跳脉冲、紫色暗角
float3 BitesTheDust(float2 uv, float k) {
    float e = p2.x;
    float2 q = uv - 0.5;
    float r = length(float2(q.x * p2.y, q.y));
    float wave = exp(-pow((r - e * 1.6) / 0.04, 2.0)) * saturate(1.0 - e / 0.9);
    float2 uw = uv - q * wave * 0.07 * k;
    float zoom = (0.022 + 0.05 * exp(-e * 3.0)) * k;
    float2 ca = q * 0.010 * k;
    float3 acc = 0;
    [unroll] for (int i = 0; i < 6; ++i) {
        float2 u = 0.5 + (uw - 0.5) * (1.0 - zoom * (i / 5.0));
        acc += float3(S(u + ca).r, S(u).g, S(u - ca).b);
    }
    float3 c = acc / 6.0;
    float l = Luma(c);
    float3 dark = float3(0.13, 0.03, 0.19), mid = float3(0.78, 0.26, 0.64), light = float3(1.0, 0.80, 0.93);
    float3 duo = l < 0.5 ? lerp(dark, mid, l * 2.0) : lerp(mid, light, l * 2.0 - 1.0);
    c = lerp(c, duo, 0.82 * k);
    float inv = exp(-e * 11.0);
    c = lerp(c, 1.0 - c, inv * k);
    float pulse = exp(-frac(e / 1.25) * 16.0) * step(0.7, e);
    c += (pulse * 0.16 + wave * 0.5) * k * float3(1.0, 0.55, 0.88);
    float v = saturate(r * 1.25 - 0.25);
    c = lerp(c, float3(0.20, 0.02, 0.26), v * v * 0.85 * k);
    return c;
}

// 男人领域：漫画网点、墨线、集中线、纸色
float3 Manga(float2 uv, float2 px, float k) {
    float3 c0 = S(uv);
    float l = Luma(c0);
    float2 t = p3.zw;
    float tl = Luma(S(uv + float2(-t.x, -t.y))), tc = Luma(S(uv + float2(0, -t.y))), tr = Luma(S(uv + float2(t.x, -t.y)));
    float ml = Luma(S(uv + float2(-t.x, 0))), mr = Luma(S(uv + float2(t.x, 0)));
    float bl = Luma(S(uv + float2(-t.x, t.y))), bc = Luma(S(uv + float2(0, t.y))), br = Luma(S(uv + float2(t.x, t.y)));
    float gx = (tr + 2.0 * mr + br) - (tl + 2.0 * ml + bl);
    float gy = (bl + 2.0 * bc + br) - (tl + 2.0 * tc + tr);
    float edge = smoothstep(0.16, 0.42, sqrt(gx * gx + gy * gy));
    float tone = smoothstep(0.12, 0.72, l);
    float cell = 7.0 * max(p3.y / 1080.0, 0.85);
    float2 f = frac(float2(px.x + px.y, px.x - px.y) * 0.70710678 / cell) - 0.5;
    float dotR = sqrt(saturate(1.0 - tone)) * 0.62;
    float aaw = 0.75 / cell;
    float dots = 1.0 - smoothstep(dotR - aaw, dotR + aaw, length(f));
    float solid = 1.0 - smoothstep(0.07, 0.15, l);
    float ink = saturate(max(max(dots, solid), edge));
    float2 q = uv - 0.5;
    float2 qa = float2(q.x * p2.y, q.y);
    float seg = floor((atan2(qa.y, qa.x) + 3.14159265) / 6.2831853 * 360.0);
    float h = Hash(seg + floor(p1.x * 8.0) * 17.0);
    float lines = step(0.84, h) * smoothstep(0.30 + h * 0.14, 0.64, length(qa));
    ink = max(ink, lines * 0.92);
    float3 paper = float3(0.95, 0.91, 0.80), inkC = float3(0.09, 0.07, 0.06);
    float3 m = lerp(paper, inkC, ink);
    m = lerp(m, paper, exp(-p2.x * 9.0) * 0.75);
    return lerp(c0, m, k);
}

float4 ps_show(VO i) : SV_Target {
    float k = p1.y;
    int style = (int)(p1.w + 0.5);
    float3 c;
    if (style == 1) c = S(i.uv);
    else if (style == 2) c = BitesTheDust(i.uv, k);
    else if (style == 3) c = Manga(i.uv, i.uv * p3.xy, k);
    else c = Horizon(i.uv, k);
    return float4(c, p0.w);
}
)";

struct Gpu {
    ID3D11Device* dev = nullptr;  // 不持有引用，只用来判断设备换没换
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    UINT bbW = 0, bbH = 0, bbSamples = 1;
    ID3D11Texture2D* grab = nullptr;
    ID3D11ShaderResourceView* grabSrv = nullptr;
    ID3D11Texture2D* ring = nullptr;
    ID3D11ShaderResourceView* ringSrv = nullptr;
    ID3D11RenderTargetView* slotRtv[kMaxSlots] = {};
    int slots = 0;
    UINT capW = 0, capH = 0;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* psDown = nullptr;
    ID3D11PixelShader* psShow = nullptr;
    ID3D11SamplerState* smp = nullptr;
    ID3D11BlendState* blendOff = nullptr;
    ID3D11BlendState* blendAlpha = nullptr;
    ID3D11RasterizerState* rs = nullptr;
    ID3D11DepthStencilState* dss = nullptr;
    ID3D11Buffer* cb = nullptr;
};
Gpu g;
bool g_broken = false;
int g_failStreak = 0;

struct SlotInfo {
    std::uint32_t frame;
    double pt;  // 累计游戏时间（毫秒）
};
// 环形缓冲：slot[(head + i) % slots]，i = 0 最旧
SlotInfo g_meta[kMaxSlots];
int g_head = 0, g_count = 0;
double g_lastCapT = -1e9;  // 上次采集的 QPC 时刻
double g_playT = 0.0;      // 累计游戏时间
std::uint32_t g_lastCapFrame = 0xFFFFFFFFu;
bool g_gapNext = false;    // 下一张和上一张之间隔着回退 / 丢弃：间隔按帧数算

// 倒放
std::uint32_t g_seenGen = 0;
double g_cursor = 0.0, g_startPt = 0.0;  // 游戏时间（毫秒）
double g_lastDrawT = 0.0, g_startT = 0.0, g_fadeT0 = 0.0;
Phase g_lastPhase = Phase::Idle;
RewindVisual g_visual;

UINT BytesPerPixel(DXGI_FORMAT f) {
    return (f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_UNORM) ? 8 : 4;
}

void ReleaseGrab() {
    SafeRelease(g.grabSrv);
    SafeRelease(g.grab);
    g.bbW = g.bbH = 0;
}
void ReleaseRing() {
    for (int i = 0; i < kMaxSlots; ++i) SafeRelease(g.slotRtv[i]);
    SafeRelease(g.ringSrv);
    SafeRelease(g.ring);
    g.slots = 0;
}
void ReleaseAll() {
    ReleaseGrab();
    ReleaseRing();
    SafeRelease(g.vs);
    SafeRelease(g.psDown);
    SafeRelease(g.psShow);
    SafeRelease(g.smp);
    SafeRelease(g.blendOff);
    SafeRelease(g.blendAlpha);
    SafeRelease(g.rs);
    SafeRelease(g.dss);
    SafeRelease(g.cb);
    g.dev = nullptr;
    g.fmt = DXGI_FORMAT_UNKNOWN;
    g_count = g_head = 0;
}

bool CreatePipeline(ID3D11Device* dev) {
    ID3DBlob* vsb = gfx::Compile(kHlsl, sizeof kHlsl - 1, "vs_main", "vs_4_0");
    ID3DBlob* pdb = gfx::Compile(kHlsl, sizeof kHlsl - 1, "ps_down", "ps_4_0");
    ID3DBlob* psb = gfx::Compile(kHlsl, sizeof kHlsl - 1, "ps_show", "ps_4_0");
    bool ok = vsb && pdb && psb;
    if (ok) {
        ok = SUCCEEDED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g.vs)) &&
             SUCCEEDED(dev->CreatePixelShader(pdb->GetBufferPointer(), pdb->GetBufferSize(), nullptr, &g.psDown)) &&
             SUCCEEDED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g.psShow));
    }
    SafeRelease(vsb);
    SafeRelease(pdb);
    SafeRelease(psb);
    if (!ok) return false;

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_BLEND_DESC bo{};
    bo.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    D3D11_BLEND_DESC ba = bo;
    ba.RenderTarget[0].BlendEnable = TRUE;
    ba.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    ba.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    ba.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    ba.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    ba.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    ba.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    ba.RenderTarget[0].RenderTargetWriteMask =
        D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = FALSE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    D3D11_BUFFER_DESC cd{};
    cd.ByteWidth = 64;
    cd.Usage = D3D11_USAGE_DYNAMIC;
    cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    return SUCCEEDED(dev->CreateSamplerState(&sd, &g.smp)) && SUCCEEDED(dev->CreateBlendState(&bo, &g.blendOff)) &&
           SUCCEEDED(dev->CreateBlendState(&ba, &g.blendAlpha)) && SUCCEEDED(dev->CreateRasterizerState(&rd, &g.rs)) &&
           SUCCEEDED(dev->CreateDepthStencilState(&dd, &g.dss)) && SUCCEEDED(dev->CreateBuffer(&cd, nullptr, &g.cb));
}

bool CreateRing(ID3D11Device* dev, DXGI_FORMAT fmt) {
    const Config& c = Cfg();
    g.capW = static_cast<UINT>(c.capWidth);
    g.capH = static_cast<UINT>(c.capHeight);
    const double slotMb = static_cast<double>(g.capW) * g.capH * BytesPerPixel(fmt) / (1024.0 * 1024.0);
    int want = static_cast<int>(std::ceil(c.maxRewindSec * c.capHz)) + c.capHz;  // 多留 1 秒
    const int byBudget = static_cast<int>(c.vramMb / slotMb);
    if (want > byBudget) want = byBudget;
    if (want > kMaxSlots) want = kMaxSlots;
    for (int n = want; n >= 16; n /= 2) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = g.capW;
        td.Height = g.capH;
        td.MipLevels = 1;
        td.ArraySize = static_cast<UINT>(n);
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &g.ring))) continue;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = fmt;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        sv.Texture2DArray.MipLevels = 1;
        sv.Texture2DArray.ArraySize = static_cast<UINT>(n);
        bool ok = SUCCEEDED(dev->CreateShaderResourceView(g.ring, &sv, &g.ringSrv));
        for (int i = 0; ok && i < n; ++i) {
            D3D11_RENDER_TARGET_VIEW_DESC rv{};
            rv.Format = fmt;
            rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            rv.Texture2DArray.FirstArraySlice = static_cast<UINT>(i);
            rv.Texture2DArray.ArraySize = 1;
            ok = SUCCEEDED(dev->CreateRenderTargetView(g.ring, &rv, &g.slotRtv[i]));
            g.slots = i + 1;
        }
        if (ok) {
            g.slots = n;
            Log("[btd] capture: ring %ux%u x %d (%.0f MB, format %d)", g.capW, g.capH, n, slotMb * n,
                static_cast<int>(fmt));
            return true;
        }
        ReleaseRing();
    }
    Log("[btd] capture: could not allocate the frame ring");
    return false;
}

bool CreateGrab(ID3D11Device* dev, const gfx::Frame& f) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = f.w;
    td.Height = f.h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = f.fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &g.grab))) return false;
    if (FAILED(dev->CreateShaderResourceView(g.grab, nullptr, &g.grabSrv))) {
        SafeRelease(g.grab);
        return false;
    }
    g.bbW = f.w;
    g.bbH = f.h;
    g.bbSamples = f.samples;
    return true;
}

bool EnsureResources(const gfx::Frame& f) {
    if (g.dev != f.dev || g.fmt != f.fmt) {
        if (g.dev) Log("[btd] capture: device or format changed, rebuilding");
        ReleaseAll();
        if (!CreatePipeline(f.dev) || !CreateRing(f.dev, f.fmt)) {
            ReleaseAll();
            return false;
        }
        g.dev = f.dev;
        g.fmt = f.fmt;
    }
    if (g.bbW != f.w || g.bbH != f.h || g.bbSamples != f.samples) {
        ReleaseGrab();
        if (!CreateGrab(f.dev, f)) return false;
    }
    return true;
}

void SetParams(ID3D11DeviceContext* c, const float (&p)[16]) {
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(c->Map(g.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
    std::memcpy(m.pData, p, sizeof p);
    c->Unmap(g.cb, 0);
}

void BindCommon(ID3D11DeviceContext* c) {
    c->IASetInputLayout(nullptr);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(g.vs, nullptr, 0);
    c->GSSetShader(nullptr, nullptr, 0);
    c->HSSetShader(nullptr, nullptr, 0);
    c->DSSetShader(nullptr, nullptr, 0);
    c->RSSetState(g.rs);
    c->OMSetDepthStencilState(g.dss, 0);
    c->PSSetSamplers(0, 1, &g.smp);
    c->PSSetConstantBuffers(0, 1, &g.cb);
}

void Viewport(ID3D11DeviceContext* c, UINT w, UINT h) {
    D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(w), static_cast<float>(h), 0.0f, 1.0f};
    c->RSSetViewports(1, &vp);
}

const SlotInfo& Meta(int i) { return g_meta[(g_head + i) % g.slots]; }
int SlotIndex(int i) { return (g_head + i) % g.slots; }

float EstimateFps();

void CaptureFrame(const gfx::Frame& f, std::uint32_t frame, double now) {
    ID3D11DeviceContext* c = f.ctx;
    if (g.bbSamples > 1) c->ResolveSubresource(g.grab, 0, f.bb, 0, g.fmt);
    else c->CopyResource(g.grab, f.bb);
    // 游戏时间：平时按实际经过的时间；隔着暂停、倒带、读图的空档时，按这期间走了几帧折算
    const double interval = 1000.0 / Cfg().capHz;
    double dt = now - g_lastCapT;
    if (g_gapNext || dt < 0.0 || dt > interval * 2.5) {
        dt = interval;
        if (g_count && g_lastCapFrame != 0xFFFFFFFFu && frame > g_lastCapFrame) {
            dt = (frame - g_lastCapFrame) * 1000.0 / EstimateFps();
            if (dt > interval * 2.5) dt = interval * 2.5;
        }
        g_gapNext = false;
    }
    g_playT += dt;
    int idx;
    if (g_count < g.slots) {
        idx = (g_head + g_count) % g.slots;
        ++g_count;
    } else {
        idx = g_head;  // 满了：覆盖最旧的
        g_head = (g_head + 1) % g.slots;
    }
    g_meta[idx] = SlotInfo{frame, g_playT};

    ID3D11ShaderResourceView* nullSrv = nullptr;
    c->PSSetShaderResources(0, 1, &nullSrv);
    c->OMSetRenderTargets(1, &g.slotRtv[idx], nullptr);
    c->OMSetBlendState(g.blendOff, nullptr, 0xFFFFFFFFu);
    Viewport(c, g.capW, g.capH);
    BindCommon(c);
    c->PSSetShader(g.psDown, nullptr, 0);
    c->PSSetShaderResources(0, 1, &g.grabSrv);
    const float p[16] = {1.0f / static_cast<float>(g.bbW), 1.0f / static_cast<float>(g.bbH)};
    SetParams(c, p);
    c->Draw(3, 0);
    c->PSSetShaderResources(0, 1, &nullSrv);
}

// 丢弃帧号大于 f 的画面（从最新的一端往回删）
void DropAfter(std::uint32_t f) {
    if (!g_count || Meta(g_count - 1).frame <= f) return;
    while (g_count > 0 && Meta(g_count - 1).frame > f) --g_count;
    if (g_count == 0) g_head = 0;
    g_lastCapFrame = g_count ? Meta(g_count - 1).frame : 0xFFFFFFFFu;
    if (g_count) g_playT = Meta(g_count - 1).pt;  // 丢掉的那一段游戏时间也收回来，不留空档
    g_gapNext = true;
}

void ClearSlots() {
    g_count = 0;
    g_head = 0;
    g_lastCapFrame = 0xFFFFFFFFu;
}

// 环形缓冲里 lo、hi 两张夹住 x（按 key 取的值单调递增）
template <class Key>
void Bracket(double x, Key key, int& lo, int& hi, double& t) {
    lo = hi = 0;
    t = 0.0;
    if (g_count == 0) return;
    if (x <= key(Meta(0))) return;
    if (x >= key(Meta(g_count - 1))) {
        lo = hi = g_count - 1;
        return;
    }
    lo = 0;
    hi = g_count - 1;
    while (hi - lo > 1) {
        const int mid = (lo + hi) / 2;
        if (key(Meta(mid)) <= x) lo = mid;
        else hi = mid;
    }
    const double span = key(Meta(hi)) - key(Meta(lo));
    t = span > 0 ? (x - key(Meta(lo))) / span : 0.0;
}
double PtKey(const SlotInfo& s) { return s.pt; }
double FrameKey(const SlotInfo& s) { return static_cast<double>(s.frame); }

double PtOfFrame(std::uint32_t frame) {
    int lo, hi;
    double t;
    Bracket(static_cast<double>(frame), FrameKey, lo, hi, t);
    return Meta(lo).pt + (Meta(hi).pt - Meta(lo).pt) * t;
}
std::uint32_t FrameOfPt(double pt) {
    int lo, hi;
    double t;
    Bracket(pt, PtKey, lo, hi, t);
    const double f = Meta(lo).frame + (static_cast<double>(Meta(hi).frame) - Meta(lo).frame) * t;
    return static_cast<std::uint32_t>(f);  // 向下取整：不晚于画面
}

float EstimateFps() {
    if (g_count >= 8) {
        const SlotInfo& a = Meta(0);
        const SlotInfo& b = Meta(g_count - 1);
        const double dt = b.pt - a.pt;
        if (dt > 500.0 && b.frame > a.frame) {
            const double fps = (b.frame - a.frame) * 1000.0 / dt;
            if (fps > 10.0 && fps < 500.0) return static_cast<float>(fps);
        }
    }
    return 60.0f;
}

void DrawReverse(const gfx::Frame& f, double cursorPt, float alpha, float strength, Style style, double elapsedMs,
                 float rewoundSec) {
    if (g_count == 0) return;
    int ia, ib;
    double t;
    Bracket(cursorPt, PtKey, ia, ib, t);
    ID3D11DeviceContext* c = f.ctx;
    c->OMSetRenderTargets(1, &f.rtv, nullptr);
    c->OMSetBlendState(g.blendAlpha, nullptr, 0xFFFFFFFFu);
    Viewport(c, f.w, f.h);
    BindCommon(c);
    c->PSSetShader(g.psShow, nullptr, 0);
    c->PSSetShaderResources(0, 1, &g.ringSrv);
    const float p[16] = {static_cast<float>(SlotIndex(ia)),
                         static_cast<float>(SlotIndex(ib)),
                         static_cast<float>(t),
                         alpha,
                         static_cast<float>(std::fmod(f.nowMs / 1000.0, 1000.0)),
                         strength,
                         f.hdr ? 1.0f : 0.0f,
                         static_cast<float>(static_cast<int>(style)),
                         static_cast<float>(elapsedMs / 1000.0),
                         static_cast<float>(f.w) / static_cast<float>(f.h ? f.h : 1),
                         rewoundSec,
                         0.0f,
                         static_cast<float>(f.w),
                         static_cast<float>(f.h),
                         1.0f / static_cast<float>(g.capW),
                         1.0f / static_cast<float>(g.capH)};
    SetParams(c, p);
    c->Draw(3, 0);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    c->PSSetShaderResources(0, 1, &nullSrv);
}

void Publish() {
    RewindShared& s = Rw();
    s.ringCount.store(static_cast<std::uint32_t>(g_count), std::memory_order_relaxed);
    s.ringCapacity.store(static_cast<std::uint32_t>(g.slots), std::memory_order_relaxed);
    s.ringOldest.store(g_count ? Meta(0).frame : 0, std::memory_order_relaxed);
}

}  // namespace

RewindVisual CurrentVisual() { return g_visual; }

void FrameRingReset() {
    ReleaseAll();
    g_broken = false;
    g_failStreak = 0;
}

void FrameRingOnPresent(const gfx::Frame& f) {
    RewindShared& s = Rw();
    g_visual = RewindVisual{};
    if (g_broken) return;
    if (!EnsureResources(f)) {
        if (++g_failStreak >= 3) {
            g_broken = true;
            s.captureBroken.store(true, std::memory_order_release);
            Log("[btd] capture: disabled after repeated resource failures");
        }
        return;
    }
    g_failStreak = 0;

    btde::Status st;
    btde::GetStatus(st);
    const Phase ph = CurPhase();
    const double now = f.nowMs;
    const Config& cfg = Cfg();

    // 主线程的指令：清空；回退之后丢弃关键帧之后的画面
    if (s.clearRing.exchange(false, std::memory_order_acq_rel)) ClearSlots();
    if (ph == Phase::Idle || ph == Phase::Resuming || ph == Phase::FadeOut) {
        const std::uint32_t inv = s.invalidateAfter.exchange(0xFFFFFFFFu, std::memory_order_acq_rel);
        if (inv != 0xFFFFFFFFu) DropAfter(inv);
    }
    // 帧号往回走了（别处回退、重新开始录制）：后面的画面作废
    if (ph == Phase::Idle && g_count && st.frame < Meta(g_count - 1).frame) DropAfter(st.frame);

    const bool captureDue = st.recording && !st.paused && Availability() == Avail::Ok &&
                            (ph == Phase::Idle || ph == Phase::FadeOut) &&
                            now - g_lastCapT >= 1000.0 / cfg.capHz - 2.0 && st.frame != g_lastCapFrame;
    if (captureDue) {
        CaptureFrame(f, st.frame, now);
        g_lastCapT = now;
        g_lastCapFrame = st.frame;
    }
    const float fps = EstimateFps();
    s.fpsX100.store(static_cast<std::uint32_t>(fps * 100.0f), std::memory_order_relaxed);

    // 倒放位置（游戏时间）
    const std::uint32_t gen = s.gen.load(std::memory_order_acquire);
    if ((ph == Phase::Reversing || ph == Phase::Intro) && gen != g_seenGen) {  // 开场阶段画面定在最新一张
        g_seenGen = gen;
        g_cursor = g_startPt = g_count ? Meta(g_count - 1).pt : 0.0;
        g_startT = now;
        g_lastDrawT = now;
        s.snapReached.store(false, std::memory_order_relaxed);
        const std::uint32_t sf = g_count ? Meta(g_count - 1).frame : st.frame;
        s.startFrame.store(sf, std::memory_order_release);
        s.cursorFrame.store(sf, std::memory_order_release);
    }
    if (ph == Phase::FadeOut && g_lastPhase != Phase::FadeOut) g_fadeT0 = now;
    g_lastPhase = ph;

    if (g_count && (ph == Phase::Reversing || ph == Phase::Snapping)) {
        double dt = now - g_lastDrawT;
        if (dt < 0) dt = 0;
        if (dt > 100) dt = 100;
        const double step = dt * cfg.reverseSpeed;
        const double oldestPt = Meta(0).pt;
        if (ph == Phase::Reversing) {
            double limit = g_startPt - static_cast<double>(cfg.maxRewindSec) * 1000.0;
            if (limit < oldestPt) limit = oldestPt;
            if (st.keyCount && st.oldestKey != 0xFFFFFFFFu) {
                const double byKey = PtOfFrame(st.oldestKey);
                if (byKey > limit) limit = byKey;
            } else {
                limit = g_startPt;  // 没有关键帧：倒不了
            }
            if (limit > g_startPt) limit = g_startPt;
            g_cursor -= step;
            if (g_cursor < limit) g_cursor = limit;
        } else {
            const std::uint32_t snap = s.snapFrame.load(std::memory_order_acquire);
            double target = snap != 0xFFFFFFFFu ? PtOfFrame(snap) : g_cursor;
            if (target < oldestPt) target = oldestPt;
            if (target > g_cursor) target = g_cursor;  // 不往前走
            g_cursor -= step;
            if (g_cursor <= target) {
                g_cursor = target;
                s.snapReached.store(true, std::memory_order_release);
            }
        }
        s.cursorFrame.store(FrameOfPt(g_cursor), std::memory_order_release);
    }
    g_lastDrawT = now;

    float alpha = 1.0f;
    if (ph == Phase::FadeOut) {
        alpha = 1.0f - static_cast<float>((now - g_fadeT0) / 220.0);
        if (alpha < 0.0f) alpha = 0.0f;
    }
    const Style style = static_cast<Style>(s.style.load(std::memory_order_relaxed));
    if (ph != Phase::Idle && alpha > 0.0f) {
        g_visual.active = true;
        g_visual.alpha = alpha;
        g_visual.phase = ph;
        g_visual.style = style;
        g_visual.elapsedMs = now - g_startT;
        g_visual.rewoundSec = static_cast<float>((g_startPt - g_cursor) / 1000.0);
        if (g_count) DrawReverse(f, g_cursor, alpha, alpha, style, g_visual.elapsedMs, g_visual.rewoundSec);
    }
    Publish();
}

}  // namespace btd
