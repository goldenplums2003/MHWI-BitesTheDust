#pragma once
// ============================================================================
//  MHW:I 15.23 Standalone TAS — Production DX11 Rewind Engine
//  - 4-Pillar Quiescence + Restore (250ms thread-gate timeout + abort + log)
//  - Mechanism 4A Scope Guardrails (auto-clear on unsafe transitions)
//  - Mechanism 4B Dangling-Pointer Scanner + VEH crash logger
//
//  BTD 移植（独立版）：
//  - boot 接口由调用方直接给（同一个 DLL 里的 boot），不再 GetModuleHandleW("mhw_tas_boot.dll")
//  - 日志走调用方给的回调，不再走 mhw-rng 的 host->Log
//  - 去掉 MIRA / thk / crit / mhw.world 外部状态同步、TasEngine 录像状态、存档槽、回退计划与追帧
//  - 静止检查可以放宽“sMain+0xCC 必须为 1”（requireSingleThread = false），其余条件不变
// ============================================================================
#include "mhw_tas_boot_api.h"
#include "state_runtime/mhw_state_runtime.h"
#include "tas_rewind_diag.h"
#include "tas_rewind_ring.h"
#include "tas_rewind_types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace tas {

using mhw_state::ArmGpuTemporalHistoryResetsSEH;
using mhw_state::ConsumePostSceneTemporalHistoryResetsSEH;
using mhw_state::ConsumeActiveTaa3ResetSEH;
using mhw_state::RearmGuiDynamicVertexDirtyFlagsSEH;

using RewindLogFn = void (*)(const char* line);

struct RewindCaptureTick {
    bool          due      = false; // 这一帧该拍关键帧
    bool          captured = false; // 拍成了
    bool          baseline = false; // 拍的是全量基线
    bool          notQuiescentThreads = false; // 只因为 sMain+0xCC != 1 没拍
    std::uint32_t captureUs = 0U;   // 拍摄耗时（拍成时）
};

class TasRewindEngine {
public:
    TasRewindEngine() noexcept = default;
    ~TasRewindEngine() noexcept { Shutdown(); }

    TasRewindEngine(const TasRewindEngine&)            = delete;
    TasRewindEngine& operator=(const TasRewindEngine&) = delete;

    void Init(std::uintptr_t       exeBase,
              std::uintptr_t       exeEnd,
              const MhwTasBootApi* bootApi,
              RewindLogFn          log,
              const char*          diagDir) noexcept;
    void Shutdown() noexcept;
    bool IsInited() const noexcept { return inited_; }

    void SetConfig(const TasRewindConfig& cfg) noexcept;
    TasRewindConfig GetConfig() const noexcept;

    // Cross-thread enqueue (Pillar D / S6): all ring / boot mutations run on the main thread
    void EnqueueClearAll(const char* reason) noexcept;
    void DrainPendingMainThreadOps() noexcept;

    inline void EnterSideArena() const noexcept {
        const MhwTasBootApi* api = bootApi_.load(std::memory_order_acquire);
        if (api && api->EnterSideArena) api->EnterSideArena();
    }
    inline void LeaveSideArena() const noexcept {
        const MhwTasBootApi* api = bootApi_.load(std::memory_order_acquire);
        if (api && api->LeaveSideArena) api->LeaveSideArena();
    }

    // Hook #28 (`WwiseQueue1::drain @ 0x142651620`) cooperative pause gate
    void OnWwiseQ1DrainPre() noexcept;

    // Main thread only
    void ClearAll(const char* reason) noexcept;
    void ClearRingOnly(const char* reason) noexcept;

    // 主线程：curFrame 之后的那一帧是否到了该拍的时候（用来提前一帧切单线程）
    bool IsCaptureDueAt(std::uint32_t frame) const noexcept;

    // Called every tick at `sMhMain::move` PRE-`orig` while recording and not paused.
    // Polls Mechanism 4A guardrails, ticks post-restore VEH window, and captures periodic keyframes.
    RewindCaptureTick OnActiveFramePre(std::uintptr_t mhMain,
                                       std::uint32_t  mainTid,
                                       std::uint32_t  curFrame,
                                       bool           requireSingleThread) noexcept;

    // 只保留 [newest - keepF, newest] 能回到的最少关键帧，更早的丢掉
    std::uint32_t TrimToWindow(std::uint32_t keepF) noexcept;

    // Executes full 4-Pillar restore to `keyframeFrame` at `sMhMain::move` PRE-`orig`.
    // `outMemRestored` is set whenever live RAM was overwritten (even if a later step failed).
    bool ExecuteRestoreToKeyframe(std::uintptr_t mhMain,
                                  std::uint32_t  mainTid,
                                  std::uint32_t  curFrame,
                                  std::uint32_t  keyframeFrame,
                                  bool           requireSingleThread,
                                  std::string*   outErr = nullptr,
                                  bool*          outMemRestored = nullptr) noexcept;

