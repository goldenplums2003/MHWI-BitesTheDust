// 画面钩子：挂 cD3DRender::present 入口（15.23 0x1423AA290，原 mhw-overlay 挂的位置），
// 在游戏把画面交给交换链之前：采集 / 倒放画面，画倒带界面和水印。
// 咒灵操术挂的是函数里面调用交换链的两处（0x1423AA334、0x1423AA1E7），和入口不冲突。
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstdio>
#include <cstring>

#include "boot_hook.h"
#include "btd_core.h"
#include "btd_engine.h"
#include "gfx.h"
#include "safe_probe.h"

namespace btd {

namespace {

// cD3DRender（15.23）
constexpr std::uintptr_t kRvaPresent = 0x23AA290;
constexpr std::uintptr_t kRvaD3DRender = 0x51C7050;
constexpr std::size_t kOffDevice = 0x13F8;
constexpr std::size_t kOffContext = 0x1400;
constexpr std::size_t kOffOccluded = 0x1482;
constexpr std::size_t kOffSwapChain = 0x1488;
constexpr std::size_t kOffSwapCount = 0x14A0;
constexpr std::size_t kOffImmediateCs = 0x15F8;  // 内层锁
constexpr std::size_t kOffPresentCs = 0x1620;    // 外层锁：先拿它

tas_boot::BootDetour g_detour;
using PresentFn = std::uintptr_t (*)(std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t);
std::atomic<bool> g_active{false};
std::atomic<int> g_inside{0};
bool g_loggedInfo = false;
int g_failStreak = 0;
ID3D11Device* g_lastDev = nullptr;

struct Grab {
    std::uintptr_t r = 0;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* swap = nullptr;
    bool ok = false;
};

void ReadRender(void* p) {
    Grab& g = *static_cast<Grab*>(p);
    const std::uintptr_t r = *reinterpret_cast<const std::uintptr_t*>(ExeBase() + kRvaD3DRender);
    if (!r) return;
    if (*reinterpret_cast<const std::uint8_t*>(r + kOffOccluded) != 0) return;
    if (*reinterpret_cast<const std::uint32_t*>(r + kOffSwapCount) == 0) return;
    g.r = r;
    g.dev = *reinterpret_cast<ID3D11Device* const*>(r + kOffDevice);
    g.ctx = *reinterpret_cast<ID3D11DeviceContext* const*>(r + kOffContext);
    g.swap = *reinterpret_cast<IDXGISwapChain* const*>(r + kOffSwapChain);
    g.ok = g.dev && g.ctx && g.swap;
}

bool Validated(const Grab& g) {
    static const void* okDev = nullptr;
    static const void* okCtx = nullptr;
    static const void* okSwap = nullptr;
    static int logged = 0;
    if (g.dev == okDev && g.ctx == okCtx && g.swap == okSwap) return true;
    const bool typed = gfx::RendererObjectsOk(g.dev, g.ctx, g.swap, logged < 3);  // 前几次（含换设备）记下对象来历
    if (logged < 3) ++logged;
    if (!typed) return false;
    okDev = g.dev;
    okCtx = g.ctx;
    okSwap = g.swap;
    return true;
}

// 锁看起来是活的：删掉的临界区会被清零（DebugInfo = 0），对它 EnterCriticalSection 会在 ntdll 里崩
bool CsAlive(const CRITICAL_SECTION* cs) {
    std::uintptr_t dbg = 0;
    return probe::Read(reinterpret_cast<std::uintptr_t>(cs), dbg) && dbg != 0;
}

// 不阻塞地拿游戏的锁：最多试约 3 毫秒，拿不到就跳过这一帧（水印 3 秒画不出来才算异常）
int g_lockSkips = 0;
bool TryLock(CRITICAL_SECTION* cs, const char* name) {
    if (!CsAlive(cs)) {
        if (g_lockSkips++ < 5) Log("[btd] render: %s lock at %p looks deleted; skipping frame", name, static_cast<void*>(cs));
        return false;
    }
    const double until = NowQpcMs() + 3.0;
    for (;;) {
        if (TryEnterCriticalSection(cs)) return true;
        if (NowQpcMs() >= until) {
            if (g_lockSkips++ < 5) Log("[btd] render: %s lock busy; skipping frame", name);
            return false;
        }
        SwitchToThread();
    }
}

void OnPresent() {
    g_renderTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    btde::Status st;
    btde::GetStatus(st);
    if (st.dx12) return;
    Grab g;
    if (!probe::Run(ReadRender, &g) || !g.ok || !Validated(g)) return;

    auto* presentCs = reinterpret_cast<LPCRITICAL_SECTION>(g.r + kOffPresentCs);
    auto* immCs = reinterpret_cast<LPCRITICAL_SECTION>(g.r + kOffImmediateCs);
    g_renderInstance.store(g.r, std::memory_order_relaxed);
    if (!TryLock(presentCs, "present")) return;
    if (!TryLock(immCs, "context")) {
        LeaveCriticalSection(presentCs);
        return;
    }
    ID3D11Texture2D* bb = nullptr;
    if (SUCCEEDED(g.swap->GetBuffer(0, IID_PPV_ARGS(&bb))) && bb) {  // 每帧重新取，不留引用（否则游戏改分辨率会失败）
        D3D11_TEXTURE2D_DESC bd{};
        bb->GetDesc(&bd);
        if (g.dev != g_lastDev) {
            if (g_lastDev) Log("[btd] render: device changed, rebuilding");
            FrameRingReset();
            HudReset();
            ClipReset();
            g_lastDev = g.dev;
        }
        gfx::Frame f;
        f.dev = g.dev;
        f.ctx = g.ctx;
        f.bb = bb;
        f.fmt = gfx::Typed(bd.Format);
        f.w = bd.Width;
        f.h = bd.Height;
        f.samples = bd.SampleDesc.Count;
        f.hdr = f.fmt == DXGI_FORMAT_R10G10B10A2_UNORM || f.fmt == DXGI_FORMAT_R16G16B16A16_FLOAT;
        float s = static_cast<float>(bd.Height) / 1080.0f;
        f.scale = s < 0.85f ? 0.85f : s > 2.5f ? 2.5f : s;
        f.nowMs = NowQpcMs();
        if (!g_loggedInfo) {
            g_loggedInfo = true;
            Log("[btd] render: backbuffer %ux%u format %d samples %u", bd.Width, bd.Height, static_cast<int>(bd.Format),
                bd.SampleDesc.Count);
        }
        D3D11_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = f.fmt;
        rv.ViewDimension = f.samples > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
        if (SUCCEEDED(g.dev->CreateRenderTargetView(bb, &rv, &f.rtv)) && f.rtv) {
            g_failStreak = 0;
            gfx::Saved saved;
            saved.Capture(g.ctx);
            FrameRingOnPresent(f);
            ClipOnPresent(f);
            HudOnPresent(f);  // 水印最后画，盖在一切之上
            saved.Restore(g.ctx);
            f.rtv->Release();
        } else if (++g_failStreak == 3) {
            Log("[btd] render: cannot create a render target view (format %d)", static_cast<int>(bd.Format));
        }
        bb->Release();
    }
    LeaveCriticalSection(immCs);
    LeaveCriticalSection(presentCs);
}

std::uintptr_t PresentDetour(std::uintptr_t a, std::uintptr_t b, std::uintptr_t c, std::uintptr_t d) {
    if (g_active.load(std::memory_order_acquire)) {
        g_inside.fetch_add(1, std::memory_order_acq_rel);
        OnPresent();
        g_inside.fetch_sub(1, std::memory_order_acq_rel);
    }
    return g_detour.Original<PresentFn>()(a, b, c, d);
}

}  // namespace

bool RenderHookInstall() {
    const std::uintptr_t site = ExeBase() + kRvaPresent;
    std::uint8_t head[8] = {};
    probe::Copy(head, reinterpret_cast<const void*>(site), sizeof head);
    static const std::uint8_t kPrologue[5] = {0x48, 0x89, 0x5C, 0x24, 0x18};  // mov [rsp+18h], rbx
    char err[128] = {};
    bool ok;
    if (std::memcmp(head, kPrologue, sizeof kPrologue) == 0) {
        ok = g_detour.Install(site, kPrologue, sizeof kPrologue, &PresentDetour, err, sizeof err);
    } else {
        // 别的插件先挂了（比如还留着 mhw-overlay）：接在它后面
        ok = g_detour.InstallDynamic(site, &PresentDetour, err, sizeof err);
    }
    Log("[btd] render: present hook %s (site %02x %02x %02x %02x %02x)%s%s", ok ? "installed" : "FAILED", head[0],
        head[1], head[2], head[3], head[4], ok ? "" : ": ", ok ? "" : err);
    if (ok) g_active.store(true, std::memory_order_release);
    return ok;
}

void RenderHookRemove() {
    g_active.store(false, std::memory_order_release);
    for (int i = 0; i < 200 && g_inside.load(std::memory_order_acquire); ++i) Sleep(5);
    g_detour.Uninstall();
}

}  // namespace btd

#ifdef BTD_TEST
// 镜像测试用：在盖了游戏镜像的测试进程里装画面钩子、读引擎状态
extern "C" __declspec(dllexport) int BtdTest_InstallRenderHook() { return btd::RenderHookInstall() ? 1 : 0; }
extern "C" __declspec(dllexport) void BtdTest_EngineStatus(btde::Status* out) { btde::GetStatus(*out); }
#endif
