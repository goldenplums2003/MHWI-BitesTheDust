// 界面（渲染线程）：倒带时右下角的转圈 / 表盘和文字、失败提示、顶部水印。
// 不用 ImGui：形状用像素着色器里的距离场画（圆弧、圆角矩形、圆、线段），文字用 GDI 渲染成纹理（带描边）。
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include "btd_core.h"
#include "gfx.h"

namespace btd {
namespace {

using gfx::SafeRelease;
constexpr float kPi = 3.14159265f;

const char kHlsl[] = R"(
cbuffer C : register(b0) { float4 screen; };  // 宽, 高, 1/宽, 1/高
struct VI {
    float2 pos : POSITION; float2 loc : TEXCOORD0; float4 col : COLOR;
    float4 p : TEXCOORD1; float4 q : TEXCOORD2; float kind : TEXCOORD3;
};
struct VO {
    float4 pos : SV_Position; float2 loc : TEXCOORD0; float4 col : COLOR;
    float4 p : TEXCOORD1; float4 q : TEXCOORD2; nointerpolation float kind : TEXCOORD3;
};
VO vs_main(VI i) {
    VO o;
    o.pos = float4(i.pos.x * screen.z * 2.0 - 1.0, 1.0 - i.pos.y * screen.w * 2.0, 0.0, 1.0);
    o.loc = i.loc; o.col = i.col; o.p = i.p; o.q = i.q; o.kind = i.kind;
    return o;
}
Texture2D tex : register(t0);
SamplerState smp : register(s0);
float Cov(float d) { return saturate(0.5 - d); }
float4 ps_main(VO i) : SV_Target {
    int k = (int)(i.kind + 0.5);
    if (k == 0) {  // 文字：r = 字形覆盖，g = 描边覆盖；col = 字色，q = 描边色
        float2 s = tex.Sample(smp, i.loc).rg;
        float fa = s.r * i.col.a;
        float oa = s.g * i.q.a;
        return float4(i.col.rgb * fa + i.q.rgb * oa * (1.0 - fa), fa + oa * (1.0 - fa));
    }
    float2 x = i.loc;
    float d;
    if (k == 1) {  // 圆角矩形：p.xy 半宽高，p.z 圆角
        float2 qq = abs(x) - i.p.xy + i.p.z;
        d = length(max(qq, 0.0)) + min(max(qq.x, qq.y), 0.0) - i.p.z;
    } else if (k == 2) {  // 圆弧：p.x 半径，p.y 半线宽；q.x 起、q.y 止（12 点钟为 0，逆时针为正，弧度）
        float ang = atan2(-x.x, -x.y);
        if (ang < 0.0) ang += 6.2831853;
        float R = i.p.x, h = i.p.y;
        if (i.q.y - i.q.x >= 6.2831 || (ang >= i.q.x && ang <= i.q.y)) {
            d = abs(length(x) - R) - h;
        } else {
            float2 c0 = float2(-sin(i.q.x), -cos(i.q.x)) * R;
            float2 c1 = float2(-sin(i.q.y), -cos(i.q.y)) * R;
            d = min(length(x - c0), length(x - c1)) - h;
        }
    } else if (k == 3) {  // 实心圆：p.x 半径
        d = length(x) - i.p.x;
    } else {  // 线段（两端圆头）：q.xy → q.zw，p.x 半线宽
        float2 pa = x - i.q.xy, ba = i.q.zw - i.q.xy;
        float hh = saturate(dot(pa, ba) / max(dot(ba, ba), 1e-4));
        d = length(pa - ba * hh) - i.p.x;
    }
    float a = Cov(d) * i.col.a;
    return float4(i.col.rgb * a, a);
}
)";

struct Vtx {
    float x, y;
    float lu, lv;
    float col[4];
    float p[4];
    float q[4];
    float kind;
};
constexpr int kMaxVerts = 6 * 512;

struct Rgba {
    float r, g, b, a;
};
Rgba Mul(Rgba c, float k) { return Rgba{c.r, c.g, c.b, c.a * k}; }

// ---- 文字纹理 ----
struct TextTex {
    wchar_t text[96] = {};
    int em = 0;
    int lang = 0;
    float outline = 0.0f;  // > 0：描边半径；< 0：柔和阴影（模糊半径），像游戏自己的界面文字
    int weight = FW_BOLD;
    ID3D11ShaderResourceView* srv = nullptr;
    int w = 0, h = 0;
    int inkL = 0, inkT = 0, inkR = 0, inkB = 0;  // 字形实际覆盖的范围（纹理像素）
    std::uint64_t used = 0;
};
constexpr int kTextCache = 12;

struct Cmd {
    ID3D11ShaderResourceView* srv;
    int first, count;
};

struct Hud {
    ID3D11Device* dev = nullptr;
    bool broken = false;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11InputLayout* layout = nullptr;
    ID3D11Buffer* vb = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11BlendState* blend = nullptr;
    ID3D11RasterizerState* rs = nullptr;
    ID3D11DepthStencilState* dss = nullptr;
    ID3D11SamplerState* smp = nullptr;
    TextTex text[kTextCache];
    std::uint64_t useClock = 0;
    Vtx verts[kMaxVerts];
    int nv = 0;
    Cmd cmds[64];
    int nc = 0;
};
Hud h;

void ReleaseText() {
    for (TextTex& t : h.text) {
        SafeRelease(t.srv);
        t = TextTex{};
    }
}

void ReleaseAll() {
    ReleaseText();
    SafeRelease(h.vs);
    SafeRelease(h.ps);
    SafeRelease(h.layout);
    SafeRelease(h.vb);
    SafeRelease(h.cb);
    SafeRelease(h.blend);
    SafeRelease(h.rs);
    SafeRelease(h.dss);
    SafeRelease(h.smp);
    h.dev = nullptr;
}

bool CreatePipeline(ID3D11Device* dev) {
    ID3DBlob* vsb = gfx::Compile(kHlsl, sizeof kHlsl - 1, "vs_main", "vs_4_0");
    ID3DBlob* psb = gfx::Compile(kHlsl, sizeof kHlsl - 1, "ps_main", "ps_4_0");
    bool ok = vsb && psb;
    if (ok) {
        const D3D11_INPUT_ELEMENT_DESC el[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 48, D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 3, DXGI_FORMAT_R32_FLOAT, 0, 64, D3D11_INPUT_PER_VERTEX_DATA, 0},
        };
        ok = SUCCEEDED(dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &h.vs)) &&
             SUCCEEDED(dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &h.ps)) &&
             SUCCEEDED(dev->CreateInputLayout(el, 6, vsb->GetBufferPointer(), vsb->GetBufferSize(), &h.layout));
    }
    SafeRelease(vsb);
    SafeRelease(psb);
    if (!ok) return false;

    D3D11_BUFFER_DESC vd{};
    vd.ByteWidth = sizeof(Vtx) * kMaxVerts;
    vd.Usage = D3D11_USAGE_DYNAMIC;
    vd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    vd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    D3D11_BUFFER_DESC cd{};
    cd.ByteWidth = 16;
    cd.Usage = D3D11_USAGE_DYNAMIC;
    cd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;  // 着色器输出预乘好的颜色
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask =
        D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    D3D11_DEPTH_STENCIL_DESC dd{};
    dd.DepthEnable = FALSE;
    dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    return SUCCEEDED(dev->CreateBuffer(&vd, nullptr, &h.vb)) && SUCCEEDED(dev->CreateBuffer(&cd, nullptr, &h.cb)) &&
           SUCCEEDED(dev->CreateBlendState(&bd, &h.blend)) && SUCCEEDED(dev->CreateRasterizerState(&rd, &h.rs)) &&
           SUCCEEDED(dev->CreateDepthStencilState(&dd, &h.dss)) && SUCCEEDED(dev->CreateSamplerState(&sd, &h.smp));
}

