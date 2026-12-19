// 会话（主线程）：进出任务时开关关键帧录制；联机时停用
// 地址：sQuest/sMhArea/sPlayer 取自 mhw-rng 的 mhw_1523_world.h，sNetwork 与玩家数组取自 mhw-tas 的
// tas_addr_engine.h / tas_addr_entities.h（均 MIT）。读内存一律走 probe，地址错了也只是读不到。
#include <windows.h>

#include <cstdio>

#include "btd_core.h"
#include "btd_engine.h"
#include "safe_probe.h"

namespace btd {
namespace {

// 世界状态
constexpr std::uintptr_t kRvaSQuest = 0x0500ED30;
constexpr std::uintptr_t kOffQuestState = 0x38, kOffQuestId = 0x4C, kOffQuestCategory = 0x54, kOffQuestResult = 0x58;
constexpr std::uintptr_t kRvaSPlayer = 0x0500CDA0, kOffSPlayerLocalUnit = 0x80;
constexpr std::uintptr_t kOffUnitValidMask = 0x0C;
constexpr std::uintptr_t kRvaSMhArea = 0x051C42B8, kOffAreaIsVillage = 0xD2EA;
// 联机
constexpr std::uintptr_t kRvaSNetwork = 0x051C46B8;
constexpr std::uintptr_t kOffNetworkQuestSession = 0x258, kOffSessionWrapperDb = 0x10;
constexpr std::uintptr_t kOffDbMemberCount = 0x6574, kOffDbHostIdx = 0xBFE8, kOffDbSelfIdx = 0xBFEC,
                         kOffDbOnlineFlags = 0xBFF0;
constexpr std::uintptr_t kRvaSPlayerInstance = 0x0500ECA0, kOffSPlayerGlobalArr = 0xAE48, kOffSPlayerGlobalCnt = 0xAEC8;
constexpr std::uintptr_t kOffPlMainFlags = 0x8938;

bool UserPtr(std::uintptr_t p) { return p >= 0x10000 && p < 0x00007FFFFFFF0000ull && (p & 7) == 0; }

template <class T>
bool Rd(std::uintptr_t addr, T& out) {
    return probe::Read(addr, out);
}
bool RdPtr(std::uintptr_t addr, std::uintptr_t& out) { return Rd(addr, out) && UserPtr(out); }

struct World {
    bool inQuest = false;  // 在任务里（含读图、结算）
    bool playing = false;  // 任务进行中（state 2/3，没结束）
    bool village = false;
    bool localPlayer = false;
    std::uint32_t questId = 0;
    bool multiplayer = false;
    std::uint32_t members = 0;
};

#ifdef BTD_TEST
bool g_testWorldOn = false;
World g_testWorld;
#endif

World ReadWorld() {
#ifdef BTD_TEST
    if (g_testWorldOn) return g_testWorld;
#endif
    World w;
    const std::uintptr_t base = ExeBase();
    if (!base) return w;
    std::uintptr_t q = 0;
    if (RdPtr(base + kRvaSQuest, q)) {
        std::uint32_t st = 0, id = 0, cat = 0, res = 0;
        if (Rd(q + kOffQuestState, st) && Rd(q + kOffQuestId, id) && Rd(q + kOffQuestCategory, cat) &&
            Rd(q + kOffQuestResult, res)) {
            w.questId = id;
            w.inQuest = (st - 2u) <= 10u && cat >= 2u;
            const bool ended = (st >= 4 && st <= 12) || cat == 3 || cat == 5 || cat == 6 || cat == 7 ||
                               (res >= 4 && res <= 7);
            w.playing = w.inQuest && (st == 2 || st == 3) && !ended;
        }
    }
    std::uintptr_t area = 0;
    std::uint8_t vil = 0;
    if (RdPtr(base + kRvaSMhArea, area) && Rd(area + kOffAreaIsVillage, vil)) w.village = vil != 0;
    std::uintptr_t sp = 0, up = 0;
    std::uint32_t mask = 0;
    if (RdPtr(base + kRvaSPlayer, sp) && RdPtr(sp + kOffSPlayerLocalUnit, up) && Rd(up + kOffUnitValidMask, mask))
        w.localPlayer = (mask & 0x0E) != 0;

    // 联机信号 1：任务会话（4 人）在线且有别人，或者自己不是房主
    std::uintptr_t net = 0, wrap = 0, db = 0;
    if (RdPtr(base + kRvaSNetwork, net) && RdPtr(net + kOffNetworkQuestSession, wrap) &&
        RdPtr(wrap + kOffSessionWrapperDb, db)) {
        std::uint8_t flags = 0;
        std::uint32_t cnt = 0, host = 0, self = 0;
        if (Rd(db + kOffDbOnlineFlags, flags) && (flags & 1) && Rd(db + kOffDbMemberCount, cnt) &&
            Rd(db + kOffDbHostIdx, host) && Rd(db + kOffDbSelfIdx, self)) {
            w.members = cnt;
            const bool guest = cnt >= 1 && host <= 15 && self <= 15 && host != self;
            if ((cnt > 1 && cnt <= 16) || guest) w.multiplayer = true;
        }
    }
    // 联机信号 2：任务地图里有别的活着的猎人（集会所里不看）
    if (w.inQuest && !w.village) {
        std::uintptr_t spl = 0;
        std::uint32_t cnt = 0;
        if (RdPtr(base + kRvaSPlayerInstance, spl) && Rd(spl + kOffSPlayerGlobalCnt, cnt)) {
            if (cnt > 4) cnt = 4;
            unsigned alive = 0, local = 0, remote = 0;
            for (std::uint32_t i = 0; i < cnt; ++i) {
                std::uintptr_t p = 0;
                std::uint32_t m = 0;
                std::uint8_t f = 0;
                if (!RdPtr(spl + kOffSPlayerGlobalArr + i * 8, p) || !Rd(p + kOffUnitValidMask, m) || !(m & 0x0E))
                    continue;
                ++alive;
                if (Rd(p + kOffPlMainFlags, f) && (f & 1)) ++local;
                else ++remote;
            }
            if (alive > 1 && local > 0 && remote > 0) w.multiplayer = true;
        }
    }
    return w;
}

bool g_recording = false;
bool g_onlineLatched = false;  // 本次任务里联机过：整局停用
std::uint32_t g_questId = 0;
std::uint64_t g_wantSince = 0, g_unwantSince = 0;
bool g_wasInQuest = false;
std::atomic<int> g_avail{static_cast<int>(Avail::NoBoot)};

// 引擎拦下的无效释放（回退留下的悬垂指针，见 engine/boot/boot_free_guard.h）：记到日志，最多 40 条
std::uint64_t g_badFreeSeen = 0;
int g_badFreeLogged = 0;
void LogBadFrees() {
    btde::BadFree r[8];
    std::uint64_t total = 0;
    const std::uint32_t n = btde::TakeBadFrees(r, 8, &g_badFreeSeen, &total);
    const std::uintptr_t exe = ExeBase();
    for (std::uint32_t i = 0; i < n && g_badFreeLogged < 40; ++i, ++g_badFreeLogged) {
        static const char* const kWhy[] = {"ok", "already freed", "bad shard", "unreadable header"};
        const char* why = r[i].state < 4 ? kWhy[r[i].state] : "?";
        char from[40];
        if (exe && r[i].caller >= exe && r[i].caller - exe < 0x6000000)
            std::snprintf(from, sizeof from, "exe+0x%llx", static_cast<unsigned long long>(r[i].caller - exe));
        else
            std::snprintf(from, sizeof from, "%016llx", static_cast<unsigned long long>(r[i].caller));
        Log("[btd] guard: blocked invalid free %016llx (%s, hdr %08x %08x, thread %u) from %s, total %llu",
            static_cast<unsigned long long>(r[i].ptr), why, r[i].h28, r[i].h2c, r[i].tid, from,
            static_cast<unsigned long long>(total));
    }
}

void StopRecording(const char* why) {
    if (!g_recording) return;
    btde::SetRecording(false);
    g_recording = false;
    Rw().clearRing.store(true, std::memory_order_release);
    Log("[btd] session: stop recording (%s)", why);
}

}  // namespace

#ifdef BTD_TEST
void TestSetWorld(bool inQuest, bool playing, bool multiplayer, std::uint32_t questId) {
    g_testWorldOn = true;
    g_testWorld = World{};
    g_testWorld.inQuest = inQuest;
    g_testWorld.playing = playing;
    g_testWorld.localPlayer = inQuest;
    g_testWorld.multiplayer = multiplayer;
    g_testWorld.members = multiplayer ? 2 : 1;
    g_testWorld.questId = questId;
}
#endif

Avail Availability() { return static_cast<Avail>(g_avail.load(std::memory_order_relaxed)); }
bool Recording() { return g_recording; }

void SessionTick(std::uint64_t now) {
    LogBadFrees();
    btde::Status st;
    btde::GetStatus(st);
    const World w = ReadWorld();

    // 新任务：计数清零，联机标记清掉
    if (w.inQuest && !g_wasInQuest) {
        g_onlineLatched = false;
        Rw().rewindCount.store(0, std::memory_order_relaxed);
        g_questId = w.questId;
        Log("[btd] session: entered quest %u", w.questId);
    } else if (!w.inQuest && g_wasInQuest) {
        Log("[btd] session: left quest %u (%u rewinds)", g_questId, Rw().rewindCount.load());
    }
    g_wasInQuest = w.inQuest;
    Rw().inQuest.store(w.inQuest, std::memory_order_relaxed);

    if (w.multiplayer && w.inQuest && !g_onlineLatched) {
        g_onlineLatched = true;
        Log("[btd] session: multiplayer detected in quest (members %u)", w.members);
    }
    const bool online = w.multiplayer || g_onlineLatched;

    const std::uint64_t lastPresent = Rw().lastPresentMs.load(std::memory_order_relaxed);
    Avail a = Avail::Ok;
    if (!Cfg().enabled) a = Avail::Off;
    else if (st.conflict[0]) a = Avail::Conflict;
    else if (!st.boot || !st.hooks) a = Avail::NoBoot;
    else if (st.dx12) a = Avail::Dx12;
    else if (online) a = Avail::Online;
    else if (!lastPresent || now - lastPresent > 3000) a = Avail::NoRender;  // 水印画不出来就不让用
    g_avail.store(static_cast<int>(a), std::memory_order_relaxed);

    // 画面暂时没画（最小化、被挡住）：只是不让倒带，录制照常
    if (a != Avail::Ok && a != Avail::NoRender) {
        StopRecording(a == Avail::Online ? "multiplayer" : a == Avail::Off ? "disabled" : "unavailable");
        g_wantSince = 0;
        return;
    }
    if (CurPhase() != Phase::Idle) return;  // 倒带进行中不插手

    if (w.playing && w.localPlayer) {
        g_unwantSince = 0;
        if (!g_wantSince) g_wantSince = now;
        // 进任务后等 1.5 秒再开始，避开读图刚结束的那几帧
        if (!g_recording && now - g_wantSince >= 1500) {
            btde::SetRecording(true);
            g_recording = true;
            Rw().clearRing.store(true, std::memory_order_release);
            Log("[btd] session: recording (quest %u)", w.questId);
        }
        return;
    }
    g_wantSince = 0;
    // 防抖：回退后玩家指针可能闪一下，持续 0.6 秒才算真的离开（任务结束、离开任务则立即停）
    if (!g_unwantSince) g_unwantSince = now;
    const bool definite = !w.inQuest || !w.playing;
    if (!definite && now - g_unwantSince < 600) return;
    StopRecording(!w.inQuest ? "left quest" : !w.playing ? "quest ended" : "no player");
}

}  // namespace btd
