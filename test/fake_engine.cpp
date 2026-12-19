// 离线测试用的假回退引擎：实现 btd_engine.h，状态由测试直接摆弄
#include <cstdio>
#include <cstring>

#include "btd_engine.h"
#include "fake_engine.h"

namespace fake {
Engine g;

void Advance() {
    if (g.paused || g.gamePaused) return;
    ++g.frame;
    if (g.recording && g.frame % g.interval == 0) {
        if (g.nKeys == kMaxKeys) {
            std::memmove(g.keys, g.keys + 1, sizeof(g.keys[0]) * (kMaxKeys - 1));
            --g.nKeys;
        }
        g.keys[g.nKeys++] = g.frame;
        // 只留最近 keepF 帧
        int drop = 0;
        while (drop < g.nKeys && g.keys[drop] + g.keepF < g.frame) ++drop;
        if (drop) {
            std::memmove(g.keys, g.keys + drop, sizeof(g.keys[0]) * (g.nKeys - drop));
            g.nKeys -= drop;
        }
    }
}

void ApplyPending() {
    if (!g.pendingReq) return;
    if (!g.paused || !g.recording) {
        g.result = -1;
        std::snprintf(g.lastError, sizeof g.lastError, "not paused or not recording");
    } else {
        g.frame = g.pendingKey;
        while (g.nKeys && g.keys[g.nKeys - 1] > g.pendingKey) --g.nKeys;
        g.result = 1;
        ++g.restores;
        g.lastRestoredKey = g.pendingKey;
    }
    g.doneReq = g.pendingReq;
    g.pendingReq = 0;
}
}  // namespace fake

namespace btde {
using fake::g;

bool BootAttach(void*) { return true; }
bool Start(std::uintptr_t, const Options& o) {
    g.interval = o.intervalF;
    g.keepF = o.keepF;
    return true;
}
void Stop() {}

std::uint32_t TakeBadFrees(BadFree* out, std::uint32_t cap, std::uint64_t* ioSeen, std::uint64_t* total) {
    *total = g.badFreeTotal;
    std::uint32_t n = 0;
    for (; *ioSeen < g.badFreeTotal && n < cap; ++*ioSeen, ++n) {
        out[n] = BadFree{};
        out[n].ptr = g.badFreePtr;
        out[n].caller = g.badFreeCaller;
        out[n].state = 2;
    }
    return n;
}

void GetStatus(Status& s) {
    s = Status{};
    s.boot = g.boot;
    s.hooks = true;
    s.dx12 = false;
    s.recording = g.recording;
    s.paused = g.paused;
    s.restoring = g.pendingReq != 0;
    s.frame = g.frame;
    s.keyCount = static_cast<std::uint32_t>(g.nKeys);
    s.oldestKey = g.nKeys ? g.keys[0] : 0xFFFFFFFFu;
    s.newestKey = g.nKeys ? g.keys[g.nKeys - 1] : 0xFFFFFFFFu;
    s.budgetMb = 256;
    s.lastRestoreMs = 12;
    std::strcpy(s.lastError, g.lastError);
}

void SetRecording(bool on) {
    g.recording = on;
    if (!on) {
        g.nKeys = 0;
        if (g.pendingReq) {
            g.result = -1;
            g.doneReq = g.pendingReq;
            g.pendingReq = 0;
        }
    }
    ++g.recordingChanges;
}
void SetPaused(bool on) { g.paused = on; }

std::uint32_t KeyAtOrBefore(std::uint32_t frame) {
    for (int i = g.nKeys - 1; i >= 0; --i)
        if (g.keys[i] <= frame) return g.keys[i];
    return 0xFFFFFFFFu;
}
std::uint32_t RequestRestore(std::uint32_t key) {
    if (!g.paused) {
        std::snprintf(g.lastError, sizeof g.lastError, "not paused");
        return 0;
    }
    g.pendingKey = key;
    g.pendingReq = ++g.nextReq;
    return g.pendingReq;
}
int PollRestore(std::uint32_t req) {
    if (req == g.pendingReq) return 0;
    if (req == g.doneReq) return g.result;
    return -1;
}
void Clear(const char*) { g.nKeys = 0; }
}  // namespace btde