// ---- 字体 ----
const wchar_t* const kFaces[3][3] = {
    {L"Microsoft YaHei UI", L"Microsoft YaHei", L"SimHei"},
    {L"Segoe UI", L"Arial", L"Microsoft YaHei UI"},
    {L"Yu Gothic UI", L"Meiryo UI", L"Microsoft YaHei UI"},
};

HFONT MakeFont(HDC dc, int lang, int em, int weight) {
    for (const wchar_t* face : kFaces[lang]) {
        HFONT f = CreateFontW(-em, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                              CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
        if (!f) continue;
        HGDIOBJ old = SelectObject(dc, f);
        wchar_t got[LF_FACESIZE] = {};
        GetTextFaceW(dc, LF_FACESIZE, got);
        SelectObject(dc, old);
        if (_wcsicmp(got, face) == 0) return f;
        DeleteObject(f);
    }
    return CreateFontW(-em, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                       ANTIALIASED_QUALITY, DEFAULT_PITCH, nullptr);
}

// GDI 把字画成灰度，再算一圈描边（按距离平滑的膨胀）或往右下偏一点的模糊阴影，存成 R8G8 纹理
bool Rasterize(TextTex& t, ID3D11Device* dev) {
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return false;
    HFONT font = MakeFont(dc, t.lang, t.em, t.weight);
    HGDIOBJ oldFont = SelectObject(dc, font);
    const int len = static_cast<int>(std::wcslen(t.text));
    SIZE sz{};
    GetTextExtentPoint32W(dc, t.text, len, &sz);
    const bool soft = t.outline < 0.0f;
    const float sigma = soft ? -t.outline : 0.0f;
    const int off = soft ? (t.em >= 21 ? 2 : 1) : 0;
    const int pad = static_cast<int>(std::ceil(soft ? sigma * 2.5f + off : t.outline)) + 2;
    const int W = sz.cx + pad * 2, H = sz.cy + pad * 2;
    bool ok = false;
    if (W > 0 && H > 0 && W <= 4096 && H <= 1024) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bmp && bits) {
            HGDIOBJ oldBmp = SelectObject(dc, bmp);
            std::memset(bits, 0, static_cast<size_t>(W) * H * 4);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            TextOutW(dc, pad, pad, t.text, len);
            GdiFlush();
            const std::uint8_t* px = static_cast<const std::uint8_t*>(bits);
            std::uint8_t* cov = new std::uint8_t[static_cast<size_t>(W) * H];
            std::uint8_t* rg = new std::uint8_t[static_cast<size_t>(W) * H * 2];
            t.inkL = W;
            t.inkT = H;
            t.inkR = t.inkB = 0;
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    const std::uint8_t* p = px + (static_cast<size_t>(y) * W + x) * 4;
                    const std::uint8_t c = static_cast<std::uint8_t>((p[0] + p[1] * 2 + p[2]) / 4);
                    cov[y * W + x] = c;
                    if (c > 40) {
                        if (x < t.inkL) t.inkL = x;
                        if (x + 1 > t.inkR) t.inkR = x + 1;
                        if (y < t.inkT) t.inkT = y;
                        if (y + 1 > t.inkB) t.inkB = y + 1;
                    }
                }
            if (t.inkR <= t.inkL) {  // 全是空格
                t.inkL = pad;
                t.inkR = W - pad;
                t.inkT = pad;
                t.inkB = H - pad;
            }
            const float r = t.outline;
            const int ri = soft ? 0 : static_cast<int>(std::ceil(r));
            if (soft) {
                // 两遍一维高斯；阴影整体往右下偏 off 像素
                int R = static_cast<int>(std::ceil(sigma * 2.5f));
                if (R > 31) R = 31;
                float k[32];
                float sum = 0.0f;
                for (int i = 0; i <= R && i < 32; ++i) {
                    k[i] = std::exp(-0.5f * i * i / (sigma * sigma));
                    sum += i ? 2.0f * k[i] : k[i];
                }
                for (int i = 0; i <= R && i < 32; ++i) k[i] /= sum;
                float* tmp = new float[static_cast<size_t>(W) * H];
                for (int y = 0; y < H; ++y)
                    for (int x = 0; x < W; ++x) {
                        float acc = 0.0f;
                        for (int d = -R; d <= R; ++d) {
                            const int sx = x + d - off, sy = y - off;
                            if (sx < 0 || sx >= W || sy < 0 || sy >= H) continue;
                            acc += cov[sy * W + sx] * k[d < 0 ? -d : d];
                        }
                        tmp[y * W + x] = acc;
                    }
                for (int y = 0; y < H; ++y)
                    for (int x = 0; x < W; ++x) {
                        float acc = 0.0f;
                        for (int d = -R; d <= R; ++d) {
                            const int sy = y + d;
                            if (sy < 0 || sy >= H) continue;
                            acc += tmp[sy * W + x] * k[d < 0 ? -d : d];
                        }
                        const float v = acc * 2.2f;
                        rg[(y * W + x) * 2] = cov[y * W + x];
                        rg[(y * W + x) * 2 + 1] = static_cast<std::uint8_t>(v > 255.0f ? 255.0f : v);
                    }
                delete[] tmp;
            }
            for (int y = 0; y < H && !soft; ++y)
                for (int x = 0; x < W; ++x) {
                    float best = 0.0f;
                    for (int dy = -ri; dy <= ri; ++dy) {
                        const int yy = y + dy;
                        if (yy < 0 || yy >= H) continue;
                        for (int dx = -ri; dx <= ri; ++dx) {
                            const int xx = x + dx;
                            if (xx < 0 || xx >= W) continue;
                            float wgt = r + 0.5f - std::sqrt(static_cast<float>(dx * dx + dy * dy));
                            if (wgt <= 0.0f) continue;
                            if (wgt > 1.0f) wgt = 1.0f;
                            const float v = cov[yy * W + xx] * wgt;
                            if (v > best) best = v;
                        }
                    }
                    rg[(y * W + x) * 2] = cov[y * W + x];
                    rg[(y * W + x) * 2 + 1] = static_cast<std::uint8_t>(best);
                }
            D3D11_TEXTURE2D_DESC td{};
            td.Width = static_cast<UINT>(W);
            td.Height = static_cast<UINT>(H);
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_IMMUTABLE;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{rg, static_cast<UINT>(W * 2), 0};
            ID3D11Texture2D* tex = nullptr;
            if (SUCCEEDED(dev->CreateTexture2D(&td, &init, &tex)) && tex) {
                ok = SUCCEEDED(dev->CreateShaderResourceView(tex, nullptr, &t.srv));
                tex->Release();
            }
            t.w = W;
            t.h = H;
            delete[] cov;
            delete[] rg;
            SelectObject(dc, oldBmp);
        }
        if (bmp) DeleteObject(bmp);
    }
    SelectObject(dc, oldFont);
    DeleteObject(font);
    DeleteDC(dc);
    return ok;
}

