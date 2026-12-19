#pragma once
#include <cstdint>

namespace fake {
constexpr int kMaxKeys = 4096;
struct Engine {
    bool boot = true;
    bool recording = false;
    bool paused = false;      // 我们暂停的
    bool gamePaused = false;  // 游戏自己停着（菜单）：帧不走
    std::uint32_t frame = 1000;
    std::uint32_t interval = 30, keepF = 1500;
    std::uint32_t keys[kMaxKeys] = {};
    int nKeys = 0;
    std::uint32_t pendingReq = 0, pendingKey = 0, doneReq = 0, nextReq = 0;
    int result = 0;
    int restores = 0, recordingChanges = 0;
    std::uint32_t lastRestoredKey = 0;
    char lastError[160] = {};
    std::uint64_t badFreeTotal = 0, badFreePtr = 0, badFreeCaller = 0;  // 被拦下的无效释放
};
extern Engine g;
void Advance();       // 游戏往前走一帧（没暂停时）
void ApplyPending();  // 主循环入口：执行挂起的回退
}  // namespace fake
