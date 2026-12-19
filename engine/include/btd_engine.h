#pragma once
// 败者食尘 独立回退引擎的对外接口（引擎移植自 mhw-tas，MIT，见 engine/SOURCE.md）。
// 编译成静态库 out/engine/libbtde.a，和界面、倒带流程一起链接进 BitesTheDust.dll。
//
// 只倒回关键帧：不录输入、不重放补帧，所以不需要确定性，游戏平时保持多线程。
// 线程约定：注明「主线程」的函数只能在 onMainFrame 回调里调用（游戏主线程，sMhMain::move 入口）。
#include <cstdint>

namespace btde {

struct Options {
    std::uint32_t budgetMb = 768;   // 关键帧占用的内存上限（第一个关键帧约 420 MB）
    std::uint32_t intervalF = 60;   // 关键帧间隔（模拟帧）
    std::uint32_t keepF = 900;      // 只保留最近这么多帧以内的关键帧，更早的丢掉
    // 拍关键帧时怎么保证工作线程空闲：
    // 0 = 不动线程数，只做原有的静止检查；1 = 拍之前那一帧临时切单线程，拍完立即恢复
    int captureThreadMode = 1;
    // 日志（任何线程都可能调用，实现要自己加锁）
    void (*log)(const char* line) = nullptr;
    // 每轮主循环调一次（sMhMain::move 入口，暂停时也调）。倒带流程、热键都在这里跑
    void (*onMainFrame)(void* ud) = nullptr;
    void* ud = nullptr;
    // 回退失败报告写到 diagDir\logs\（UTF-8 以外的路径用 ANSI）；nullptr = 不写文件，只走 log
    const char* diagDir = nullptr;
};

// DllMain(PROCESS_ATTACH) 里调用：早期分配器隔离（原 mhw_tas_boot）。
// 检测到 mhw_tas_boot.dll / rng_tas.dll 还在插件目录时什么都不做、返回 false（两套分配器钩子不能共存）。
bool BootAttach(void* hModule);

// 装主循环等钩子。可以在任意线程调用一次；游戏还没解壳时会自己推迟。
bool Start(std::uintptr_t exeBase, const Options& opt);
// 卸钩子、清空关键帧、放开暂停和线程数。不要在 onMainFrame 里调（要等钩子里的调用退出）；
// 进程退出（DllMain 的 lpReserved != nullptr）时也不要调，其他线程已经没了。
void Stop();

struct Status {
    bool boot = false;        // 早期分配器隔离生效
    bool hooks = false;       // 主循环等钩子已装
    bool dx12 = false;
    bool recording = false;   // 正在拍关键帧
    bool paused = false;      // 被我们暂停了
    bool restoring = false;   // 有回退请求还没执行完
    std::uint32_t frame = 0;  // 模拟帧号：游戏真的往前跑了一帧才 +1；回退后等于关键帧的帧号
    std::uint32_t oldestKey = 0, newestKey = 0, keyCount = 0;  // keyCount == 0 时前两个是 0xFFFFFFFF
    std::uint32_t usedMb = 0, budgetMb = 0;
    std::uint32_t lastCaptureUs = 0, lastRestoreMs = 0;
    char conflict[96] = {};   // 非空：和哪个插件冲突，引擎没有启用
    char lastError[160] = {};
};
void GetStatus(Status& out);  // 任何线程

// 被拦下的无效释放（回退留下的悬垂指针导致的二次释放，见 engine/boot/boot_free_guard.h）
struct BadFree {
    std::uint64_t ptr = 0, caller = 0;  // caller：调 Free 的返回地址
    std::uint32_t h28 = 0, h2c = 0;     // 块头 +0x28 / +0x2C
    std::uint32_t state = 0;            // 1 已释放过  2 分片号为 0  3 块头读不到
    std::uint32_t tid = 0;
};
// *ioSeen 从 0 开始，每次调用后更新；返回取到的条数，*total = 至今总数。任何线程
std::uint32_t TakeBadFrees(BadFree* out, std::uint32_t cap, std::uint64_t* ioSeen, std::uint64_t* total);


// ---- 以下只在主线程调用 ----
void SetRecording(bool on);  // 开：按间隔拍关键帧；关：清空全部关键帧
void SetPaused(bool on);     // 用游戏自己的暂停寄存器，暂停时渲染照常
// 不晚于 frame 的最近一个关键帧；没有返回 0xFFFFFFFF
std::uint32_t KeyAtOrBefore(std::uint32_t frame);
// 回到关键帧 key。要求已经暂停；在之后的某次主循环入口执行。返回请求号（0 = 拒绝，lastError 有原因）
std::uint32_t RequestRestore(std::uint32_t key);
// 0 = 还没执行完，1 = 成功（之后的关键帧已丢弃），-1 = 失败（lastError 有原因）
int PollRestore(std::uint32_t req);
void Clear(const char* reason);

}  // namespace btde