    // Status (thread-safe snapshots)
    TasRewindStatus Status() const noexcept { return status_.load(std::memory_order_acquire); }
    bool IsReady() const noexcept;
    bool IsBootPresent() const noexcept;
    bool IsD3D12() const noexcept;
    std::uint32_t OldestFrame() const noexcept;
    std::uint32_t NewestFrame() const noexcept;
    std::uint32_t KeyframeCount() const noexcept;
    std::uint32_t KeyframeAtOrBefore(std::uint32_t frame) const noexcept;
    TasRewindRingStats CachedRingStats() const noexcept;

    std::uint32_t LastGuardrailFlags() const noexcept { return lastGuardrailFlags_.load(std::memory_order_acquire); }
    std::uint32_t LastRestoreMs() const noexcept { return lastRestoreMs_.load(std::memory_order_acquire); }
    std::uint32_t FailCount() const noexcept { return diag_.FailCount(); }
    const TasRewindRing& Ring() const noexcept { return ring_; }

private:
    void Logf(const char* fmt, ...) const noexcept __attribute__((format(gnu_printf, 2, 3)));
    void RebuildDataBssRuns(bool includeWwiseGameObjArr) noexcept;
    void RefreshBootStatus() const noexcept;
    void PropagateBootEpochEviction() noexcept;
    void FlushRingAndEvictBootEpochs(bool enforceBudget) noexcept;
    void SyncRingQueryCache() noexcept;

    std::uint32_t PollScopeGuardrailsSEH(std::uintptr_t mhMain, std::uint32_t& outQuestId) noexcept;
    void ResetGuardrailBaseline() noexcept;

    bool CollectLiveChunksAndHeaders(std::vector<TasRewindLiveChunkDesc>& outChunks,
                                     std::vector<TasRewindArenaHeader>&   outHeaders,
                                     bool                                 segregationActive) const noexcept;
    bool CaptureExternalBlobs(TasRewindExternalState& ioExt) noexcept;

    static void __fastcall OnBootDiagCallback(int level, const char* msg, void* ctx);

    std::uintptr_t exeBase_ = 0U;
    std::uintptr_t exeEnd_  = 0U;
    RewindLogFn    log_     = nullptr;
    bool           inited_  = false;

    std::atomic<const MhwTasBootApi*> bootApi_{ nullptr };
    mutable MhwTasBootStatus          cachedBootStatus_{};
    mutable std::atomic<bool>         bootPresent_{ false };
    mutable std::atomic<bool>         isD3D12_{ false };
    mutable std::atomic<bool>         segregationActive_{ false };
    bool                              dataRunsIncludeWwise_ = false;

    // Cooperative thread gates (UI PeekMessageW IAT + Hook #28 WwiseQueue1::drain)
    mhw_state::ThreadGateController gateCtrl_{};
    bool                            dirtyWatchLost_ = false;

    // Live render/resource overlay scratch buffers (allocated once at Init)
    RewindVmBuffer overlayCD3DRender_;
    RewindVmBuffer overlaySMhResTail_;
    std::vector<void*> dirtyPageScratch_;
    std::vector<TasRewindByteRun> dataRuns_;
    mutable mhw_state::ChunkCollectScratch chunkScratch_{};
    std::vector<TasRewindLiveChunkDesc>    chunksScratch_;
    std::uint32_t                          captureDeferCount_ = 0U;

    // Scope guardrail baseline tracker
    mhw_state::ScopeGuardrailTracker guardrailTracker_{};
    std::uint64_t                    lastChunkGen_ = 0ULL;

    // Config, Main-Thread pending mutation queue, & thread-safe ring query snapshot (Pillar D / S6)
    mutable std::mutex             pendingMx_;
    TasRewindConfig                cfg_{};
    bool                           pendingBudgetApply_     = false;
    bool                           pendingClearAll_        = false;
    char                           pendingClearReason_[48]{};
    TasRewindRingStats             cachedRingStats_{};
    std::vector<std::uint32_t>     cachedKfFrames_;

    // Main-Thread-owned ring & diagnostics
    TasRewindRing                  ring_{};
    TasRewindDiag                  diag_{};
    std::atomic<TasRewindStatus>   status_{ TasRewindStatus::Disabled };
    std::atomic<std::uint32_t>     lastRestoreMs_{ 0U };
    std::atomic<std::uint32_t>     lastGuardrailFlags_{ 0U };
    std::uint64_t                  lastCaptureSkipLogMs_ = 0ULL;
    std::uint32_t                  lastCaptureSkipCode_  = 0U;
};

} // namespace tas
