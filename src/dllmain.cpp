// 败者食尘 BitesTheDust.dll：放在 nativePC\plugins\，由插件加载器在游戏很早的阶段加载。
// 不依赖 mhw-rng、mhw-tas、mhw-overlay：回退引擎（移植自 mhw-tas，MIT）、画面钩子、界面全在本 DLL 里。
#include <windows.h>

#include <cwchar>

#include "btd_core.h"
#include "btd_engine.h"
#include "safe_probe.h"

namespace btd {
void CoreInit(HMODULE self, std::uintptr_t exeBase);
void LogRaw(const char* line);
}  // namespace btd

namespace {

bool g_started = false;
bool g_inited = false;
std::uint64_t g_nextConfig = 0;

void OnMainFrame(void*) {
    using namespace btd;
    const std::uint64_t now = NowMs();
    if (!g_inited) {
        g_inited = true;
        g_mainTid.store(GetCurrentThreadId());
        CrashLogStartModuleThread();
        RewindInit();
        SfxInit();
        ClipInit();
        RenderHookInstall();
    }
    if (now >= g_nextConfig) {
        g_nextConfig = now + 2000;
        ConfigReloadIfChanged();
    }
    SessionTick(now);
    RewindTick(now);
}

void Attach(HMODULE self) {
    using namespace btd;
    const auto exe = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    CoreInit(self, exe);
    Log("[btd] Bites the Dust %s loading", kVersion);
    CrashLogInstall();
    ConfigInit();
    probe::Install();
    const bool boot = btde::BootAttach(self);
    btde::Options o;
    const Config& c = Cfg();
    o.budgetMb = static_cast<std::uint32_t>(c.budgetMb);
    o.intervalF = static_cast<std::uint32_t>(c.keyIntervalF);
    // 只留最近这么多帧以内的关键帧：按 120 帧每秒算，多留 1.5 秒
    o.keepF = static_cast<std::uint32_t>((c.maxRewindSec + 1.5f) * 120.0f);
    o.captureThreadMode = c.captureThreadMode;
    o.log = LogRaw;
    o.onMainFrame = OnMainFrame;
    // 回退失败报告：plugins\BitesTheDust\logs\（引擎要 ANSI 路径）
    static char diag[MAX_PATH * 2];
    wchar_t wdiag[MAX_PATH];
    swprintf(wdiag, MAX_PATH, L"%lsBitesTheDust", PluginDir());
    if (WideCharToMultiByte(CP_ACP, 0, wdiag, -1, diag, sizeof diag, nullptr, nullptr) > 0) o.diagDir = diag;
    g_started = btde::Start(exe, o);
    Log("[btd] boot %s, engine %s", boot ? "ok" : "unavailable", g_started ? "starting" : "failed");
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        Attach(inst);
    }
    // 不处理卸载：引擎把本模块钉住了，不会被单独卸载；进程退出时什么都不做最安全
    (void)reserved;
    return TRUE;
}
