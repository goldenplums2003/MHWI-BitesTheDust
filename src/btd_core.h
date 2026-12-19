// 败者食尘（独立版）：模块间共享的状态、配置与文案
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace btd {

constexpr const char* kVersion = "0.3.0";

// ---- 基础（core.cpp） ----
std::uintptr_t ExeBase();
void Log(const char* fmt, ...);
std::uint64_t NowMs();  // GetTickCount64
double NowQpcMs();      // 高精度
const wchar_t* PluginDir();  // ...\nativePC\plugins\（带末尾反斜杠）

// ---- 文案 ----
struct Tx {
    const char* zh;
    const char* en;
    const char* ja;
};
int Lang();  // 0 = 中文，1 = 英文，2 = 日文
inline const char* Pick(const Tx& t) { return Lang() == 1 ? t.en : Lang() == 2 ? t.ja : t.zh; }

namespace txt {
inline constexpr Tx kName{"败者食尘", "Bites the Dust", "バイツァ・ダスト"};
inline constexpr Tx kRewinding{"倒带中", "REWINDING", "巻き戻し中"};
inline constexpr Tx kRewindFailed{"无法倒带", "Rewind failed", "巻き戻しできません"};
inline constexpr Tx kNoFrames{"暂无可倒带的内容", "Nothing to rewind yet", "巻き戻せる内容がありません"};
inline constexpr Tx kRewinds{"回退 %u 次", "%u rewinds", "巻き戻し %u 回"};
inline constexpr Tx kOnline{"联机中，已停用", "Disabled in multiplayer", "マルチプレイ中は無効"};
inline constexpr Tx kConflict{"与 mhw-tas 冲突，未启用", "Conflicts with mhw-tas", "mhw-tas と競合"};
inline constexpr Tx kNoBoot{"加载过晚，未启用", "Loaded too late", "読み込みが遅すぎます"};
inline constexpr Tx kDx12{"不支持 DirectX 12", "DirectX 12 unsupported", "DirectX 12 非対応"};
inline constexpr Tx kOff{"已关闭", "Off", "オフ"};
// 样式名，按 Style 的值
inline constexpr Tx kStyleNames[4] = {
    {"默认", "Default", "デフォルト"},
    {"原画面", "Plain", "エフェクトなし"},
    {"败者食尘", "Bites the Dust", "バイツァ・ダスト"},
    {"男人领域", "Mandom", "マンダム"},
};
}  // namespace txt

// ---- 配置（config.cpp），nativePC\plugins\BitesTheDust.ini ----
enum class Style : int {
    Horizon = 0,       // 默认：褪色、暗角，右下角转圈
    Plain = 1,         // 原画面
    BitesTheDust = 2,  // 败者食尘：粉紫双色、负片闪、冲击波；有素材时先放开场视频
    Mandom = 3,        // 致敬林檎·罗德阿甘「男人领域」
};
constexpr int kStyleCount = 4;
// 切换键的循环顺序
inline Style NextStyle(Style s) { return static_cast<Style>((static_cast<int>(s) + 1) % kStyleCount); }
constexpr std::uint32_t kPadLT = 1u << 16;
constexpr std::uint32_t kPadRT = 1u << 17;

struct Config {
    bool enabled = true;
    Style style = Style::Horizon;
    unsigned hotkey = 0x08;  // 键盘热键（虚拟键码，0 = 不用），默认 Backspace
    char hotkeyName[24] = "Backspace";
    std::uint32_t padMask = 0x0200u | kPadRT;  // 手柄组合键，默认 R1+R2
    char padName[40] = "R1+R2";
    unsigned styleKey = 0x2E;  // 切换样式的键盘按键（0 = 不用），默认 Delete
    char styleKeyName[24] = "Delete";
    std::uint32_t padBlock = 0;  // 组合键按齐时这些键也按着就不算（避开别的插件的组合键）
    float maxRewindSec = 10.0f;
    float reverseSpeed = 1.75f;
    int volume = 80;    // 音效音量 0~100
    bool clipAudio = true;  // 败者食尘开场视频自带的声音
    int language = -1;  // -1 = 跟随系统
    // 以下改了要重启游戏
    int capWidth = 640, capHeight = 360, capHz = 20, vramMb = 192;
    int keyIntervalF = 60, budgetMb = 768, captureThreadMode = 1;
};
const Config& Cfg();
void ConfigInit();             // 读取（没有就生成；旧版 btd.ini 的设置会搬过来）
bool ConfigReloadIfChanged();  // 文件改过就重读（主线程）
void HotkeyText(char* buf, std::size_t cap);
void ConfigSetStyle(Style s);  // 主线程：改样式并写回 ini 的 style=

// ---- 会话（session.cpp） ----
// 综合可用性，水印和提示用
enum class Avail : int { Ok, Off, NoBoot, Conflict, Dx12, Online, NoRender };
Avail Availability();
bool Recording();  // 正在任务里拍关键帧

// ---- 倒带流程 ----
// Idle → Reversing（按住：暂停游戏，倒放画面）→ Snapping（松手：画面继续倒到最近的关键帧，同时回退）
//      → Resuming（组合键全松开后恢复运行）→ FadeOut（倒放画面淡出）→ Idle
// 败者食尘有开场素材时：Idle → Intro（暂停，画面加滤镜定住，叠放抠好的绿幕视频）→ Reversing → …
enum class Phase : int { Idle, Reversing, Snapping, Resuming, FadeOut, Intro };

// 主线程（rewind.cpp）与渲染线程（frame_ring.cpp、hud.cpp）之间的共享状态
struct RewindShared {
    // 主线程写
    std::atomic<int> phase{0};
    std::atomic<std::uint32_t> gen{0};                  // 每次开始倒带加一，渲染线程据此重置倒放位置
    std::atomic<std::uint32_t> snapFrame{0xFFFFFFFFu};  // 松手后画面要倒到的关键帧
    std::atomic<std::uint32_t> invalidateAfter{0xFFFFFFFFu};  // 丢弃这一帧之后的画面
    std::atomic<bool> clearRing{false};                 // 丢弃全部画面
    std::atomic<std::uint64_t> failUntilMs{0};          // 提示显示到这个时刻（NowMs）
    std::atomic<int> failKind{0};                       // 0 = 无法倒带，1 = 暂无可倒带的内容
    std::atomic<std::uint32_t> rewindCount{0};          // 本次任务倒带次数
    std::atomic<bool> inQuest{false};                   // 在任务里（水印显示回退次数）
    std::atomic<int> style{0};                          // 这次倒带用的样式（中途改设置不影响）
    std::atomic<int> toastStyle{0};                     // 刚切换到的样式
    std::atomic<std::uint64_t> toastUntilMs{0};         // 切换样式的提示显示到这个时刻（NowMs）
    std::atomic<bool> introStarted{false};               // 渲染线程：开场视频开始播了（主线程据此放它的声音）
    std::atomic<bool> introDone{false};                  // 渲染线程：开场视频放完了（或放不了）
    // 渲染线程写
    std::atomic<std::uint32_t> startFrame{0};   // 倒放开始时的帧（最新一张画面）
    std::atomic<std::uint32_t> cursorFrame{0};  // 倒放画面当前对应的帧
    std::atomic<std::uint32_t> limitFrame{0};   // 这次最多能倒到的帧
    std::atomic<bool> snapReached{false};       // 画面已经倒到 snapFrame
    std::atomic<std::uint32_t> ringCount{0};
    std::atomic<std::uint32_t> ringCapacity{0};
    std::atomic<std::uint32_t> ringOldest{0};
    std::atomic<std::uint32_t> fpsX100{6000};     // 实测每秒帧数 ×100（不含暂停）
    std::atomic<bool> captureBroken{false};       // 画面采集初始化失败
    std::atomic<std::uint64_t> lastPresentMs{0};  // 画面钩子最近一次运行
};
RewindShared& Rw();
inline Phase CurPhase() { return static_cast<Phase>(Rw().phase.load(std::memory_order_acquire)); }
inline float MeasuredFps() { return static_cast<float>(Rw().fpsX100.load(std::memory_order_relaxed)) / 100.0f; }

// 主线程节拍
void SessionTick(std::uint64_t nowMs);
void RewindInit();
void RewindTick(std::uint64_t nowMs);
void RewindShutdown();

// ---- 渲染线程 ----
struct RewindVisual {
    bool active = false;  // 正在显示倒放画面或界面
    float alpha = 0.0f;   // 淡出时 < 1
    Phase phase = Phase::Idle;
    Style style = Style::Horizon;
    double elapsedMs = 0.0;   // 这次倒带开始后的时间
    float rewoundSec = 0.0f;  // 画面已经倒回的秒数
};
RewindVisual CurrentVisual();
bool RenderHookInstall();  // 主线程，exe 已解壳后
void RenderHookRemove();

// ---- 音效（sfx.cpp） ----
void SfxInit();
void SfxRewindStart(Style s);
void SfxRewindEnd(Style s, bool restored);
void SfxMandomTick();  // 男人领域：表针每倒回一秒响一下（渲染线程调用）
enum class SfxMaterial : int { BtdIntro, BtdRewind };
// 交错的 float，任意声道数和采样率（任意线程，SfxInit 之后）
void SfxSetMaterial(SfxMaterial m, const float* data, int frames, int ch, int rate);
void SfxIntroStart();  // 开场视频自带的声音

// ---- 败者食尘的开场素材（clip.cpp）：plugins\BitesTheDust\bites_the_dust.mp4 / bites_the_dust.mp3 ----
void ClipInit();          // 主线程第一帧（SfxInit 之后）：后台线程加载
bool ClipReady();         // 开场视频可以放
double ClipDurationMs();
void SfxStop();
void SfxShutdown();

// ---- 崩溃记录（crash_log.cpp）：plugins\BitesTheDust_crash.log ----
extern std::atomic<unsigned long> g_mainTid, g_renderTid, g_mixerTid;  // 各线程的 ID，记录里标出是谁
extern std::atomic<std::uintptr_t> g_renderInstance;                    // 最近一次读到的 cD3DRender
void CrashLogInstall();
void CrashLogSnapshotModules();    // 记下模块列表，崩溃时不用加载器锁就能查模块名
void CrashLogStartModuleThread();  // 主线程第一帧：起一个后台线程定期更新模块列表

}  // namespace btd
