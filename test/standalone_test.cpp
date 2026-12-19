// 独立版离线测试：假引擎 + 真 D3D11 设备，跑整条倒带流程，检查倍速、热键、联机停用，存几张截图
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#include "btd_core.h"
#include "media.h"
#include "safe_probe.h"
#include "btd_engine.h"
#include "fake_engine.h"
#include "gfx.h"

namespace btd {
void CoreInit(HMODULE self, std::uintptr_t exeBase);
void TestSetClock(double ms);
void TestSetWorld(bool inQuest, bool playing, bool multiplayer, std::uint32_t questId);
void SfxTestDump(const wchar_t* dir);
}  // namespace btd
extern "C" void BtdTest_SetKeys(std::uint32_t keys);
extern "C" int BtdTest_ClipStats(const wchar_t* path);

using namespace btd;

int g_fails = 0;
void Check(bool ok, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::printf("  [%s] %s\n", ok ? "通过" : "失败", buf);
    if (!ok) ++g_fails;
}

// ---- PNG（不压缩）----
std::uint32_t Crc(const std::uint8_t* p, size_t n, std::uint32_t c = 0xFFFFFFFFu) {
    static std::uint32_t t[256];
    if (!t[1])
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t x = i;
            for (int k = 0; k < 8; ++k) x = (x & 1) ? 0xEDB88320u ^ (x >> 1) : x >> 1;
            t[i] = x;
        }
    for (size_t i = 0; i < n; ++i) c = t[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c;
}
void Be32(std::vector<std::uint8_t>& v, std::uint32_t x) {
    for (int i = 3; i >= 0; --i) v.push_back(static_cast<std::uint8_t>(x >> (i * 8)));
}
void Chunk(std::vector<std::uint8_t>& out, const char* type, const std::vector<std::uint8_t>& data) {
    Be32(out, static_cast<std::uint32_t>(data.size()));
    std::vector<std::uint8_t> td(type, type + 4);
    td.insert(td.end(), data.begin(), data.end());
    out.insert(out.end(), td.begin(), td.end());
    Be32(out, Crc(td.data(), td.size()) ^ 0xFFFFFFFFu);
}
void SavePng(const char* path, int w, int h, const std::vector<std::uint8_t>& rgb) {
    std::vector<std::uint8_t> raw;
    raw.reserve(static_cast<size_t>(h) * (w * 3 + 1));
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb.begin() + static_cast<size_t>(y) * w * 3, rgb.begin() + static_cast<size_t>(y + 1) * w * 3);
    }
    std::vector<std::uint8_t> z = {0x78, 0x01};
    std::uint32_t a = 1, b = 0;
    for (std::uint8_t c : raw) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    for (size_t off = 0; off < raw.size() || off == 0;) {
        const size_t n = raw.size() - off > 65535 ? 65535 : raw.size() - off;
        z.push_back(off + n >= raw.size() ? 1 : 0);
        z.push_back(n & 0xFF);
        z.push_back(n >> 8);
        z.push_back(~n & 0xFF);
        z.push_back((~n >> 8) & 0xFF);
        z.insert(z.end(), raw.begin() + off, raw.begin() + off + n);
        off += n;
        if (n == 0) break;
    }
    Be32(z, (b << 16) | a);
    std::vector<std::uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<std::uint8_t> ihdr;
    Be32(ihdr, w);
    Be32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    Chunk(png, "IHDR", ihdr);
    Chunk(png, "IDAT", z);
    Chunk(png, "IEND", {});
    FILE* f = std::fopen(path, "wb");
    if (!f) return;
    std::fwrite(png.data(), 1, png.size(), f);
    std::fclose(f);
}

// ---- D3D ----
constexpr int W = 1920, H = 1080;
ID3D11Device* g_dev = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
ID3D11Texture2D* g_bb = nullptr;
ID3D11Texture2D* g_base = nullptr;
ID3D11Texture2D* g_stage = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;
double g_clock = 100000.0;
std::vector<std::uint8_t> g_pix;  // 回读的 BGRA