const TextTex* GetText(const char* utf8, int em, float outline, int weight = FW_BOLD) {
    wchar_t w[96];
    if (!MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w, 96)) return nullptr;
    const int lang = Lang();
    ++h.useClock;
    TextTex* victim = &h.text[0];
    for (TextTex& t : h.text) {
        if (t.srv && t.em == em && t.lang == lang && t.outline == outline && t.weight == weight &&
            std::wcscmp(t.text, w) == 0) {
            t.used = h.useClock;
            return &t;
        }
        if (!t.srv || t.used < victim->used) victim = &t;
    }
    SafeRelease(victim->srv);
    *victim = TextTex{};
    std::wcscpy(victim->text, w);
    victim->em = em;
    victim->lang = lang;
    victim->outline = outline;
    victim->weight = weight;
    victim->used = h.useClock;
    if (!Rasterize(*victim, h.dev)) {
        SafeRelease(victim->srv);
        *victim = TextTex{};
        return nullptr;
    }
    return victim;
}

// ---- 批量绘制 ----
void Push(ID3D11ShaderResourceView* srv, const Vtx (&q)[4]) {
    if (h.nv + 6 > kMaxVerts) return;
    if (h.nc == 0 || h.cmds[h.nc - 1].srv != srv) {
        if (h.nc >= 64) return;
        h.cmds[h.nc++] = Cmd{srv, h.nv, 0};
    }
    static const int kIdx[6] = {0, 1, 2, 2, 1, 3};
    for (int i : kIdx) h.verts[h.nv++] = q[i];
    h.cmds[h.nc - 1].count += 6;
}

