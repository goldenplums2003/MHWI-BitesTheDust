// 倒带流程（主线程，引擎的主循环回调里）：热键 → 暂停、倒放 → 松手后画面倒到最近的关键帧、回到那里 → 继续
#include <windows.h>
#include <xinput.h>

#include <atomic>

#include "btd_core.h"
#include "btd_engine.h"

namespace btd {
namespace {

RewindShared g_rw;

// ---- XInput（动态加载）----
typedef DWORD(WINAPI* XGetStateFn)(DWORD, XINPUT_STATE*);
XGetStateFn g_xget = nullptr;
bool g_padConnected[XUSER_MAX_COUNT] = {};
std::uint64_t g_padProbeAt[XUSER_MAX_COUNT] = {};

std::uint32_t PadHeldMask(std::uint64_t now) {
    if (!g_xget) return 0;
    std::uint32_t mask = 0;
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        // 没插的手柄每 2 秒探一次：对空位调用 XInputGetState 很慢
        if (!g_padConnected[i] && now < g_padProbeAt[i]) continue;
        XINPUT_STATE st{};
        const bool ok = g_xget(i, &st) == ERROR_SUCCESS;
        g_padConnected[i] = ok;
        if (!ok) {
            g_padProbeAt[i] = now + 2000;
            continue;
        }
        const XINPUT_GAMEPAD& gp = st.Gamepad;
        mask |= gp.wButtons;
        if (gp.bLeftTrigger > 100) mask |= kPadLT;
        if (gp.bRightTrigger > 100) mask |= kPadRT;
    }
    return mask;
}

bool GameForeground() {
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

#ifdef BTD_TEST
std::atomic<std::uint32_t> g_testKeys{0};  // 离线测试：第 0 位 = 键盘，第 1 位起 = 手柄键位
#endif

// 手柄组合键：按齐后再保持 150 毫秒才算；这期间按着别的肩键、扳机、摇杆键、功能键（别的插件的组合键）就作废，
// 直到组合键松开。这样按 Better-IN-Q 的 L1+R1+L2+R2 重置时，先按到的 R1+R2 不会触发倒带。
constexpr std::uint64_t kPadArmMs = 150;
std::uint32_t g_padRaw = 0;       // 本帧按着的全部手柄键
std::uint64_t g_padArmSince = 0;
bool g_padSuppressed = false, g_padActive = false;

bool PadComboHeld(std::uint64_t now) {
    const Config& c = Cfg();
    const std::uint32_t combo = c.padMask;
    if (!combo) return false;
    const bool all = (g_padRaw & combo) == combo;
    if (!all) {
        g_padArmSince = 0;
        g_padSuppressed = g_padActive = false;
        return false;
    }
    if (g_padActive) return true;
    if (g_padSuppressed) return false;
    if (g_padRaw & c.padBlock) {
        g_padSuppressed = true;
        return false;
    }
    if (!g_padArmSince) g_padArmSince = now;
    if (now - g_padArmSince >= kPadArmMs) g_padActive = true;
    return g_padActive;
}

bool HotkeyHeld(std::uint64_t now) {
#ifdef BTD_TEST
    (void)PadHeldMask;
    (void)GameForeground;
    const std::uint32_t k = g_testKeys.load();
    g_padRaw = (k >> 1) & 0x3FFFFu;
    const bool key = (k & 1) != 0;
    const bool pad = PadComboHeld(now);
    return key || pad;
#else
    const Config& c = Cfg();
    g_padRaw = c.padMask ? PadHeldMask(now) : 0;
    const bool pad = PadComboHeld(now);
    if (!GameForeground()) return false;
    const bool key = c.hotkey && (GetAsyncKeyState(static_cast<int>(c.hotkey)) & 0x8000);
    return key || pad;
#endif
}

// ---- 流程 ----
Phase g_phase = Phase::Idle;
std::uint64_t g_phaseAt = 0, g_releaseAt = 0;
bool g_prevHeld = false, g_doRestore = false, g_restored = false;
std::uint32_t g_req = 0, g_key = 0, g_startFrame = 0;
Style g_style = Style::Horizon;
bool g_introSound = false;
std::uint64_t g_minReverseUntil = 0;  // 开场视频之后至少倒放这么久（开场期间松手也有回退）

// 组合键要全部松开才恢复游戏：先松一个键时另一个还按着，游戏一跑起来就会当成出招
bool ReadyToResume(std::uint64_t now) {
    return (g_padRaw & Cfg().padMask) == 0 || now - g_releaseAt > 1500;
}

void SetPhase(Phase p, std::uint64_t now) {
    g_phase = p;
    g_phaseAt = now;
    g_rw.phase.store(static_cast<int>(p), std::memory_order_release);
}

void ShowFail(int kind, std::uint64_t now, std::uint64_t ms) {
    g_rw.failKind.store(kind, std::memory_order_relaxed);
    g_rw.failUntilMs.store(now + ms, std::memory_order_release);
}

void Abort(const char* why, std::uint64_t now) {
    Log("[btd] rewind aborted: %s", why);
    ShowFail(0, now, 2000);
    btde::SetPaused(false);
    SfxRewindEnd(g_style, false);
    g_doRestore = false;
    SetPhase(Phase::FadeOut, now);
}

}  // namespace

RewindShared& Rw() { return g_rw; }

void RewindInit() {
    static const wchar_t* const kDlls[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
    for (const wchar_t* name : kDlls) {
        HMODULE m = GetModuleHandleW(name);
        if (!m) m = LoadLibraryW(name);
        if (!m) continue;
        g_xget = reinterpret_cast<XGetStateFn>(reinterpret_cast<void*>(GetProcAddress(m, "XInputGetState")));
        if (g_xget) break;
    }
    if (!g_xget) Log("[btd] XInput unavailable; gamepad hotkey disabled");
}

void RewindShutdown() {
    if (g_phase != Phase::Idle && g_phase != Phase::FadeOut) btde::SetPaused(false);
    SetPhase(Phase::Idle, 0);
}

// 切换样式：按下的那一下换到下一种，写回 ini，并在右下角提示。倒带过程中不换
constexpr std::uint32_t kTestStyleKey = 1u << 30;  // 离线测试：g_testKeys 的这一位 = 切换键
bool g_styleDown = false;
bool StyleKeyHeld() {
#ifdef BTD_TEST
    return (g_testKeys.load() & kTestStyleKey) != 0;
#else
    const unsigned vk = Cfg().styleKey;
    return vk && GameForeground() && (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000);
#endif
}
void StyleKeyTick(std::uint64_t now) {
    const bool down = StyleKeyHeld();
    const bool pressed = down && !g_styleDown;
    g_styleDown = down;
    if (!pressed || !Cfg().enabled) return;
    if (g_phase != Phase::Idle && g_phase != Phase::FadeOut) return;
    const Style next = NextStyle(Cfg().style);
    ConfigSetStyle(next);
    g_rw.toastStyle.store(static_cast<int>(next), std::memory_order_relaxed);
    g_rw.toastUntilMs.store(now + 1600, std::memory_order_release);
}

void RewindTick(std::uint64_t now) {
    StyleKeyTick(now);
    const bool held = HotkeyHeld(now);
    const bool pressed = held && !g_prevHeld;
    if (!held && g_prevHeld) g_releaseAt = now;
    g_prevHeld = held;

    btde::Status st;
    btde::GetStatus(st);
    const bool usable = Availability() == Avail::Ok && Recording() && st.recording;

    switch (g_phase) {
        case Phase::Idle: {
            if (!pressed) break;
            if (!usable || g_rw.captureBroken.load(std::memory_order_relaxed)) {
                if (Availability() == Avail::Ok && Rw().inQuest.load(std::memory_order_relaxed)) ShowFail(1, now, 1500);
                break;
            }
            // 至少要有一个比现在早的关键帧、两张画面
            const std::uint32_t k = st.frame ? btde::KeyAtOrBefore(st.frame - 1) : 0xFFFFFFFFu;
            if (k == 0xFFFFFFFFu || g_rw.ringCount.load(std::memory_order_relaxed) < 2) {
                ShowFail(1, now, 1500);
                break;
            }
            g_style = Cfg().style;
            g_rw.style.store(static_cast<int>(g_style), std::memory_order_relaxed);
            g_rw.snapFrame.store(0xFFFFFFFFu, std::memory_order_relaxed);
            g_rw.snapReached.store(false, std::memory_order_relaxed);
            g_rw.failUntilMs.store(0, std::memory_order_relaxed);
            g_doRestore = g_restored = false;
            g_req = 0;
            g_startFrame = st.frame;
            g_minReverseUntil = 0;
            btde::SetPaused(true);
            const bool intro = g_style == Style::BitesTheDust && ClipReady();
            g_rw.introStarted.store(false, std::memory_order_relaxed);
            g_rw.introDone.store(false, std::memory_order_relaxed);
            g_introSound = false;
            g_rw.gen.fetch_add(1, std::memory_order_acq_rel);
            if (intro) {
                SetPhase(Phase::Intro, now);
            } else {
                SetPhase(Phase::Reversing, now);
                SfxRewindStart(g_style);
            }
            Log("[btd] rewind: start at F%u (keys %u, F%u..F%u)%s", st.frame, st.keyCount, st.oldestKey, st.newestKey,
                intro ? ", intro clip first" : "");
            break;
        }

        case Phase::Intro: {
            if (!usable) {
                Abort("became unavailable", now);
                break;
            }
            // 渲染线程开始放视频的那一刻才放它的声音，两边对得上
            if (!g_introSound && g_rw.introStarted.load(std::memory_order_acquire)) {
                g_introSound = true;
                SfxIntroStart();
            }
            const bool done = g_rw.introDone.load(std::memory_order_acquire);
            if (!done && now - g_phaseAt < static_cast<std::uint64_t>(ClipDurationMs()) + 3000) break;
            if (!done) Log("[btd] rewind: intro clip timed out");
            g_minReverseUntil = now + 1000;
            SetPhase(Phase::Reversing, now);
            SfxRewindStart(g_style);
            break;
        }

        case Phase::Reversing: {
            if (!usable) {
                Abort("became unavailable", now);
                break;
            }
            if (held || now < g_minReverseUntil) break;
            // 松手：画面停在哪一帧，就回到不晚于它的最近一个关键帧（画面接着倒过去）
            const std::uint32_t start = g_rw.startFrame.load(std::memory_order_acquire);
            const std::uint32_t cursor = g_rw.cursorFrame.load(std::memory_order_acquire);
            const float fps = MeasuredFps();
            if (start <= cursor || static_cast<float>(start - cursor) < fps * 0.12f) {
                // 只是点了一下：不回退
                g_doRestore = false;
                SetPhase(Phase::Resuming, now);
                break;
            }
            std::uint32_t key = btde::KeyAtOrBefore(cursor);
            if (key == 0xFFFFFFFFu) key = st.oldestKey;
            g_key = key;
            g_rw.snapFrame.store(key, std::memory_order_release);
            g_req = btde::RequestRestore(key);
            if (!g_req) {
                btde::GetStatus(st);
                Abort(st.lastError[0] ? st.lastError : "restore rejected", now);
                break;
            }
            g_doRestore = true;
            SetPhase(Phase::Snapping, now);
            Log("[btd] rewind: F%u -> picture F%u -> key F%u", start, cursor, key);
            break;
        }

        case Phase::Snapping: {
            if (!g_restored) {
                const int r = btde::PollRestore(g_req);
                if (r < 0) {
                    btde::GetStatus(st);
                    g_rw.clearRing.store(true, std::memory_order_release);
                    Abort(st.lastError[0] ? st.lastError : "restore failed", now);
                    break;
                }
                if (r > 0) {
                    g_restored = true;
                    // 回退成功：关键帧之后的画面作废（这一段「没发生过」）
                    g_rw.invalidateAfter.store(g_key, std::memory_order_release);
                    g_rw.rewindCount.fetch_add(1, std::memory_order_relaxed);
                    btde::GetStatus(st);
                    Log("[btd] rewind: restored F%u in %u ms", g_key, st.lastRestoreMs);
                }
            }
            if (!g_restored) {
                if (now - g_phaseAt > 6000) {
                    g_rw.clearRing.store(true, std::memory_order_release);
                    Abort("restore timed out", now);
                }
                break;
            }
            // 等画面倒到关键帧（最多 1.5 秒）
            if (!g_rw.snapReached.load(std::memory_order_acquire) && now - g_phaseAt < 1500) break;
            SetPhase(Phase::Resuming, now);
            break;
        }

        case Phase::Resuming:
            if (!ReadyToResume(now)) break;
            btde::SetPaused(false);
            SfxRewindEnd(g_style, g_doRestore);
            SetPhase(Phase::FadeOut, now);
            break;

        case Phase::FadeOut:
            if (now - g_phaseAt >= 250) SetPhase(Phase::Idle, now);
            break;
    }
}

}  // namespace btd

#ifdef BTD_TEST
extern "C" __declspec(dllexport) void BtdTest_SetKeys(std::uint32_t keys) { btd::g_testKeys.store(keys); }
#endif