bool InitD3D() {
    const D3D_DRIVER_TYPE types[] = {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP};
    for (D3D_DRIVER_TYPE t : types)
        if (SUCCEEDED(D3D11CreateDevice(nullptr, t, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx)))
            break;
    if (!g_dev) return false;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = W;
    td.Height = H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    // 场景：天空渐变、地面、太阳、几棵树、一只红色的「怪物」
    std::vector<std::uint32_t> img(static_cast<size_t>(W) * H);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            float r, g, b;
            const float fy = static_cast<float>(y) / H;
            if (fy < 0.58f) {
                const float k = fy / 0.58f;
                r = 0.25f + 0.65f * k, g = 0.45f + 0.35f * k, b = 0.85f - 0.25f * k;
            } else {
                const float k = (fy - 0.58f) / 0.42f;
                r = 0.32f - 0.12f * k, g = 0.42f - 0.15f * k, b = 0.18f - 0.06f * k;
                if (((x / 40) + (y / 30)) % 7 == 0) r += 0.05f, g += 0.05f;
            }
            const float dx = x - 1450.0f, dy = y - 260.0f;
            if (dx * dx + dy * dy < 90 * 90) r = 1.0f, g = 0.92f, b = 0.65f;
            for (int t = 0; t < 6; ++t) {
                const float tx = 160.0f + t * 260.0f, ty = 640.0f;
                if (y > ty - 220 && y < ty && std::fabs(x - tx) < (y - (ty - 220)) * 0.35f) r = 0.08f, g = 0.2f, b = 0.1f;
            }
            const float mx = (x - 900.0f) / 260.0f, my = (y - 640.0f) / 110.0f;
            if (mx * mx + my * my < 1.0f) r = 0.72f, g = 0.12f, b = 0.10f;
            auto c8 = [](float v) { return static_cast<std::uint32_t>(std::fmax(0.f, std::fmin(1.f, v)) * 255.f); };
            img[static_cast<size_t>(y) * W + x] = 0xFF000000u | c8(r) << 16 | c8(g) << 8 | c8(b);
        }
    D3D11_SUBRESOURCE_DATA init{img.data(), W * 4, 0};
    if (FAILED(g_dev->CreateTexture2D(&td, &init, &g_base))) return false;
    if (FAILED(g_dev->CreateTexture2D(&td, nullptr, &g_bb))) return false;
    if (FAILED(g_dev->CreateRenderTargetView(g_bb, nullptr, &g_rtv))) return false;
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return SUCCEEDED(g_dev->CreateTexture2D(&td, nullptr, &g_stage));
}

// 每帧：底图 + 一根随帧移动的竖条 + 左上方 12 个方块编码帧号（白 = 1）
bool g_noMarks = false;  // 实机背景预览：只画底图
void DrawScene(std::uint32_t frame) {
    g_ctx->CopyResource(g_bb, g_base);
    if (g_noMarks) return;
    static std::uint32_t bar[48 * 1080];
    for (auto& p : bar) p = 0xFFF0F0F0u;
    D3D11_BOX box{static_cast<UINT>((frame * 8) % (W - 48)), 0, 0, 0, H, 1};
    box.right = box.left + 48;
    g_ctx->UpdateSubresource(g_bb, 0, &box, bar, 48 * 4, 0);
    static std::uint32_t cell[48 * 48];
    for (int i = 0; i < 12; ++i) {
        const std::uint32_t c = (frame >> i) & 1 ? 0xFFFFFFFFu : 0xFF000000u;
        for (auto& p : cell) p = c;
        D3D11_BOX b{static_cast<UINT>(100 + i * 48), 300, 0, static_cast<UINT>(148 + i * 48), 348, 1};
        g_ctx->UpdateSubresource(g_bb, 0, &b, cell, 48 * 4, 0);
    }
}

void Readback() {
    g_ctx->CopyResource(g_stage, g_bb);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_ctx->Map(g_stage, 0, D3D11_MAP_READ, 0, &m))) return;
    g_pix.resize(static_cast<size_t>(W) * H * 4);
    for (int y = 0; y < H; ++y)
        std::memcpy(&g_pix[static_cast<size_t>(y) * W * 4], static_cast<std::uint8_t*>(m.pData) + y * m.RowPitch, W * 4);
    g_ctx->Unmap(g_stage, 0);
}

int DecodeFrame() {
    int f = 0;
    for (int i = 0; i < 12; ++i) {
        const std::uint8_t* p = &g_pix[(static_cast<size_t>(324) * W + 124 + i * 48) * 4];
        if (p[0] + p[1] + p[2] > 3 * 128) f |= 1 << i;
    }
    return f;
}

// 截图：整幅缩小一半，另存右下角 / 顶部的原尺寸局部
void Shot(const char* name) {
    Readback();
    std::vector<std::uint8_t> rgb(static_cast<size_t>(W / 2) * (H / 2) * 3);
    for (int y = 0; y < H / 2; ++y)
        for (int x = 0; x < W / 2; ++x)
            for (int c = 0; c < 3; ++c) {
                int s = 0;
                for (int k = 0; k < 4; ++k) s += g_pix[(static_cast<size_t>(y * 2 + k / 2) * W + x * 2 + k % 2) * 4 + 2 - c];
                rgb[(static_cast<size_t>(y) * (W / 2) + x) * 3 + c] = static_cast<std::uint8_t>(s / 4);
            }
    char path[256];
    std::snprintf(path, sizeof path, "shots/%s.png", name);
    SavePng(path, W / 2, H / 2, rgb);
    auto crop = [&](const char* suffix, int x0, int y0, int cw, int ch) {
        std::vector<std::uint8_t> c(static_cast<size_t>(cw) * ch * 3);
        for (int y = 0; y < ch; ++y)
            for (int x = 0; x < cw; ++x)
                for (int k = 0; k < 3; ++k)
                    c[(static_cast<size_t>(y) * cw + x) * 3 + k] = g_pix[(static_cast<size_t>(y0 + y) * W + x0 + x) * 4 + 2 - k];
        std::snprintf(path, sizeof path, "shots/%s_%s.png", name, suffix);
        SavePng(path, cw, ch, c);
    };
    crop("ui", W - 560, H - 300, 560, 200);
    crop("top", W / 2 - 420, 0, 840, 60);
}