// 形状：以 (cx, cy) 为中心、半宽高 (hw, hh) 的方块，local = 相对中心的像素
void Shape(int kind, float cx, float cy, float hw, float hh, Rgba c, const float (&p)[4], const float (&q)[4]) {
    hw += 1.5f;
    hh += 1.5f;
    Vtx v[4];
    const float xs[2] = {-hw, hw}, ys[2] = {-hh, hh};
    for (int i = 0; i < 4; ++i) {
        Vtx& o = v[i];
        o.x = cx + xs[i & 1];
        o.y = cy + ys[i >> 1];
        o.lu = xs[i & 1];
        o.lv = ys[i >> 1];
        o.col[0] = c.r, o.col[1] = c.g, o.col[2] = c.b, o.col[3] = c.a;
        std::memcpy(o.p, p, sizeof o.p);
        std::memcpy(o.q, q, sizeof o.q);
        o.kind = static_cast<float>(kind);
    }
    Push(nullptr, v);
}

void RoundRect(float x0, float y0, float x1, float y1, float radius, Rgba c) {
    const float hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;
    Shape(1, x0 + hw, y0 + hh, hw, hh, c, {hw, hh, radius, 0}, {0, 0, 0, 0});
}
void Arc(float cx, float cy, float r, float thick, float a0, float a1, Rgba c) {
    const float e = r + thick * 0.5f;
    Shape(2, cx, cy, e, e, c, {r, thick * 0.5f, 0, 0}, {a0, a1, 0, 0});
}
void Disc(float cx, float cy, float r, Rgba c) { Shape(3, cx, cy, r, r, c, {r, 0, 0, 0}, {0, 0, 0, 0}); }
void Line(float x0, float y0, float x1, float y1, float thick, Rgba c) {
    const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
    const float hw = std::fabs(x1 - x0) * 0.5f + thick, hh = std::fabs(y1 - y0) * 0.5f + thick;
    Shape(4, cx, cy, hw, hh, c, {thick * 0.5f, 0, 0, 0}, {x0 - cx, y0 - cy, x1 - cx, y1 - cy});
}

