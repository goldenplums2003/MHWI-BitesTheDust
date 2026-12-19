// 败者食尘 独立回退引擎：btd_engine.h 的实现。
//
// 组成（都在同一个静态库里）：
// - boot/：早期分配器隔离（原 mhw_tas_boot.dll），BootAttach 时启动
// - rewind/：关键帧环、恢复流程、线程闸门（原 mhw-tas 的 tas_rewind_* 和 state_runtime/）
// - 这里：主循环等钩子、帧号、暂停寄存器、拍关键帧前后的线程数切换、回退请求
//
// 钩子（RVA 为 15.23）：
//   #27 sMhMain::move          0x01AF2B60  每轮主循环入口（暂停时也走）：回退 → onMainFrame → 拍关键帧
//   #0  sMain::updateTiming    0x0225F9F0  orig 之后读 +0x8F，这一轮真跑模拟才帧号 +1
//   #28 WwiseQueue1::drain     0x02651620  Wwise 线程的协作闸门
//   #18 sNetwork::move         0x022ADAE0  整个放进 boot 的隔离作用域
//   #9  sMhRender::move        0x0229A080  回退后的 TAA / SSLR 历史重置
//   渲染目标池 查找/创建       0x02297150  整个放进隔离作用域（boot 装好后立即挂，见 docs/CRASH_LEAVE_QUEST.md）
//   渲染目标池 移除            0x0229A9E0  同上
//   PeekMessageW 导入表项      0x04C97730  UI 线程闸门（rewind 引擎 Init 时装）
#include "btd_engine.h"

#include "mhw_tas_boot_api.h"
#include "safe_probe.h"
#include "tas_hook.h"
#include "tas_rewind_engine.h"
#include "../boot/boot_free_guard.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

namespace btde_boot {
void Attach(HMODULE hSelf, void (*postBootHook)(std::uintptr_t exeBase) noexcept) noexcept;
void Detach() noexcept;
const MhwTasBootApi* GetApi() noexcept;
}  // namespace btde_boot