// ---- 一帧 ----
void Step(double dtMs, bool render = true) {
    g_clock += dtMs;
    TestSetClock(g_clock);
    fake::ApplyPending();
    SessionTick(NowMs());
    RewindTick(NowMs());
    fake::Advance();
    if (!render) return;
    DrawScene(fake::g.frame);
    gfx::Frame f;
    f.dev = g_dev;
    f.ctx = g_ctx;
    f.bb = g_bb;
    f.rtv = g_rtv;
    f.fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    f.w = W;
    f.h = H;
    f.scale = 1.0f;
    f.nowMs = g_clock;
    FrameRingOnPresent(f);
    ClipOnPresent(f);
    HudOnPresent(f);
}

// 回读后取一个像素（RGB）
struct Rgb {
    int r, g, b;
};
Rgb Px(int x, int y) {
    const std::uint8_t* p = &g_pix[(static_cast<size_t>(y) * W + x) * 4];
    return {p[2], p[1], p[0]};
}
bool Near(Rgb a, Rgb b, int tol) { return std::abs(a.r - b.r) <= tol && std::abs(a.g - b.g) <= tol && std::abs(a.b - b.b) <= tol; }
bool Greenish(Rgb a) { return a.g > a.r + 30 && a.g > a.b + 30; }
void Run(double sec, double fps) {
    const int n = static_cast<int>(sec * fps + 0.5);
    for (int i = 0; i < n; ++i) Step(1000.0 / fps);
}
bool RunUntilIdle(double fps, double maxSec = 5.0) {
    for (int i = 0; i < maxSec * fps; ++i) {
        if (CurPhase() == Phase::Idle) return true;
        Step(1000.0 / fps);
    }
    return CurPhase() == Phase::Idle;
}