enum Align { kLeft = 0, kCenter = 1, kRight = 2 };
// 按字形实际覆盖范围对齐：x 是左 / 中 / 右边，cy 是字形垂直中心。返回字形宽度
float Text(const char* utf8, float x, float cy, int em, Align align, Rgba fill, Rgba outline, float outlinePx,
           int weight = FW_BOLD) {
    const TextTex* t = GetText(utf8, em, outlinePx, weight);
    if (!t) return 0.0f;
    const float inkW = static_cast<float>(t->inkR - t->inkL);
    float left = align == kLeft ? x : align == kCenter ? x - inkW * 0.5f : x - inkW;
    left = std::floor(left + 0.5f);
    const float top = std::floor(cy - (t->inkT + t->inkB) * 0.5f + 0.5f);
    const float ox = left - static_cast<float>(t->inkL);
    Vtx v[4];
    for (int i = 0; i < 4; ++i) {
        Vtx& o = v[i];
        const int u = i & 1, w = i >> 1;
        o.x = ox + static_cast<float>(u ? t->w : 0);
        o.y = top + static_cast<float>(w ? t->h : 0);
        o.lu = static_cast<float>(u);
        o.lv = static_cast<float>(w);
        o.col[0] = fill.r, o.col[1] = fill.g, o.col[2] = fill.b, o.col[3] = fill.a;
        std::memset(o.p, 0, sizeof o.p);
        o.q[0] = outline.r, o.q[1] = outline.g, o.q[2] = outline.b, o.q[3] = outline.a;
        o.kind = 0.0f;
    }
    Push(t->srv, v);
    return inkW;
}