namespace btde {
namespace detail {
bool InstallGameHooks();
}
namespace {

using U = std::uint64_t;
using Fn1 = void (*)(std::uintptr_t);
using Fn14 = U (*)(U, U, U, U, U, U, U, U, U, U, U, U, U, U);

// ---- 地址（15.23）----
constexpr std::uint32_t kRvaSMhMainMove = 0x01AF2B60;
constexpr std::uint32_t kRvaMainUpdateTiming = 0x0225F9F0;
constexpr std::uint32_t kRvaWwiseQueue1Drain = 0x02651620;
constexpr std::uint32_t kRvaNetworkMove = 0x022ADAE0;
constexpr std::uint32_t kRvaSMhRenderMove = 0x0229A080;
constexpr std::uint32_t kRvaPoolLookup = 0x02297150;
constexpr std::uint32_t kRvaPoolRemove = 0x0229A9E0;

// sMhMain 字段
constexpr std::size_t kOffWallMs = 0x38;
constexpr std::size_t kOffStepCount = 0x88;
constexpr std::size_t kOffSkip = 0x8C;
constexpr std::size_t kOffPause = 0x8D;
constexpr std::size_t kOffPauseNext = 0x8E;
constexpr std::size_t kOffPausedIdle = 0x8F;  // updateTiming 写：0 = 这一轮跑模拟
constexpr std::size_t kOffThreadsCreated = 0x90;
constexpr std::size_t kOffThreadNum = 0xCC;     // 本轮用的工作线程数（updateTiming 开头从 +0xD0 抄过来）
constexpr std::size_t kOffReqThreadNum = 0xD0;  // 请求的线程数

struct Spec {
    const char* name;
    std::uint32_t rva;
    std::uint8_t len;
    std::uint8_t prologue[16];
};
// 序言字节和 mhw-tas addr/tas_addr_hooks.h 一致（钩子池两项见 src/rt_pool_fix.cpp）
constexpr Spec kSpec27 = {"sMhMain::move", kRvaSMhMainMove, 9,
                          {0x40, 0x53, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xD9, 0xE8, 0x5F, 0xC6, 0x76}};
constexpr Spec kSpec0 = {"sMain::updateTiming", kRvaMainUpdateTiming, 5,
                         {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48, 0x89, 0x7C, 0x24, 0x20, 0x41}};
constexpr Spec kSpec28 = {"WwiseQueue1::drain", kRvaWwiseQueue1Drain, 6,
                          {0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x8B, 0x41, 0x2C, 0x48, 0x8B, 0xD9, 0x39, 0x41, 0x28, 0x0F}};
constexpr Spec kSpec18 = {"sNetwork::move", kRvaNetworkMove, 5,
                          {0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48}};
constexpr Spec kSpec9 = {"sMhRender::move", kRvaSMhRenderMove, 5,
                         {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x56, 0x57, 0x41, 0x56, 0x48, 0x83}};
constexpr Spec kSpecPoolLookup = {"rtpool::lookup", kRvaPoolLookup, 5,
                                  {0x4C, 0x89, 0x4C, 0x24, 0x20, 0x4C, 0x89, 0x44, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10, 0x48}};
constexpr Spec kSpecPoolRemove = {"rtpool::remove", kRvaPoolRemove, 5, {0x48, 0x89, 0x5C, 0x24, 0x08}};

// ---- 全局状态 ----
HMODULE g_self = nullptr;
std::uintptr_t g_exe = 0, g_exeEnd = 0;
std::atomic<bool> g_attached{false};
char g_conflict[96] = {};

SRWLOCK g_lock = SRWLOCK_INIT;  // Start / 装钩子 / lastError
// 选项：回调只在第一次 Start 时定下；数值可以再次 Start 改
std::atomic<void (*)(const char*)> g_logFn{nullptr};
void (*g_onMainFrame)(void*) = nullptr;
void* g_ud = nullptr;
const char* g_diagDir = nullptr;
std::atomic<std::uint32_t> g_keepF{900};
std::atomic<int> g_threadMode{1};
std::uint32_t g_budgetMb = 256, g_intervalF = 30;
std::atomic<bool> g_startRequested{false};
std::atomic<bool> g_hooksOn{false};
std::atomic<int> g_installState{0};  // 0 还没装，1 装好，-1 失败
std::atomic<bool> g_running{false};  // 钩子里做事的总开关
char g_lastError[160] = {};
char g_poolErr[96] = {};  // 钩子池挂载结果（boot 早期还没有日志回调，Start 时补打）
std::atomic<bool> g_poolHooked{false};
std::atomic<bool> g_bootCbDone{false};  // OnBootHooked 跑完（钩子池已处理）

tas::AtomicDetour g_h27, g_h0, g_h28, g_h18, g_h9, g_hLookup, g_hRemove;

tas::TasRewindEngine& Eng() {
    // 不析构：进程退出时别的线程已经没了，析构里等工作线程会卡住
    static tas::TasRewindEngine* e = new tas::TasRewindEngine();
    return *e;
}

// 主线程状态（只在钩子里改，原子是为了 GetStatus）
std::atomic<std::uintptr_t> g_mhMain{0};
std::atomic<std::uint32_t> g_frame{0};
std::atomic<bool> g_recording{false};
std::atomic<bool> g_paused{false};
std::uint8_t g_savedPause[4] = {};  // skip, pause, pauseNext, (pad)
std::int32_t g_savedStep = 0;

// 拍关键帧前临时单线程
bool g_singleArmed = false;
std::uint32_t g_savedThreadNum = 0, g_savedReqThreadNum = 0;
std::uint32_t g_armedIters = 0;
std::uint32_t g_backoffUntil = 0;

// 回退请求
std::atomic<std::uint32_t> g_reqSeq{0};
std::atomic<std::uint32_t> g_reqPending{0};  // 0 = 没有
std::uint32_t g_reqKey = 0;
std::uint32_t g_reqTries = 0;
std::atomic<std::uint32_t> g_reqDone{0};
std::atomic<int> g_reqResult{0};

// 统计
std::atomic<std::uint32_t> g_lastCaptureUs{0};
std::uint64_t g_statT0 = 0;
std::uint32_t g_statCaptures = 0, g_statSingleFrames = 0, g_statRestores = 0;
double g_statSumMs = 0, g_statMaxMs = 0;

// 看门狗
// #27 里看 #0：seen0 = 上次看到的 #0 计数，mark27 = 那时 #27 的计数；#0 里反过来
std::uint64_t g_ticks27 = 0, g_ticks0 = 0;
std::uint64_t g_seen0 = 0, g_mark27 = 0, g_seen27 = 0, g_mark0 = 0;
std::uint32_t g_rechain27 = 0, g_rechain0 = 0;

void Logf(const char* fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
void Logf(const char* fmt, ...) {
    void (*log)(const char*) = g_logFn.load(std::memory_order_acquire);
    if (!log) return;
    char buf[512];
    int n = std::snprintf(buf, sizeof buf, "[btde] ");
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf + n, sizeof buf - n, fmt, ap);
    va_end(ap);
    log(buf);
}

void LogThunk(const char* line) {
    void (*log)(const char*) = g_logFn.load(std::memory_order_acquire);
    if (log) log(line);
}

void SetError(const char* fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
void SetError(const char* fmt, ...) {
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    AcquireSRWLockExclusive(&g_lock);
    std::memcpy(g_lastError, buf, sizeof buf);
    ReleaseSRWLockExclusive(&g_lock);
    Logf("%s", buf);
}

const MhwTasBootApi* Api() { return btde_boot::GetApi(); }

std::uint64_t NowMs() { return GetTickCount64(); }

// ---- sMhMain 读写 ----
template <class T>
bool Rd(std::uintptr_t a, T& v) { return probe::Read(a, v); }
template <class T>
bool Wr(std::uintptr_t a, T v) { return probe::Write(reinterpret_cast<void*>(a), &v, sizeof v); }

bool ValidPtr(std::uintptr_t p) { return p >= 0x10000 && p < 0x7FFFFFFF0000ull && (p & 7) == 0; }

void WritePauseRegs(std::uintptr_t m, std::uint8_t skip, std::uint8_t pause, std::uint8_t pauseNext, std::int32_t step) {
    Wr<std::int32_t>(m + kOffStepCount, step);
    Wr<std::uint8_t>(m + kOffPauseNext, pauseNext);
    Wr<std::uint8_t>(m + kOffSkip, skip);
    Wr<std::uint8_t>(m + kOffPause, pause);
}

void ArmSingle(std::uintptr_t m) {
    if (g_singleArmed || !ValidPtr(m)) return;
    std::uint32_t cur = 0, req = 0;
    if (!Rd(m + kOffThreadNum, cur) || !Rd(m + kOffReqThreadNum, req)) return;
    g_savedThreadNum = (cur >= 1 && cur <= 64) ? cur : ((req >= 1 && req <= 64) ? req : 1);
    g_savedReqThreadNum = (req >= 1 && req <= 64) ? req : g_savedThreadNum;
    g_singleArmed = true;
    g_armedIters = 0;
    // updateTiming 开头会把 +0xD0 抄到 +0xCC，所以这一轮就是单线程
    Wr<std::uint32_t>(m + kOffReqThreadNum, 1);
}

void DisarmSingle(std::uintptr_t m) {
    if (!g_singleArmed) return;
    g_singleArmed = false;
    if (!ValidPtr(m)) return;
    Wr<std::uint32_t>(m + kOffReqThreadNum, g_savedReqThreadNum);
    std::uint8_t created = 0;
    if (Rd(m + kOffThreadsCreated, created) && created) Wr<std::uint32_t>(m + kOffThreadNum, g_savedThreadNum);
}

// 回退会把 sMhMain 的字段也改回关键帧时的值（它在被回退的内存里）。计时、暂停、线程数这几块要保持现在的值：
// 上一帧的 QPC（+0x80）回到旧值，下一帧 delta 会变成“从关键帧到现在”；暂停寄存器回到旧值会直接解除暂停。
// 游戏时间 +0x40 不动，跟着模拟状态回去。
struct MainLive {
    struct Span { std::size_t off, len; };
    static constexpr Span kSpans[] = {
        {kOffWallMs, 8},       // 墙钟（每帧按 QPC 重算）
        {0x48, 0x94 - 0x48},   // 起始 QPC、墙钟帧、目标/限制帧率、平均帧率、限帧累计、上一帧 QPC、步进、暂停寄存器
        {kOffThreadNum, 8},    // +0xCC / +0xD0 线程数
        {0xAF600, 0x78},       // 帧率统计和 QPC 频率
    };
    std::uint8_t buf[8 + 0x4C + 8 + 0x78] = {};
    bool ok = false;
    void Save(std::uintptr_t m) {
        ok = false;
        if (!ValidPtr(m)) return;
        std::size_t p = 0;
        for (const Span& s : kSpans) {
            if (!probe::Copy(buf + p, reinterpret_cast<const void*>(m + s.off), s.len)) return;
            p += s.len;
        }
        ok = true;
    }
    void Restore(std::uintptr_t m) const {
        if (!ok) return;
        std::size_t p = 0;
        for (const Span& s : kSpans) {
            probe::Write(reinterpret_cast<void*>(m + s.off), buf + p, s.len);
            p += s.len;
        }
    }
};

// ---- 看门狗：#27 和 #0 互相看，对方连续 60 轮没动且补丁被别人盖掉，就重新挂（叠在对方钩子上）----
void Rechain(tas::AtomicDetour& h, const Spec& s, const void* detour, std::uint32_t& attempts) {
    if (attempts >= 4 || h.MatchesInstalledPatchAtSite()) return;
    ++attempts;
    char err[256] = {};
    (void)h.Uninstall(50);
    const bool ok = h.Install(g_exe + s.rva, s.prologue, s.len, detour, err, sizeof err, true);
    Logf("watchdog: %s orphaned, rechain %s (%u/4)%s%s", s.name, ok ? "ok" : "FAILED", attempts, ok ? "" : ": ",
         ok ? "" : err);
}

// ---- 主循环 ----
void LogStats(std::uint64_t now) {
    if (g_statT0 == 0) { g_statT0 = now; return; }
    if (now - g_statT0 < 10000) return;
    if (g_statCaptures || g_statSingleFrames || g_statRestores) {
        const tas::TasRewindRingStats rs = Eng().CachedRingStats();
        Logf("10s: captures=%u avg=%.2fms max=%.2fms singleThreadFrames=%u restores=%u keys=%u [%u..%u] used=%lluMB frame=%u",
             g_statCaptures, g_statCaptures ? g_statSumMs / g_statCaptures : 0.0, g_statMaxMs, g_statSingleFrames,
             g_statRestores, rs.keyframeCount, rs.oldestFrame, rs.newestFrame,
             static_cast<unsigned long long>(rs.totalUsedBytes >> 20), g_frame.load());
    }
    g_statT0 = now;
    g_statCaptures = g_statSingleFrames = g_statRestores = 0;
    g_statSumMs = g_statMaxMs = 0;
}

void FinishRestore(int result) {
    g_reqResult.store(result);
    g_reqDone.store(g_reqPending.load());
    g_reqPending.store(0);
    g_reqTries = 0;
}

void ProcessRestore(std::uintptr_t m, std::uint32_t tid) {
    const bool single = g_threadMode.load(std::memory_order_relaxed) == 1;
    if (!g_paused.load()) {
        SetError("回退失败：执行时没有暂停");
        FinishRestore(-1);
        return;
    }
    ++g_reqTries;
    if (single) {
        std::uint32_t tNum = 0;
        Rd(m + kOffThreadNum, tNum);
        if (tNum != 1) {
            ArmSingle(m);  // 这一轮 updateTiming 之后生效，下一轮再试
            if (g_reqTries > 30) {
                DisarmSingle(m);
                SetError("回退失败：工作线程数没能切到 1（sMain+0xCC=%u）", tNum);
                FinishRestore(-1);
            }
            return;
        }
    }
    MainLive live;
    live.Save(m);
    std::string err;
    bool memRestored = false;
    const std::uint32_t from = g_frame.load();
    const bool ok = Eng().ExecuteRestoreToKeyframe(m, tid, from, g_reqKey, single, &err, &memRestored);
    if (memRestored) live.Restore(m);
    if (!ok && !memRestored && err == "NOT_QUIESCENT_AT_RESTORE" && g_reqTries <= 60) return;  // 下一轮再试
    DisarmSingle(m);
    if (ok) {
        g_frame.store(g_reqKey);
        ++g_statRestores;
        FinishRestore(1);
        return;
    }
    if (memRestored) {
        SetError("回退失败（内存已部分改写，关键帧已清空）：%s", err.c_str());
    } else {
        SetError("回退失败：%s", err.c_str());
    }
    FinishRestore(-1);
}

void CaptureStep(std::uintptr_t m, std::uint32_t tid) {
    tas::TasRewindEngine& e = Eng();
    const bool single = g_threadMode.load(std::memory_order_relaxed) == 1;
    const std::uint32_t frame = g_frame.load();
    const tas::RewindCaptureTick t = e.OnActiveFramePre(m, tid, frame, single);
    if (t.captured) {
        const double ms = t.captureUs / 1000.0;
        g_lastCaptureUs.store(t.captureUs);
        ++g_statCaptures;
        g_statSumMs += ms;
        if (ms > g_statMaxMs) g_statMaxMs = ms;
        e.TrimToWindow(g_keepF.load(std::memory_order_relaxed));
        DisarmSingle(m);
        return;
    }
    if (!single) return;
    if (t.due) {
        if (frame < g_backoffUntil) return;
        if (!g_singleArmed) {
            ArmSingle(m);
        } else if (++g_armedIters > 30) {
            // 一直拍不成（加载、Wwise 忙……）：先恢复多线程，过一会儿再试
            DisarmSingle(m);
            g_backoffUntil = frame + 10;
        }
        return;
    }
    if (e.IsCaptureDueAt(frame + 1)) {
        if (frame + 1 >= g_backoffUntil) ArmSingle(m);  // 下一帧该拍：这一帧先切单线程
    } else {
        DisarmSingle(m);
    }
}

void Hook27(std::uintptr_t m);
void Hook0(std::uintptr_t m);

void OnMainPre(std::uintptr_t m) {
    const std::uint32_t tid = GetCurrentThreadId();
    g_mhMain.store(m);
    const std::uint64_t t27 = ++g_ticks27;
    if (g_ticks0 != g_seen0) {
        g_seen0 = g_ticks0;
        g_mark27 = t27;
    } else if (t27 - g_mark27 >= 60) {  // #27 走了 60 轮，#0 一次没进
        g_mark27 = t27;
        Rechain(g_h0, kSpec0, reinterpret_cast<const void*>(&Hook0), g_rechain0);
    }

    tas::TasRewindEngine& e = Eng();
    const bool ready = e.IsInited() && ValidPtr(m);
    if (ready) {
        // 暂停期间别人把寄存器改回去了就再写一次
        if (g_paused.load()) {
            std::uint8_t skip = 0, next = 0;
            if (Rd(m + kOffSkip, skip) && Rd(m + kOffPauseNext, next) && (skip != 1 || next != 1))
                WritePauseRegs(m, 1, 0, 1, 0);
        }
        if (g_reqPending.load()) ProcessRestore(m, tid);
    }
    if (g_onMainFrame) g_onMainFrame(g_ud);
    if (ready) {
        if (g_recording.load() && !g_paused.load() && !g_reqPending.load()) {
            CaptureStep(m, tid);
        } else if (!g_reqPending.load()) {
            e.DrainPendingMainThreadOps();
            DisarmSingle(m);
        }
    }
    LogStats(NowMs());
}

void Hook27(std::uintptr_t m) {
    tas::AtomicDetour::ScopedCall cg(g_h27);
    const Fn1 orig = g_h27.Original<Fn1>();
    if (!orig) return;
    if (g_running.load(std::memory_order_acquire) && !g_h27.IsShuttingDown()) OnMainPre(m);
    orig(m);
}

void Hook0(std::uintptr_t m) {
    tas::AtomicDetour::ScopedCall cg(g_h0);
    const Fn1 orig = g_h0.Original<Fn1>();
    if (!orig) return;
    const bool run = g_running.load(std::memory_order_acquire) && !g_h0.IsShuttingDown();
    if (run) {
        const std::uint64_t t0 = ++g_ticks0;
        if (g_ticks27 != g_seen27) {
            g_seen27 = g_ticks27;
            g_mark0 = t0;
        } else if (t0 - g_mark0 >= 60) {  // #0 走了 60 轮，#27 一次没进
            g_mark0 = t0;
            Rechain(g_h27, kSpec27, reinterpret_cast<const void*>(&Hook27), g_rechain27);
        }
        if (g_singleArmed && ValidPtr(m)) Wr<std::uint32_t>(m + kOffReqThreadNum, 1);  // 别人改回去也压住
    }
    orig(m);
    if (run && ValidPtr(m)) {
        std::uint8_t idle = 1;
        if (Rd(m + kOffPausedIdle, idle) && idle == 0) {
            g_frame.fetch_add(1);
            if (g_singleArmed) ++g_statSingleFrames;
            // 回退后第一帧真跑模拟时再重置 TAA3 历史（暂停期间重置会被渲染冲掉）
            tas::ConsumeActiveTaa3ResetSEH(g_exe);
        }
    }
}

void Hook28(std::uintptr_t q) {
    tas::AtomicDetour::ScopedCall cg(g_h28);
    const Fn1 orig = g_h28.Original<Fn1>();
    if (!orig) return;
    if (g_running.load(std::memory_order_acquire) && !g_h28.IsShuttingDown() && Eng().IsInited())
        Eng().OnWwiseQ1DrainPre();
    orig(q);
}

void Hook18(std::uintptr_t n) {
    tas::AtomicDetour::ScopedCall cg(g_h18);
    const Fn1 orig = g_h18.Original<Fn1>();
    if (!orig) return;
    const MhwTasBootApi* api = Api();
    api->EnterSideArena();
    orig(n);
    api->LeaveSideArena();
}

void Hook9(std::uintptr_t r) {
    tas::AtomicDetour::ScopedCall cg(g_h9);
    const Fn1 orig = g_h9.Original<Fn1>();
    if (!orig) return;
    // 不能整个放进隔离作用域：sMhRender::move 里会建、毁要随回退的模拟对象（见 mhw-tas Hook_SMhRenderMove）
    if (g_running.load(std::memory_order_acquire) && !g_h9.IsShuttingDown())
        tas::ConsumePostSceneTemporalHistoryResetsSEH(g_exe);
    orig(r);
}

// 查找函数最多读到第 12 个参数；多转发两个无害（读的是调用方栈帧里本来就可读的内存）
U HookPoolLookup(U a, U b, U c, U d, U e, U f, U g, U h, U i, U j, U k, U l, U m, U n) {
    tas::AtomicDetour::ScopedCall cg(g_hLookup);
    const Fn14 orig = g_hLookup.Original<Fn14>();
    const MhwTasBootApi* api = Api();
    api->EnterSideArena();
    const U r = orig(a, b, c, d, e, f, g, h, i, j, k, l, m, n);
    api->LeaveSideArena();
    return r;
}

U HookPoolRemove(U a, U b, U c, U d, U e, U f, U g, U h, U i, U j, U k, U l, U m, U n) {
    tas::AtomicDetour::ScopedCall cg(g_hRemove);
    const Fn14 orig = g_hRemove.Original<Fn14>();
    const MhwTasBootApi* api = Api();
    api->EnterSideArena();
    const U r = orig(a, b, c, d, e, f, g, h, i, j, k, l, m, n);
    api->LeaveSideArena();
    return r;
}

std::uintptr_t ImageEnd(std::uintptr_t base) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    return base + nt->OptionalHeader.SizeOfImage;
}

bool InstallOne(tas::AtomicDetour& h, const Spec& s, const void* detour, char* err, std::size_t cap) {
    char e[200] = {};
    if (h.Install(g_exe + s.rva, s.prologue, s.len, detour, e, sizeof e, true)) return true;
    std::snprintf(err, cap, "%s: %s", s.name, e);
    return false;
}

// boot 装好后立即调用（游戏 CRT 初始化里，或 DllMain 里——exe 已解壳时）
void OnBootHooked(std::uintptr_t exeBase) noexcept {
    g_exe = exeBase;
    g_exeEnd = ImageEnd(exeBase);
    tas::ReserveHookArena(exeBase + kRvaSMhMainMove, exeBase + kRvaWwiseQueue1Drain);  // 所有钩子点的最低、最高
    char err[96] = {};
    const bool a = InstallOne(g_hLookup, kSpecPoolLookup, reinterpret_cast<const void*>(&HookPoolLookup), err, sizeof err);
    const bool b = a && InstallOne(g_hRemove, kSpecPoolRemove, reinterpret_cast<const void*>(&HookPoolRemove), err,
                                   sizeof err);
    if (!b) std::memcpy(g_poolErr, err, sizeof err);
    g_poolHooked.store(a && b);
    // 和 Start 互相看对方的标志（都是顺序一致的原子），至少一边会去装；InstallGameHooks 自己保证只装一次
    g_bootCbDone.store(true);
    if (g_startRequested.load()) detail::InstallGameHooks();
}

}  // namespace

// 装一次：boot 回调里（Start 已经来过）或 Start 里（boot 已经装好）
bool detail::InstallGameHooks() {
    static bool done = false;
    AcquireSRWLockExclusive(&g_lock);
    if (done) {
        ReleaseSRWLockExclusive(&g_lock);
        return g_installState.load() >= 0;  // 另一边正在装或已装好
    }
    done = true;
    const std::uint32_t budgetMb = g_budgetMb, budgetIntervalF = g_intervalF;
    ReleaseSRWLockExclusive(&g_lock);

    if (!g_poolHooked.load()) {
        // 不挂这两个，回退过以后离开任务会崩（docs/CRASH_LEAVE_QUEST.md）
        SetError("渲染目标池钩子没装上，引擎没有启用：%s", g_poolErr);
        g_installState.store(-1);
        return false;
    }

    tas::TasRewindEngine& e = Eng();
    e.Init(g_exe, g_exeEnd, Api(), &LogThunk, g_diagDir);
    tas::TasRewindConfig cfg;
    cfg.enabled = true;
    cfg.keyframeIntervalF = tas::ClampRewindIntervalF(budgetIntervalF);
    cfg.ramBudgetMb = tas::ClampRewindBudgetMb(budgetMb);
    cfg.diagScan = false;
    e.SetConfig(cfg);

    char err[160] = {};
    bool ok = InstallOne(g_h0, kSpec0, reinterpret_cast<const void*>(&Hook0), err, sizeof err) &&
              InstallOne(g_h28, kSpec28, reinterpret_cast<const void*>(&Hook28), err, sizeof err) &&
              InstallOne(g_h18, kSpec18, reinterpret_cast<const void*>(&Hook18), err, sizeof err) &&
              InstallOne(g_h9, kSpec9, reinterpret_cast<const void*>(&Hook9), err, sizeof err) &&
              InstallOne(g_h27, kSpec27, reinterpret_cast<const void*>(&Hook27), err, sizeof err);
    // 只装上一部分时总开关不开：已装的钩子只转调原函数
    g_running.store(ok, std::memory_order_release);
    g_hooksOn.store(ok);
    g_installState.store(ok ? 1 : -1);
    if (!ok) {
        SetError("钩子安装失败，引擎没有启用：%s", err);
    } else {
        Logf("hooks installed (#27 #0 #28 #18 #9 rtpool), interval=%u budget=%uMB keep=%u threadMode=%d",
             cfg.keyframeIntervalF, cfg.ramBudgetMb, g_keepF.load(), g_threadMode.load());
    }
    return ok;
}

namespace {
bool FileExistsW(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// 和 mhw-tas 的两个分配器钩子来源冲突：插件目录里有 boot 或 rng_tas，或者已经加载
const char* FindConflict() {
    if (GetModuleHandleW(L"mhw_tas_boot.dll")) return "mhw_tas_boot.dll";
    if (GetModuleHandleW(L"rng_tas.dll")) return "rng_tas.dll";
    wchar_t exe[MAX_PATH * 2] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
    if (n == 0 || n >= MAX_PATH * 2) return nullptr;
    std::wstring dir(exe, n);
    const std::size_t slash = dir.find_last_of(L"\\/");
    dir = (slash == std::wstring::npos) ? L"." : dir.substr(0, slash);
    if (FileExistsW(dir + L"\\nativePC\\plugins\\mhw_tas_boot.dll")) return "nativePC\\plugins\\mhw_tas_boot.dll";
    if (FileExistsW(dir + L"\\nativePC\\plugins\\mhw_rng\\rng_tas.dll")) return "nativePC\\plugins\\mhw_rng\\rng_tas.dll";
    return nullptr;
}
}  // namespace

bool BootAttach(void* hModule) {
    if (g_attached.load()) return true;
    if (const char* c = FindConflict()) {
        std::snprintf(g_conflict, sizeof g_conflict, "%s", c);
        return false;
    }
    g_self = static_cast<HMODULE>(hModule);
    // 分配器、主循环的钩子都指向本模块，卸载就崩：钉住，FreeLibrary 不再卸载（之后不会再有 lpReserved == nullptr 的 DETACH）
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                       reinterpret_cast<LPCWSTR>(&BootAttach), &pinned);
    g_attached.store(true);
    btde_boot::Attach(g_self, &OnBootHooked);
    return true;
}

bool Start(std::uintptr_t exeBase, const Options& opt) {
    AcquireSRWLockExclusive(&g_lock);
    const bool again = g_startRequested.load();
    if (!again) {
        g_logFn.store(opt.log, std::memory_order_release);
        g_onMainFrame = opt.onMainFrame;
        g_ud = opt.ud;
        g_diagDir = opt.diagDir;
    }
    g_budgetMb = opt.budgetMb;
    g_intervalF = opt.intervalF;
    g_keepF.store(opt.keepF);
    g_threadMode.store(opt.captureThreadMode == 0 ? 0 : 1);
    ReleaseSRWLockExclusive(&g_lock);
    if (again) {
        // 再次调用：只更新数值（回调不变）
        if (Eng().IsInited()) {
            tas::TasRewindConfig cfg = Eng().GetConfig();
            cfg.keyframeIntervalF = tas::ClampRewindIntervalF(opt.intervalF);
            cfg.ramBudgetMb = tas::ClampRewindBudgetMb(opt.budgetMb);
            Eng().SetConfig(cfg);
        }
        return g_installState.load() >= 0;
    }
    if (!g_attached.load()) {
        SetError(g_conflict[0] ? "和 %s 冲突，引擎没有启用" : "%s", g_conflict[0] ? g_conflict : "BootAttach 没有调用");
        return false;
    }
    if (exeBase && g_exe && exeBase != g_exe) Logf("WARNING: exeBase 0x%llx != boot exe 0x%llx",
                                                   static_cast<unsigned long long>(exeBase),
                                                   static_cast<unsigned long long>(g_exe));
    MhwTasBootStatus bs{};
    bs.structSize = sizeof bs;
    Api()->GetStatus(&bs);
    if (bs.tooLate || (!bs.bootHooked && bs.initError[0])) {
        SetError("早期分配器隔离没有生效：%s", bs.initError[0] ? bs.initError : "加载太晚");
        return false;
    }
    g_startRequested.store(true);
    if (g_bootCbDone.load()) return detail::InstallGameHooks();
    Logf("start deferred until the game is unpacked");
    return true;  // OnBootHooked 里装
}

void Stop() {
    g_running.store(false, std::memory_order_release);
    tas::AtomicDetour* hs[] = {&g_h27, &g_h0, &g_h28, &g_h18, &g_h9};
    for (tas::AtomicDetour* h : hs)
        if (h->IsInstalled()) h->Uninstall(500);
    g_hooksOn.store(false);
    g_installState.store(-1);  // 停了就不再启动
    if (g_reqPending.load()) FinishRestore(-1);
    const std::uintptr_t m = g_mhMain.load();
    if (ValidPtr(m)) {
        if (g_paused.exchange(false)) WritePauseRegs(m, g_savedPause[2], 0, g_savedPause[2], 0);
        DisarmSingle(m);
    }
    g_recording.store(false);
    if (Eng().IsInited()) Eng().Shutdown();
    // 渲染目标池两个钩子不卸：池子里已经有隔离作用域里分配的对象
}

std::uint32_t TakeBadFrees(BadFree* out, std::uint32_t cap, std::uint64_t* ioSeen, std::uint64_t* total) {
    tas_boot::BadFreeRecord r[16];
    if (cap > 16U) cap = 16U;
    const std::uint32_t n = tas_boot::TakeBadFrees(r, cap, ioSeen, total);
    for (std::uint32_t i = 0; i < n; ++i) {
        out[i].ptr = r[i].ptr;
        out[i].caller = r[i].caller;
        out[i].h28 = r[i].h28;
        out[i].h2c = r[i].h2c;
        out[i].state = r[i].state;
        out[i].tid = r[i].tid;
    }
    return n;
}

void GetStatus(Status& s) {
    s = Status{};
    MhwTasBootStatus bs{};
    if (g_attached.load()) {
        bs.structSize = sizeof bs;
        Api()->GetStatus(&bs);
    }
    tas::TasRewindEngine& e = Eng();
    s.boot = bs.bootHooked && !bs.tooLate;
    s.hooks = g_hooksOn.load();
    s.dx12 = bs.isD3D12 || (e.IsInited() && e.IsD3D12());
    s.recording = g_recording.load();
    s.paused = g_paused.load();
    s.restoring = g_reqPending.load() != 0;
    s.frame = g_frame.load();
    if (e.IsInited()) {
        const tas::TasRewindRingStats rs = e.CachedRingStats();
        s.keyCount = rs.keyframeCount;
        s.oldestKey = rs.keyframeCount ? rs.oldestFrame : 0xFFFFFFFFu;
        s.newestKey = rs.keyframeCount ? rs.newestFrame : 0xFFFFFFFFu;
        s.usedMb = static_cast<std::uint32_t>(rs.totalUsedBytes >> 20);
        s.budgetMb = e.GetConfig().ramBudgetMb;
        s.lastRestoreMs = e.LastRestoreMs();
    } else {
        s.oldestKey = s.newestKey = 0xFFFFFFFFu;
    }
    s.lastCaptureUs = g_lastCaptureUs.load();
    std::memcpy(s.conflict, g_conflict, sizeof s.conflict);
    AcquireSRWLockShared(&g_lock);
    std::memcpy(s.lastError, g_lastError, sizeof s.lastError);
    ReleaseSRWLockShared(&g_lock);
}

void SetRecording(bool on) {
    if (g_recording.exchange(on) == on) return;
    if (!on) {
        // 排到主循环入口做（和拍帧、回退不会交错）；排上以后 KeyAtOrBefore 立即返回“没有”
        if (Eng().IsInited()) Eng().EnqueueClearAll("recording_off");
        DisarmSingle(g_mhMain.load());
    }
    Logf("recording %s @F%u", on ? "on" : "off", g_frame.load());
}

void SetPaused(bool on) {
    const std::uintptr_t m = g_mhMain.load();
    if (!ValidPtr(m)) return;
    if (on && !g_paused.load()) {
        Rd(m + kOffSkip, g_savedPause[0]);
        Rd(m + kOffPause, g_savedPause[1]);
        Rd(m + kOffPauseNext, g_savedPause[2]);
        Rd(m + kOffStepCount, g_savedStep);
        WritePauseRegs(m, 1, 0, 1, 0);
        g_paused.store(true);
        if (!g_reqPending.load()) DisarmSingle(m);
    } else if (!on && g_paused.load()) {
        // 我们暂停之前游戏自己没暂停时这里写回的就是 0
        WritePauseRegs(m, g_savedPause[2], 0, g_savedPause[2], 0);
        g_paused.store(false);
    }
}

std::uint32_t KeyAtOrBefore(std::uint32_t frame) {
    if (!Eng().IsInited()) return 0xFFFFFFFFu;
    return Eng().KeyframeAtOrBefore(frame);
}

std::uint32_t RequestRestore(std::uint32_t key) {
    tas::TasRewindEngine& e = Eng();
    if (!e.IsInited() || !g_running.load()) { SetError("回退被拒绝：引擎没有启动"); return 0; }
    if (!g_paused.load()) { SetError("回退被拒绝：没有暂停"); return 0; }
    if (g_reqPending.load()) { SetError("回退被拒绝：上一次回退还没执行完"); return 0; }
    if (!e.IsReady()) { SetError("回退被拒绝：%s", e.IsD3D12() ? "DX12 不支持" : "早期分配器隔离没有生效"); return 0; }
    if (key == 0xFFFFFFFFu || e.KeyframeAtOrBefore(key) != key) {
        SetError("回退被拒绝：没有帧号 %u 的关键帧", key);
        return 0;
    }
    std::uint32_t id = g_reqSeq.fetch_add(1) + 1;
    if (id == 0) id = g_reqSeq.fetch_add(1) + 1;
    g_reqKey = key;
    g_reqTries = 0;
    g_reqPending.store(id);
    if (g_threadMode.load(std::memory_order_relaxed) == 1) ArmSingle(g_mhMain.load());  // 下一轮入口前生效
    return id;
}

int PollRestore(std::uint32_t req) {
    if (req == 0) return -1;
    if (g_reqPending.load() == req) return 0;
    if (g_reqDone.load() == req) return g_reqResult.load();
    return -1;
}

void Clear(const char* reason) {
    if (Eng().IsInited()) Eng().EnqueueClearAll(reason ? reason : "clear");
}

}  // namespace btde