// ---- 配置 ----
wchar_t g_ini[MAX_PATH];
int g_iniGen = 0;
void WriteIni(const char* style, const char* lang = "zh", int enabled = 1) {
    char text[1024];
    std::snprintf(text, sizeof text,
                  "[general]\nenabled=%d\nstyle=%s\nlanguage=%s\nvolume=0\n[rewind]\nhotkey=Backspace\npad_hotkey=R1+R2\n"
                  "max_seconds=10\nspeed=1.75\n[advanced]\ncapture_width=640\ncapture_height=360\ncapture_fps=20\n"
                  "vram_mb=192\nkeyframe_interval=30\nmemory_mb=256\n",
                  enabled, style, lang);
    HANDLE h = CreateFileW(g_ini, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD wr = 0;
    WriteFile(h, text, static_cast<DWORD>(std::strlen(text)), &wr, nullptr);
    // 修改时间每次往后推一秒，确保被认出是新文件
    FILETIME ft;
    ULARGE_INTEGER u;
    u.QuadPart = 133000000000000000ull + static_cast<unsigned long long>(++g_iniGen) * 10000000ull;
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    SetFileTime(h, nullptr, nullptr, &ft);
    CloseHandle(h);
}

constexpr std::uint32_t kKey = 1;
constexpr std::uint32_t Pad(std::uint32_t m) { return m << 1; }
constexpr std::uint32_t kR1 = 0x0200, kL1 = 0x0100;

float Rewound() { return CurrentVisual().rewoundSec; }

// 按住 sec 秒后截图（可选），再松开等结束
void RewindFor(double sec, double fps, const char* shot = nullptr, std::uint32_t keys = kKey) {
    BtdTest_SetKeys(keys);
    Run(sec, fps);
    if (shot) Shot(shot);
    BtdTest_SetKeys(0);
    RunUntilIdle(fps);
}

int main() {
    SetConsoleOutputCP(CP_UTF8);
    CreateDirectoryW(L"shots", nullptr);
    CreateDirectoryW(L"BetterINQ", nullptr);
    {
        FILE* f = std::fopen("BetterINQ/BetterINQ.ini", "wb");
        std::fputs("[Hotkeys]\r\nRestart=LB+RB+LT+RT\r\nResetOnly=\r\nPanel=View+Menu | Insert\r\n", f);
        std::fclose(f);
    }
    CoreInit(GetModuleHandleW(nullptr), reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)));
    // 只统计玩家素材的数字（不截图、不输出画面）：BTD_STATS_CLIP = 视频，BTD_STATS_AUDIO = 音频
    {
        wchar_t path[MAX_PATH];
        bool any = false;
        if (GetEnvironmentVariableW(L"BTD_STATS_CLIP", path, MAX_PATH)) {
            any = true;
            std::printf("视频素材：\n");
            if (!BtdTest_ClipStats(path)) std::printf("    打不开\n");
        }
        if (GetEnvironmentVariableW(L"BTD_STATS_AUDIO", path, MAX_PATH)) {
            any = true;
            std::printf("音频素材：\n");
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            float* d = nullptr;
            int frames = 0, ch = 0, rate = 0;
            if (media::DecodeAudio(path, d, frames, ch, rate, 30)) {
                double peak = 0, sum = 0;
                for (int i = 0; i < frames * ch; ++i) {
                    peak = std::fmax(peak, std::fabs(d[i]));
                    sum += static_cast<double>(d[i]) * d[i];
                }
                std::printf("    %.2f 秒，%d 声道，%d Hz，峰值 %.2f，均方根 %.3f\n", static_cast<double>(frames) / rate, ch, rate, peak,
                            std::sqrt(sum / (static_cast<double>(frames) * ch)));
                delete[] d;
            } else {
                std::printf("    解不了\n");
            }
        }
        if (any) return 0;
    }
    std::swprintf(g_ini, MAX_PATH, L"%lsBitesTheDust.ini", PluginDir());
    WriteIni("plain");
    TestSetClock(g_clock);
    ConfigInit();
    std::printf("配置与热键：\n");
    Check((Cfg().padBlock & (kL1 | kPadLT)) == (kL1 | kPadLT), "读到 Better-IN-Q 的 L1+R1+L2+R2，L1、L2 列为避让键 (block %05x)",
          Cfg().padBlock);
    btde::Options o;
    o.intervalF = 30;
    o.keepF = static_cast<std::uint32_t>((Cfg().maxRewindSec + 1.5f) * 120.0f);
    btde::Start(0, o);
    RewindInit();
    SfxInit();
    if (!InitD3D()) {
        std::printf("D3D11 初始化失败\n");
        return 1;
    }

    std::printf("渲染对象识别：\n");
    {
        probe::Install();
        WNDCLASSW wc{};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"btd_test_wnd";
        RegisterClassW(&wc);
        HWND wnd = CreateWindowW(L"btd_test_wnd", L"", WS_OVERLAPPEDWINDOW, 0, 0, 320, 200, nullptr, nullptr,
                                 wc.hInstance, nullptr);
        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferDesc.Width = 320;
        sd.BufferDesc.Height = 200;
        sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.OutputWindow = wnd;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        ID3D11Device* d = nullptr;
        ID3D11DeviceContext* c = nullptr;
        IDXGISwapChain* sw = nullptr;
        HRESULT hr = E_FAIL;
        for (D3D_DRIVER_TYPE t : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
            hr = D3D11CreateDeviceAndSwapChain(nullptr, t, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sw, &d,
                                               nullptr, &c);
            if (SUCCEEDED(hr)) break;
        }
        Check(SUCCEEDED(hr) && d && c && sw, "建交换链 (hr %08lx)", static_cast<unsigned long>(hr));
        if (SUCCEEDED(hr)) {
            Check(gfx::RendererObjectsOk(d, c, sw, true), "真的 device / context / swapchain：认得");
            // 叠加层的做法：把对象的虚表指针换成自己堆上的副本
            void** obj = reinterpret_cast<void**>(sw);
            void* orig = obj[0];
            void** copy = static_cast<void**>(HeapAlloc(GetProcessHeap(), 0, 32 * sizeof(void*)));
            std::memcpy(copy, orig, 32 * sizeof(void*));
            obj[0] = copy;
            Check(gfx::RendererObjectsOk(d, c, sw, true), "交换链虚表被换到堆上：仍然认得");
            obj[0] = orig;
            HeapFree(GetProcessHeap(), 0, copy);
            Check(!gfx::RendererObjectsOk(d, c, reinterpret_cast<IDXGISwapChain*>(d), false), "类型不对（device 当交换链）：不认");
            static void* junkTable[4] = {};
            static void* junkObj[2] = {junkTable, nullptr};
            Check(!gfx::RendererObjectsOk(d, c, reinterpret_cast<IDXGISwapChain*>(junkObj), false), "不是 COM 对象：不认");
            Check(!gfx::RendererObjectsOk(d, c, nullptr, false), "空指针：不认");
            sw->Release();
            c->Release();
            d->Release();
        }
        DestroyWindow(wnd);
    }

    std::printf("标题画面：\n");
    TestSetWorld(false, false, false, 0);
    Run(0.5, 60);
    Check(Availability() == Avail::Ok, "可用（水印画出来了）");
    Check(!fake::g.recording, "不在任务里不录");
    Shot("01_title");

    std::printf("进任务、录制：\n");
    TestSetWorld(true, true, false, 101);
    Run(1.0, 60);
    Check(!fake::g.recording, "进任务 1 秒内还不录");
    Run(0.7, 60);
    Check(fake::g.recording, "1.5 秒后开始录");
    Run(8.0, 60);
    Check(Rw().ringCount.load() >= 150, "画面缓冲 %u 张", Rw().ringCount.load());

    std::printf("倍速（60 帧）：\n");
    BtdTest_SetKeys(kKey);
    Step(1000.0 / 60);
    Check(CurPhase() == Phase::Reversing && fake::g.paused, "键盘按下立即开始，游戏暂停");
    const std::uint32_t start = Rw().startFrame.load();
    Run(1.0, 60);
    Check(std::fabs(Rewound() - 1.75f) < 0.06f, "按住 1 秒倒回 %.3f 秒（1.75 倍）", Rewound());
    Readback();
    const int shown = DecodeFrame();
    const std::uint32_t cursor = Rw().cursorFrame.load();
    Check(std::abs(shown - static_cast<int>(cursor)) <= 3, "画面上的帧 %d 对得上倒放位置 %u（开始 %u）", shown, cursor, start);
    Check(std::abs(static_cast<int>(start - cursor) - 105) <= 3, "倒回 %u 帧（应约 105）", start - cursor);
    Shot("02_plain");
    BtdTest_SetKeys(0);
    const int restoresBefore = fake::g.restores;
    Check(RunUntilIdle(60), "松手后回到空闲");
    Check(fake::g.restores == restoresBefore + 1, "回退执行了一次");
    const std::uint32_t key1 = fake::g.lastRestoredKey;
    Check(key1 <= cursor && cursor - key1 <= 30, "回到不晚于画面的关键帧（画面 F%u，关键帧 F%u）", cursor, key1);
    Check(!fake::g.paused, "游戏继续");
    Check(Rw().rewindCount.load() == 1, "回退次数 1");

    std::printf("跨过上次回退点再倒：\n");
    Run(1.0, 60);
    BtdTest_SetKeys(kKey);
    Step(1000.0 / 60);
    const std::uint32_t start3 = Rw().startFrame.load();
    Run(1.0, 60);
    Readback();
    Check(std::fabs(Rewound() - 1.75f) < 0.06f && std::abs(static_cast<int>(start3 - Rw().cursorFrame.load()) - 105) <= 4,
          "倒回 %.3f 秒、%u 帧（回退时丢掉的那段不占时间）", Rewound(), start3 - Rw().cursorFrame.load());
    Check(std::abs(DecodeFrame() - static_cast<int>(Rw().cursorFrame.load())) <= 3, "画面上的帧 %d 对得上 %u",
          DecodeFrame(), Rw().cursorFrame.load());
    BtdTest_SetKeys(0);
    RunUntilIdle(60);
    std::printf("点一下不回退：\n");
    Run(2.0, 60);
    BtdTest_SetKeys(kKey);
    Run(0.05, 60);
    BtdTest_SetKeys(0);
    RunUntilIdle(60);
    Check(fake::g.restores == restoresBefore + 2 && !fake::g.paused, "没有回退，游戏继续");

    std::printf("Better-IN-Q 组合键：\n");
    Run(1.0, 60);
    BtdTest_SetKeys(Pad(kR1 | kPadRT));
    Run(0.06, 60);
    BtdTest_SetKeys(Pad(kR1 | kPadRT | kL1 | kPadLT));
    bool started = false;
    for (int i = 0; i < 60; ++i) {
        Step(1000.0 / 60);
        started |= CurPhase() != Phase::Idle;
    }
    Check(!started, "先按到 R1+R2、接着按齐 L1+L2：不触发倒带");
    BtdTest_SetKeys(0);
    Run(0.2, 60);
    BtdTest_SetKeys(Pad(kR1 | kPadRT));
    Run(0.1, 60);
    Check(CurPhase() == Phase::Idle, "只按 R1+R2：0.1 秒时还没开始");
    Run(0.07, 60);
    Check(CurPhase() == Phase::Reversing, "0.17 秒时开始倒带");
    Run(0.5, 60);
    BtdTest_SetKeys(Pad(kR1));  // 先松一个键
    for (int i = 0; i < 20; ++i) Step(1000.0 / 60);
    Check(fake::g.paused, "组合键没全松开：游戏还停着");
    BtdTest_SetKeys(0);
    Check(RunUntilIdle(60) && !fake::g.paused, "全松开后继续");

    std::printf("倍速（144 帧，中途暂停 3 秒）：\n");
    Run(4.0, 144);
    fake::g.gamePaused = true;
    Run(3.0, 144);
    fake::g.gamePaused = false;
    Run(2.0, 144);
    BtdTest_SetKeys(kKey);
    Step(1000.0 / 144);
    const std::uint32_t start2 = Rw().startFrame.load();
    Run(2.0, 144);
    Check(std::fabs(Rewound() - 3.5f) < 0.08f, "按住 2 秒倒回 %.3f 秒（暂停的 3 秒不算）", Rewound());
    Readback();
    const int shown2 = DecodeFrame();
    const int expect2 = static_cast<int>(start2) - static_cast<int>(3.5 * 144);
    Check(std::abs(shown2 - expect2) <= 10, "画面上的帧 %d，按游戏时间应为 %d", shown2, expect2);
    BtdTest_SetKeys(0);
    RunUntilIdle(144);

    std::printf("样式：\n");
    const struct {
        const char* style;
        double sec;
        const char* shot;
    } kShots[] = {{"horizon", 1.0, "03_horizon"},
                  {"bites_the_dust", 0.05, "04_btd_flash"},
                  {"bites_the_dust", 0.45, "05_btd_wave"},
                  {"bites_the_dust", 1.6, "06_btd"},
                  {"mandom", 0.08, "07_mandom_flash"},
                  {"mandom", 1.4, "08_mandom"}};
    for (const auto& s : kShots) {
        WriteIni(s.style);
        ConfigReloadIfChanged();
        Run(1.5, 60);
        RewindFor(s.sec, 60, s.shot);
    }
    WriteIni("horizon", "en");
    ConfigReloadIfChanged();
    Run(1.5, 60);
    RewindFor(0.8, 60, "09_horizon_en");
    WriteIni("horizon", "ja");
    ConfigReloadIfChanged();
    Run(1.5, 60);
    RewindFor(0.8, 60, "10_horizon_ja");
    WriteIni("horizon");
    ConfigReloadIfChanged();
    Check(Rw().rewindCount.load() >= 10, "回退次数 %u", Rw().rewindCount.load());

    std::printf("切换样式（Delete）：\n");
    {
        constexpr std::uint32_t kStyleKey = 1u << 30;
        const char* names[] = {"horizon", "plain", "bites_the_dust", "mandom"};
        const Style order[] = {Style::Horizon, Style::Plain, Style::BitesTheDust, Style::Mandom};
        for (int i = 1; i <= 4; ++i) {
            BtdTest_SetKeys(kStyleKey);
            Step(1000.0 / 60);
            BtdTest_SetKeys(kStyleKey);  // 按住不放不会连着换
            Run(0.3, 60);
            const int want = i % 4;
            wchar_t got[32];
            GetPrivateProfileStringW(L"general", L"style", L"", got, 32, g_ini);
            char got8[32];
            WideCharToMultiByte(CP_UTF8, 0, got, -1, got8, 32, nullptr, nullptr);
            Check(Cfg().style == order[want] && std::strcmp(got8, names[want]) == 0, "第 %d 次：%s，ini 里是 %s", i,
                  names[want], got8);
            char shot[48];
            std::snprintf(shot, sizeof shot, "14_toast_%s", names[want]);
            Shot(shot);
            BtdTest_SetKeys(0);
            Run(2.0, 60);
        }
        BtdTest_SetKeys(kKey);
        Run(0.3, 60);
        BtdTest_SetKeys(kKey | kStyleKey);
        Run(0.1, 60);
        Check(Cfg().style == Style::Horizon && CurPhase() == Phase::Reversing, "倒带过程中按切换键不换");
        BtdTest_SetKeys(0);
        RunUntilIdle(60);
        // 只改 style 那一行的值，注释、别的行、换行符原样保留
        const char* before =
            "; 注释：中文\r\n[rewind]\r\nstyle=x\r\n\r\n[general]\r\nenabled=1\r\n  style = mandom   ; 行内注释\r\n"
            "style_key=Delete\r\n";
        const char* after =
            "; 注释：中文\r\n[rewind]\r\nstyle=x\r\n\r\n[general]\r\nenabled=1\r\n  style = plain   ; 行内注释\r\n"
            "style_key=Delete\r\n";
        auto writeRaw = [](const char* text) {
            HANDLE h = CreateFileW(g_ini, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            DWORD wr = 0;
            WriteFile(h, text, static_cast<DWORD>(std::strlen(text)), &wr, nullptr);
            CloseHandle(h);
        };
        auto readRaw = []() {
            std::string out;
            FILE* f = _wfopen(g_ini, L"rb");
            if (!f) return out;
            char buf[4096];
            const size_t n = std::fread(buf, 1, sizeof buf, f);
            std::fclose(f);
            out.assign(buf, n);
            return out;
        };
        writeRaw(before);
        ConfigSetStyle(Style::Plain);
        Check(readRaw() == after, "写回只动 [general] 的 style 值");
        writeRaw("[general]\nenabled=1\n[rewind]\nhotkey=Backspace\n");
        ConfigSetStyle(Style::Mandom);
        Check(readRaw() == "[general]\nstyle=mandom\r\nenabled=1\n[rewind]\nhotkey=Backspace\n", "没有 style 行：补在 [general] 下面");
        WriteIni("horizon");
        ConfigReloadIfChanged();
    }

    std::printf("败者食尘开场视频：\n");
    {
        wchar_t clipPath[MAX_PATH];
        std::swprintf(clipPath, MAX_PATH, L"%lsBitesTheDust\\bites_the_dust.mp4", PluginDir());
        if (GetFileAttributesW(clipPath) == INVALID_FILE_ATTRIBUTES) {
            std::printf("  （跳过：没有测试素材）\n");
        } else {
            ClipInit();
            for (int i = 0; i < 1000 && !ClipReady(); ++i) Sleep(10);
            Check(ClipReady(), "素材加载好了");
            Check(std::fabs(ClipDurationMs() - 1500.0) < 40.0, "时长 %.0f 毫秒", ClipDurationMs());
            WriteIni("bites_the_dust");
            ConfigReloadIfChanged();
            Run(1.5, 60);
            const Rgb skin{0xd9, 0xa0, 0x7c}, white{0xf0, 0xf0, 0xf0}, navy{0x1a, 0x23, 0x40};
            std::uint32_t before = Rw().rewindCount.load();
            BtdTest_SetKeys(kKey);
            Step(1000.0 / 60);
            Check(CurPhase() == Phase::Intro && fake::g.paused, "按下先进开场，游戏暂停");
            Run(0.5, 60);
            Shot("14_btd_intro");
            Check(Rw().introStarted.load(), "视频开始播放");
            Rgb a = Px(1050, 600), b = Px(1400, 260), c = Px(900, 850), d = Px(100, 100), e = Px(1800, 1000), m = Px(1280, 600);
            Check(Near(a, skin, 12) && Near(b, white, 12) && Near(c, navy, 12), "人物不透明、颜色对 (%d,%d,%d) (%d,%d,%d) (%d,%d,%d)",
                  a.r, a.g, a.b, b.r, b.g, b.b, c.r, c.g, c.b);
            Check(!Greenish(d) && !Greenish(e), "绿幕抠掉了，四角是加了滤镜的游戏画面 (%d,%d,%d) (%d,%d,%d)", d.r, d.g, d.b, e.r,
                  e.g, e.b);
            Check(Near(m, skin, 12), "0.5 秒时人物移到了 x=1280 (%d,%d,%d)", m.r, m.g, m.b);
            BtdTest_SetKeys(0);  // 开场期间松手
            Run(0.6, 60);
            Check(CurPhase() == Phase::Intro, "松手后开场照常放完");
            float maxRw = 0.0f;
            Phase seen = CurPhase();
            int extra = 0;
            for (; extra < 60 && seen == Phase::Intro; ++extra) {
                Step(1000.0 / 60);
                seen = CurPhase();
            }
            const double introSec = (1 + 30 + 36 + extra) / 60.0;
            Check(seen == Phase::Reversing && introSec > 1.48 && introSec < 1.6, "开场放完开始倒放（开场共 %.2f 秒）", introSec);
            for (int i = 0; i < 6 * 60 && CurPhase() != Phase::Idle; ++i) {
                Step(1000.0 / 60);
                maxRw = std::fmax(maxRw, Rewound());
            }
            Check(Rw().rewindCount.load() == before + 1 && maxRw > 1.4f, "开场期间松手也倒回 %.2f 秒", maxRw);

            Run(1.5, 60);
            before = Rw().rewindCount.load();
            BtdTest_SetKeys(kKey);
            Run(0.3, 60);
            Readback();
            a = Px(1050, 600);
            m = Px(1280, 600);
            Check(Near(a, skin, 12) && !Near(m, skin, 30), "第二次从头放 (%d,%d,%d) (%d,%d,%d)", a.r, a.g, a.b, m.r, m.g, m.b);
            Run(1.3, 60);
            Check(CurPhase() == Phase::Reversing, "一直按着：开场后接着倒放");
            Run(1.0, 60);
            Shot("15_btd_after_intro");
            Readback();
            a = Px(1050, 600);
            Check(!Near(a, skin, 30), "视频收掉了");
            Check(Rewound() > 1.4f, "倒放 %.2f 秒", Rewound());
            BtdTest_SetKeys(0);
            RunUntilIdle(60);
            Check(Rw().rewindCount.load() == before + 1, "回退成功");
            WriteIni("horizon");
            ConfigReloadIfChanged();
        }
    }

    std::printf("画面停画（最小化）：\n");
    for (int i = 0; i < 4 * 60; ++i) Step(1000.0 / 60, false);
    Check(Availability() == Avail::NoRender && fake::g.recording, "不让倒带，但录制照常");
    BtdTest_SetKeys(kKey);
    for (int i = 0; i < 10; ++i) Step(1000.0 / 60, false);
    Check(CurPhase() == Phase::Idle && !fake::g.paused, "按键无效");
    BtdTest_SetKeys(0);
    Run(0.2, 60);
    Check(Availability() == Avail::Ok, "恢复画面后可用");

    std::printf("联机：\n");
    TestSetWorld(true, true, true, 101);
    Run(0.2, 60);
    Check(Availability() == Avail::Online && !fake::g.recording, "检测到联机：停用、停止录制");
    BtdTest_SetKeys(kKey);
    Run(0.3, 60);
    Check(CurPhase() == Phase::Idle && !fake::g.paused, "按键无效");
    BtdTest_SetKeys(0);
    Shot("11_online");
    TestSetWorld(true, true, false, 101);
    Run(2.0, 60);
    Check(Availability() == Avail::Online, "别人走了，这一局仍然停用");
    TestSetWorld(false, false, false, 0);
    Run(0.5, 60);
    TestSetWorld(true, true, false, 102);
    Run(0.1, 60);
    Check(Availability() == Avail::Ok && Rw().rewindCount.load() == 0, "下一个任务恢复，回退次数清零");
    BtdTest_SetKeys(kKey);
    Step(1000.0 / 60);
    BtdTest_SetKeys(0);
    Run(0.2, 60);
    Check(CurPhase() == Phase::Idle && NowMs() < Rw().failUntilMs.load(), "还没录到内容：提示");
    Shot("12_fail");
    RunUntilIdle(60);

    std::printf("关闭：\n");
    WriteIni("horizon", "zh", 0);
    ConfigReloadIfChanged();
    Run(0.3, 60);
    Check(Availability() == Avail::Off && !fake::g.recording, "关掉后停用");
    Shot("13_off");

    // 实机背景预览：BTD_BG 指向一个放 1920x1080 BGRA 原始数据（*.bgra）的目录
    char bgDir[MAX_PATH];
    if (GetEnvironmentVariableA("BTD_BG", bgDir, MAX_PATH)) {
        std::printf("实机背景预览：\n");
        WriteIni("horizon");
        ConfigReloadIfChanged();
        g_noMarks = true;
        char pat[MAX_PATH];
        std::snprintf(pat, sizeof pat, "%s\\*.bgra", bgDir);
        WIN32_FIND_DATAA fd;
        HANDLE fh = FindFirstFileA(pat, &fd);
        std::vector<std::uint8_t> img(static_cast<size_t>(W) * H * 4);
        int idx = 0;
        while (fh != INVALID_HANDLE_VALUE) {
            char path[MAX_PATH * 2];
            std::snprintf(path, sizeof path, "%s\\%s", bgDir, fd.cFileName);
            FILE* f = std::fopen(path, "rb");
            if (f && std::fread(img.data(), 1, img.size(), f) == img.size()) {
                g_ctx->UpdateSubresource(g_base, 0, nullptr, img.data(), W * 4, 0);
                TestSetWorld(true, true, false, 300 + idx);
                Run(0.3, 60);
                Rw().rewindCount.store(3);
                Run(0.1, 60);
                char shot[64];
                std::snprintf(shot, sizeof shot, "wm_%d", idx);
                Shot(shot);
                if (idx == 0) {  // 倒带画面上的水印（漫画网点最难认）和切换提示
                    Run(2.0, 60);
                    WriteIni("mandom");
                    ConfigReloadIfChanged();
                    RewindFor(1.2, 60, "wm_mandom");
                    WriteIni("bites_the_dust");
                    ConfigReloadIfChanged();
                    Run(1.0, 60);
                    RewindFor(1.6, 60, "wm_btd");
                    WriteIni("horizon");
                    ConfigReloadIfChanged();
                    Run(1.0, 60);
                    RewindFor(1.0, 60, "wm_horizon");
                    BtdTest_SetKeys(1u << 30);
                    Run(0.4, 60);
                    Shot("wm_toast");
                    BtdTest_SetKeys(0);
                    Run(2.0, 60);
                }
                ++idx;
            }
            if (f) std::fclose(f);
            if (!FindNextFileA(fh, &fd)) break;
        }
        if (fh != INVALID_HANDLE_VALUE) FindClose(fh);
        g_noMarks = false;
    }

    SfxTestDump(L"shots\\");
    std::printf("%s：%d 项失败\n", g_fails ? "有失败" : "全部通过", g_fails);
    return g_fails ? 1 : 0;
}