void Flush(const gfx::Frame& f) {
    if (!h.nv) return;
    ID3D11DeviceContext* c = f.ctx;
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(c->Map(h.vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        std::memcpy(m.pData, h.verts, sizeof(Vtx) * h.nv);
        c->Unmap(h.vb, 0);
    }
    if (SUCCEEDED(c->Map(h.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        const float s[4] = {static_cast<float>(f.w), static_cast<float>(f.h), 1.0f / f.w, 1.0f / f.h};
        std::memcpy(m.pData, s, sizeof s);
        c->Unmap(h.cb, 0);
    }
    const UINT stride = sizeof(Vtx), offset = 0;
    c->OMSetRenderTargets(1, &f.rtv, nullptr);
    c->OMSetBlendState(h.blend, nullptr, 0xFFFFFFFFu);
    c->OMSetDepthStencilState(h.dss, 0);
    const D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(f.w), static_cast<float>(f.h), 0.0f, 1.0f};
    c->RSSetViewports(1, &vp);
    c->RSSetState(h.rs);
    c->IASetInputLayout(h.layout);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->IASetVertexBuffers(0, 1, &h.vb, &stride, &offset);
    c->VSSetShader(h.vs, nullptr, 0);
    c->VSSetConstantBuffers(0, 1, &h.cb);
    c->GSSetShader(nullptr, nullptr, 0);
    c->HSSetShader(nullptr, nullptr, 0);
    c->DSSetShader(nullptr, nullptr, 0);
    c->PSSetShader(h.ps, nullptr, 0);
    c->PSSetSamplers(0, 1, &h.smp);
    for (int i = 0; i < h.nc; ++i) {
        c->PSSetShaderResources(0, 1, &h.cmds[i].srv);
        c->Draw(static_cast<UINT>(h.cmds[i].count), static_cast<UINT>(h.cmds[i].first));
    }
    ID3D11ShaderResourceView* nullSrv = nullptr;
    c->PSSetShaderResources(0, 1, &nullSrv);
}

// ---- 界面内容 ----
float Smooth(float x) {
    x = x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x;
    return x * x * (3.0f - 2.0f * x);
}

// 地平线式转圈：从 12 点钟逆时针，先伸长再收成一个点，2 秒一圈
void Spinner(float cx, float cy, float r, float th, double tMs, Rgba c) {
    const float u = static_cast<float>(std::fmod(tMs / 2000.0, 1.0));
    const float a1 = Smooth(u / 0.45f) * 2.0f * kPi;
    const float a0 = Smooth((u - 0.15f) / 0.45f) * 2.0f * kPi;
    if (a1 - a0 < 0.04f) {
        Disc(cx - r * std::sin(a1), cy - r * std::cos(a1), th * 0.5f, c);
        return;
    }
    Arc(cx, cy, r, th, a0, a1, c);
}

// 男人领域：表盘，秒针按倒回的秒数逆时针走（每秒 6 度）
void Dial(float cx, float cy, float R, float s, float rewoundSec, Rgba face, Rgba ink, Rgba hand) {
    Disc(cx, cy, R, face);
    Arc(cx, cy, R - 1.5f * s, 2.6f * s, 0.0f, 2.0f * kPi, ink);
    for (int i = 0; i < 12; ++i) {
        const float a = i * kPi / 6.0f;
        const bool major = i % 3 == 0;
        const float r0 = R * (major ? 0.64f : 0.72f), r1 = R * 0.84f;
        Line(cx + r0 * std::sin(a), cy - r0 * std::cos(a), cx + r1 * std::sin(a), cy - r1 * std::cos(a),
             (major ? 2.4f : 1.4f) * s, ink);
    }
    const float am = -kPi / 3.0f;  // 分针停在 10 点
    Line(cx, cy, cx + R * 0.48f * std::sin(am), cy - R * 0.48f * std::cos(am), 3.0f * s, ink);
    const float as = -rewoundSec * kPi / 30.0f;  // 逆时针
    Line(cx - R * 0.16f * std::sin(as), cy + R * 0.16f * std::cos(as), cx + R * 0.80f * std::sin(as),
         cy - R * 0.80f * std::cos(as), 1.6f * s, hand);
    Disc(cx, cy, 2.6f * s, hand);
}

int Em(float px) { return static_cast<int>(px + 0.5f); }

void DrawRewind(const gfx::Frame& f, const RewindVisual& v) {
    const float s = f.scale;
    const float right = f.w - 64.0f * s, cy = f.h - 200.0f * s;
    const float a = v.alpha;
    const bool en = Lang() == 1;
    const int em = Em((en ? 34.0f : 28.0f) * s);
    const char* label = Pick(txt::kRewinding);
    switch (v.style) {
        case Style::BitesTheDust: {
            const Rgba pink{1.0f, 0.62f, 0.90f, a}, glow{0.16f, 0.0f, 0.20f, 0.9f * a};
            const float r = 16.0f * s, th = 7.0f * s, cx = right - r - th * 0.5f;
            Spinner(cx, cy, r, th, v.elapsedMs, pink);
            Text(label, cx - r - th * 0.5f - 20.0f * s, cy, em, kRight, pink, glow, 2.8f * s);
            break;
        }
        case Style::Mandom: {
            const Rgba ink{0.09f, 0.07f, 0.06f, a}, paper{0.95f, 0.91f, 0.80f, a};
            const Rgba face{0.95f, 0.91f, 0.80f, 0.92f * a}, red{0.78f, 0.10f, 0.08f, a};
            const float R = 24.0f * s, cx = right - R;
            Dial(cx, cy, R, s, v.rewoundSec, face, ink, red);
            Text(label, cx - R - 18.0f * s, cy, em, kRight, ink, Mul(paper, 0.95f), 2.4f * s);
            break;
        }
        default: {  // 默认、原画面：白色
            const Rgba white{1.0f, 1.0f, 1.0f, a}, shade{0.0f, 0.0f, 0.0f, 0.45f * a};
            const float r = 16.0f * s, th = 7.0f * s, cx = right - r - th * 0.5f;
            Spinner(cx, cy, r, th, v.elapsedMs, white);
            Text(label, cx - r - th * 0.5f - 20.0f * s, cy, em, kRight, white, shade, 2.0f * s);
            break;
        }
    }
}

void DrawFail(const gfx::Frame& f) {
    const float s = f.scale;
    const float right = f.w - 64.0f * s, cy = f.h - 200.0f * s;
    const char* msg = Pick(Rw().failKind.load(std::memory_order_relaxed) == 1 ? txt::kNoFrames : txt::kRewindFailed);
    const TextTex* t = GetText(msg, Em(17.0f * s), 0.0f);
    if (!t) return;
    const float tw = static_cast<float>(t->inkR - t->inkL);
    const float padX = 16.0f * s, hh = 18.0f * s;
    RoundRect(right - tw - padX * 2.0f, cy - hh, right, cy + hh, 6.0f * s, Rgba{24 / 255.0f, 16 / 255.0f, 30 / 255.0f, 0.66f});
    Text(msg, right - padX, cy, Em(17.0f * s), kRight, Rgba{1, 1, 1, 0.95f}, Rgba{0, 0, 0, 0}, 0.0f);
}

// 切换样式后的提示：右下角倒带界面的位置，显示这个样式的图标和名字
void DrawStyleToast(const gfx::Frame& f, Style st, float a) {
    const float s = f.scale;
    const float right = f.w - 64.0f * s, cy = f.h - 200.0f * s;
    const int em = Em(24.0f * s);
    const int si = static_cast<int>(st);
    const char* label = Pick(txt::kStyleNames[si >= 0 && si < kStyleCount ? si : 0]);
    const float a0 = 0.35f * kPi, a1 = 2.0f * kPi;  // 静止的圆弧：转圈图标停在伸长的时候
    switch (st) {
        case Style::BitesTheDust: {
            const Rgba pink{1.0f, 0.62f, 0.90f, a}, glow{0.16f, 0.0f, 0.20f, 0.9f * a};
            const float r = 14.0f * s, th = 6.0f * s, cx = right - r - th * 0.5f;
            Arc(cx, cy, r, th, a0, a1, pink);
            Text(label, cx - r - th * 0.5f - 18.0f * s, cy, em, kRight, pink, glow, 2.6f * s);
            break;
        }
        case Style::Mandom: {
            const Rgba ink{0.09f, 0.07f, 0.06f, a}, paper{0.95f, 0.91f, 0.80f, a};
            const Rgba face{0.95f, 0.91f, 0.80f, 0.92f * a}, red{0.78f, 0.10f, 0.08f, a};
            const float R = 21.0f * s, cx = right - R;
            Dial(cx, cy, R, s, 0.0f, face, ink, red);
            Text(label, cx - R - 16.0f * s, cy, em, kRight, ink, Mul(paper, 0.95f), 2.2f * s);
            break;
        }
        default: {
            const Rgba white{1.0f, 1.0f, 1.0f, a}, shade{0.0f, 0.0f, 0.0f, 0.45f * a};
            const float r = 14.0f * s, th = 6.0f * s, cx = right - r - th * 0.5f;
            if (st == Style::Plain) Arc(cx, cy, r, th * 0.45f, 0.0f, 2.0f * kPi, white);  // 原画面：细圆环
            else Arc(cx, cy, r, th, a0, a1, white);
            Text(label, cx - r - th * 0.5f - 18.0f * s, cy, em, kRight, white, shade, 2.0f * s);
            break;
        }
    }
}

// 水印：只要模组加载了就一直显示，没有开关。做成游戏界面文字的样子：细字、暖白、柔和阴影，
// 前面一个小的倒带符号（逆时针圆弧加箭头）。回退过才显示次数
Rgba Lerp(Rgba a, Rgba b, float k) {
    return Rgba{a.r + (b.r - a.r) * k, a.g + (b.g - a.g) * k, a.b + (b.b - a.b) * k, a.a + (b.a - a.a) * k};
}

bool DrawWatermark(const gfx::Frame& f, const RewindVisual& v) {
    const float s = f.scale;
    char line[192];
    int n = std::snprintf(line, sizeof line, "%s %s", Pick(txt::kName), kVersion);
    const Avail av = Availability();
    const char* why = nullptr;
    switch (av) {
        case Avail::Off: why = Pick(txt::kOff); break;
        case Avail::Online: why = Pick(txt::kOnline); break;
        case Avail::Conflict: why = Pick(txt::kConflict); break;
        case Avail::NoBoot: why = Pick(txt::kNoBoot); break;
        case Avail::Dx12: why = Pick(txt::kDx12); break;
        default: break;
    }
    if (why && n > 0 && n < static_cast<int>(sizeof line)) n += std::snprintf(line + n, sizeof line - n, "  ·  %s", why);
    const std::uint32_t count = Rw().rewindCount.load(std::memory_order_relaxed);
    if (count && Rw().inQuest.load(std::memory_order_relaxed) && n > 0 && n < static_cast<int>(sizeof line)) {
        n += std::snprintf(line + n, sizeof line - n, "  ·  ");
        if (n < static_cast<int>(sizeof line)) std::snprintf(line + n, sizeof line - n, Pick(txt::kRewinds), count);
    }
    const int em = Em(14.0f * s);
    const float soft = -1.5f * s;
    const TextTex* t = GetText(line, em, soft, FW_NORMAL);
    if (!t) return false;
    const float tw = static_cast<float>(t->inkR - t->inkL);
    const float r = 5.2f * s, th = 1.6f * s, gap = 8.0f * s;
    const float total = r * 2.0f + th + gap + tw;
    const float left = std::floor(f.w * 0.5f - total * 0.5f);
    const float cy = 9.0f * s + em * 0.5f;
    const float gx = left + r + th * 0.5f;
    // 符号 ↺：从 10 点钟逆时针绕一圈到 12 点钟，箭头在顶上朝左
    const float a0 = 0.40f * kPi, a1 = 1.95f * kPi;
    Rgba gold{0.90f, 0.78f, 0.54f, 0.72f}, shadow{0.0f, 0.0f, 0.0f, 0.32f};
    Rgba fill{0.95f, 0.92f, 0.85f, 0.66f}, halo{0.0f, 0.0f, 0.0f, 0.55f};
    // 男人领域倒带时画面是白纸黑墨：水印跟着换成墨色字、纸色阴影
    if (v.active && v.style == Style::Mandom) {
        const float k = v.alpha;
        const Rgba ink{0.09f, 0.07f, 0.06f, 0.82f}, paper{0.95f, 0.91f, 0.80f, 0.90f};
        gold = Lerp(gold, Rgba{0.70f, 0.10f, 0.08f, 0.85f}, k);
        shadow = Lerp(shadow, Rgba{paper.r, paper.g, paper.b, 0.55f}, k);
        fill = Lerp(fill, ink, k);
        halo = Lerp(halo, paper, k);
    }
    const float tipX = gx - r * std::sin(a1), tipY = cy - r * std::cos(a1);
    const float tx = -std::cos(a1), ty = std::sin(a1);  // 逆时针的切线方向
    const float hl = 3.6f * s;
    float hx[2], hy[2];
    for (int i = 0; i < 2; ++i) {
        const float ang = (i ? 0.75f : -0.75f) + kPi;  // 从箭尖往回张开
        const float c = std::cos(ang), sn = std::sin(ang);
        hx[i] = tipX + hl * (tx * c - ty * sn);
        hy[i] = tipY + hl * (tx * sn + ty * c);
    }
    const float o = 1.0f * s;
    Arc(gx + o, cy + o, r, th + 1.2f * s, a0, a1, shadow);
    for (int i = 0; i < 2; ++i) Line(tipX + o, tipY + o, hx[i] + o, hy[i] + o, th + 1.2f * s, shadow);
    Arc(gx, cy, r, th, a0, a1, gold);
    for (int i = 0; i < 2; ++i) Line(tipX, tipY, hx[i], hy[i], th, gold);
    return Text(line, left + r * 2.0f + th + gap, cy, em, kLeft, fill, halo, soft, FW_NORMAL) > 0.0f;
}

// 男人领域：表针每过一整秒响一下
int g_lastTick = 0;
std::uint32_t g_tickGen = 0;

}  // namespace

void HudReset() {
    ReleaseAll();
    h.broken = false;
}

void HudOnPresent(const gfx::Frame& f) {
    if (h.broken) return;
    if (h.dev != f.dev) {
        ReleaseAll();
        if (!CreatePipeline(f.dev)) {
            ReleaseAll();
            h.broken = true;
            Log("[btd] hud: pipeline creation failed; watermark unavailable");
            return;
        }
        h.dev = f.dev;
    }
    h.nv = h.nc = 0;
    const RewindVisual v = CurrentVisual();
    if (v.active) {
        if (v.phase != Phase::Intro) DrawRewind(f, v);  // 开场视频期间不画倒带界面
        if (v.style == Style::Mandom && (v.phase == Phase::Reversing || v.phase == Phase::Snapping)) {
            const std::uint32_t gen = Rw().gen.load(std::memory_order_relaxed);
            if (gen != g_tickGen) {
                g_tickGen = gen;
                g_lastTick = 0;
            }
            const int whole = static_cast<int>(v.rewoundSec);
            if (whole > g_lastTick) {
                g_lastTick = whole;
                SfxMandomTick();
            }
        }
    } else if (NowMs() < Rw().toastUntilMs.load(std::memory_order_acquire)) {
        const double left = static_cast<double>(Rw().toastUntilMs.load(std::memory_order_relaxed)) - NowMs();
        const double shown = 1600.0 - left;
        float a = static_cast<float>(left / 400.0);
        if (shown < 120.0) a = static_cast<float>(shown / 120.0);
        DrawStyleToast(f, static_cast<Style>(Rw().toastStyle.load(std::memory_order_relaxed)), a > 1.0f ? 1.0f : a);
    } else if (NowMs() < Rw().failUntilMs.load(std::memory_order_acquire)) {
        DrawFail(f);
    }
    const bool marked = DrawWatermark(f, v);
    Flush(f);
    // 水印画出来了才算渲染正常；画不出来就不让倒带（session.cpp 据此判断）
    if (marked && h.nv) Rw().lastPresentMs.store(NowMs(), std::memory_order_relaxed);
}

}  // namespace btd
