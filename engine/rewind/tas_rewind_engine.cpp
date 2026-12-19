// 移植自 mhw-tas src/tas_rewind_engine.cpp（MIT），改动见 tas_rewind_engine.h 开头和 engine/SOURCE.md。
#include "tas_rewind_engine.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>

namespace tas {
namespace {

constexpr std::size_t kDirtyScratchCap = 131072U; // Up to 512 MB of dirty 4KB pages per poll

inline double QpcElapsedMs(LARGE_INTEGER t0, LARGE_INTEGER t1, LARGE_INTEGER freq) noexcept {
    if (freq.QuadPart <= 0) return 0.0;
    return (static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0) / static_cast<double>(freq.QuadPart);
}

} // namespace

// ============================================================================
//  TasRewindEngine Lifecycle & Hooks
// ============================================================================

void TasRewindEngine::Logf(const char* fmt, ...) const noexcept {
    if (!log_ || !fmt) return;
    char buf[512];
    int n = std::snprintf(buf, sizeof(buf), "[btde] ");
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf + n, sizeof(buf) - static_cast<std::size_t>(n), fmt, ap);
    va_end(ap);
    log_(buf);
}

void __fastcall TasRewindEngine::OnBootDiagCallback(int level, const char* msg, void* ctx) {
    auto* self = static_cast<TasRewindEngine*>(ctx);
    if (!self || !msg) return;
    self->diag_.RecordEvent(0U, "[boot L%d] %s", level, msg);
    self->Logf("[boot L%d] %s", level, msg);
}

void TasRewindEngine::OnWwiseQ1DrainPre() noexcept {
    gateCtrl_.OnWwiseQ1DrainPre();
}

void TasRewindEngine::Init(std::uintptr_t       exeBase,
                           std::uintptr_t       exeEnd,
                           const MhwTasBootApi* bootApi,
                           RewindLogFn          log,
                           const char*          diagDir) noexcept {
    Shutdown();
    exeBase_ = exeBase;
    exeEnd_  = exeEnd;
    log_     = log;

    gateCtrl_.Activate();
    diag_.Init(exeBase, exeEnd, diagDir);
    const TasRewindConfig initCfg = GetConfig();
    ring_.SetRamBudgetMb(initCfg.ramBudgetMb);
    SyncRingQueryCache();
    ResetGuardrailBaseline();

    (void)overlayCD3DRender_.Allocate(mhw_state::kCD3DRenderSize);
    (void)overlaySMhResTail_.Allocate(mhw_state::kResLiveTailSize);
    try {
        dirtyPageScratch_.resize(kDirtyScratchCap, nullptr);
    } catch (...) {
    }

    // BTD：boot 在同一个 DLL 里，接口直接给
    if (MhwTasBoot_IsApiValid(bootApi)) {
        bootApi_.store(bootApi, std::memory_order_release);
        diag_.SetBootSehProbeFn(MhwTasBoot_HasSehProbeQuery(bootApi) ? bootApi->IsInSehProbe : nullptr);
        if (bootApi->SetDiagCallback) {
            bootApi->SetDiagCallback(&TasRewindEngine::OnBootDiagCallback, this);
        }
    }
    RefreshBootStatus();
    RebuildDataBssRuns(segregationActive_.load(std::memory_order_acquire));

    // Only install UI PeekMessageW IAT hook if the live game IAT slot is inside [exeBase, exeEnd)
    if (exeBase_ != 0U && exeEnd_ > exeBase_ + mhw_state::kRvaIatPeekMessageW + sizeof(void*)) {
        (void)gateCtrl_.InstallUiGateIat(exeBase_);
    }

    Logf("rewind engine init: boot hooked=%u tooLate=%u dx12=%u seg=%u slot21=0x%X slot22=0x%X err='%s'",
         static_cast<unsigned>(cachedBootStatus_.bootHooked),
         static_cast<unsigned>(cachedBootStatus_.tooLate),
         static_cast<unsigned>(isD3D12_.load(std::memory_order_acquire)),
         static_cast<unsigned>(cachedBootStatus_.segregationActive),
         cachedBootStatus_.slot21Id, cachedBootStatus_.slot22Id, cachedBootStatus_.initError);
    inited_ = true;
}

void TasRewindEngine::Shutdown() noexcept {
    inited_ = false;
    gateCtrl_.DisarmAll();
    mhw_state::ResetTemporalHistoryPendingFlags();
    dirtyWatchLost_ = false;

    const MhwTasBootApi* api = bootApi_.exchange(nullptr, std::memory_order_acq_rel);
    diag_.SetBootSehProbeFn(nullptr);
    if (api) {
        if (api->SetRewindArmed) (void)api->SetRewindArmed(false, 0U);
        if (api->ClearAllEpochs) api->ClearAllEpochs();
        if (api->SetDiagCallback) api->SetDiagCallback(nullptr, nullptr);
    }

    ring_.StopAsyncWorker();
    ring_.ClearAll();
    {
        std::lock_guard<std::mutex> lk(pendingMx_);
        pendingBudgetApply_    = false;
        pendingClearAll_       = false;
        pendingClearReason_[0] = '\0';
        cachedRingStats_       = TasRewindRingStats{};
        cachedKfFrames_.clear();
    }
    gateCtrl_.Deactivate();
    diag_.Shutdown();
    overlayCD3DRender_.Free();
    overlaySMhResTail_.Free();
    dirtyPageScratch_.clear();

    bootPresent_.store(false, std::memory_order_release);
    isD3D12_.store(false, std::memory_order_release);
    segregationActive_.store(false, std::memory_order_release);
    status_.store(TasRewindStatus::Disabled, std::memory_order_release);

    exeBase_ = 0U;
    exeEnd_  = 0U;
}

void TasRewindEngine::RebuildDataBssRuns(bool includeWwiseGameObjArr) noexcept {
    if (ring_.HasKeyframes() && !dataRuns_.empty() && includeWwiseGameObjArr != dataRunsIncludeWwise_) {
        ClearRingOnly("data_bss_layout_changed");
    }
    dataRunsIncludeWwise_ = includeWwiseGameObjArr;
    mhw_state::BuildDataBssRuns(includeWwiseGameObjArr, dataRuns_);
}

void TasRewindEngine::RefreshBootStatus() const noexcept {
    bool dx12Live = false;
    if (exeBase_ != 0U && exeEnd_ > exeBase_ + mhw_state::kRvaIsD3D12Flag + 1U) {
        std::uint8_t flag = 0U;
        if (mhw_state::TryReadU8SEH(exeBase_ + mhw_state::kRvaIsD3D12Flag, flag)) {
            dx12Live = (flag != 0U);
        }
    }

    const MhwTasBootApi* api = bootApi_.load(std::memory_order_acquire);
    if (api && api->GetStatus) {
        MhwTasBootStatus bs{};
        bs.structSize = sizeof(bs);
        api->GetStatus(&bs);
        cachedBootStatus_ = bs;
        const bool okBoot = (bs.bootHooked != 0U && bs.tooLate == 0U);
        const bool dx12   = dx12Live || (bs.isD3D12 != 0U);
        bootPresent_.store(okBoot, std::memory_order_release);
        isD3D12_.store(dx12, std::memory_order_release);
        segregationActive_.store(bs.segregationActive != 0U, std::memory_order_release);
    } else {
        cachedBootStatus_ = MhwTasBootStatus{};
        bootPresent_.store(false, std::memory_order_release);
        isD3D12_.store(dx12Live, std::memory_order_release);
        segregationActive_.store(false, std::memory_order_release);
    }
}

void TasRewindEngine::PropagateBootEpochEviction() noexcept {
    const MhwTasBootApi* api = bootApi_.load(std::memory_order_acquire);
    if (!api) return;
    const std::uint32_t minProt = ring_.MinProtectedFrame();
    if (minProt == kTasRewindSlotEmpty) {
        if (api->SetRewindArmed) (void)api->SetRewindArmed(false, 0U);
        if (api->ClearAllEpochs) api->ClearAllEpochs();
    } else if (api->EvictEpochsBefore) {
        (void)api->EvictEpochsBefore(minProt);
    }
}

void TasRewindEngine::SyncRingQueryCache() noexcept {
    const TasRewindRingStats st = ring_.GetStats();
    std::vector<std::uint32_t> kfs;
    ring_.CopyKeyframeFrames(kfs);
    std::lock_guard<std::mutex> lk(pendingMx_);
    cachedRingStats_ = st;
    cachedKfFrames_  = std::move(kfs);
}

void TasRewindEngine::FlushRingAndEvictBootEpochs(bool enforceBudget) noexcept {
    const std::uint64_t clearGenBefore = ring_.RingClearGeneration();
    const std::uint32_t evicted        = ring_.FlushPendingCompression(enforceBudget);
    SyncRingQueryCache();
    if (evicted > 0U || ring_.RingClearGeneration() != clearGenBefore) {
        PropagateBootEpochEviction();
    }
}

void TasRewindEngine::SetConfig(const TasRewindConfig& cfg) noexcept {
    // 任何线程：只改配置，预算和关闭的副作用排到主线程做（Pillar D / S6）
    std::lock_guard<std::mutex> lk(pendingMx_);
    const std::uint32_t budget = ClampRewindBudgetMb(cfg.ramBudgetMb);
    if (budget != cfg_.ramBudgetMb || !inited_) pendingBudgetApply_ = true;
    cfg_.ramBudgetMb       = budget;
    cfg_.keyframeIntervalF = ClampRewindIntervalF(cfg.keyframeIntervalF);
    cfg_.diagScan          = cfg.diagScan;
    if (cfg_.enabled && !cfg.enabled) {
        pendingClearAll_ = true;
        std::snprintf(pendingClearReason_, sizeof(pendingClearReason_), "config_disabled");
    }
    cfg_.enabled = cfg.enabled;
}

TasRewindConfig TasRewindEngine::GetConfig() const noexcept {
    std::lock_guard<std::mutex> lk(pendingMx_);
    return cfg_;
}

void TasRewindEngine::EnqueueClearAll(const char* reason) noexcept {
    std::lock_guard<std::mutex> lk(pendingMx_);
    pendingClearAll_ = true;
    std::snprintf(pendingClearReason_, sizeof(pendingClearReason_), "%s", reason ? reason : "queued_clear");
}

void TasRewindEngine::DrainPendingMainThreadOps() noexcept {
    bool          doClear      = false;
    char          clearReason[48]{};
    bool          doBudget     = false;
    std::uint32_t targetBudget = kRewindDefaultBudgetMb;
    {
        std::lock_guard<std::mutex> lk(pendingMx_);
        if (pendingBudgetApply_) {
            doBudget            = true;
            pendingBudgetApply_ = false;
            targetBudget        = cfg_.ramBudgetMb;
        }
        if (pendingClearAll_) {
            doClear          = true;
            pendingClearAll_ = false;
            std::memcpy(clearReason, pendingClearReason_, sizeof(clearReason));
            pendingClearReason_[0] = '\0';
        }
    }

    if (doClear) {
        ClearAll(clearReason[0] ? clearReason : "queued_clear");
    }
    if (doBudget) {
        const std::uint64_t clearGenBefore = ring_.RingClearGeneration();
        const std::uint32_t evicted        = ring_.SetRamBudgetMb(targetBudget);
        SyncRingQueryCache();
        if (evicted > 0U || ring_.RingClearGeneration() != clearGenBefore) {
            PropagateBootEpochEviction();
        }
    }
    if (!doClear && ring_.IsAsyncCompressionDone()) {
        // Commit completed background LZ4 compression promptly using real compressed sizes (S9)
        FlushRingAndEvictBootEpochs(/*enforceBudget=*/true);
    }
}

void TasRewindEngine::ClearAll(const char* reason) noexcept {
    dirtyWatchLost_ = false;
    ring_.StopAsyncWorker();
    ring_.ClearAll();
    SyncRingQueryCache();
    diag_.DisarmVehWindow();
    ResetGuardrailBaseline();
    const MhwTasBootApi* api = bootApi_.load(std::memory_order_acquire);
    if (api) {
        if (api->SetRewindArmed) (void)api->SetRewindArmed(false, 0U);
        if (api->ClearAllEpochs) api->ClearAllEpochs();
    }
    diag_.RecordEvent(0U, "ClearAll(%s)", reason ? reason : "manual");
}

void TasRewindEngine::ClearRingOnly(const char* reason) noexcept {
    dirtyWatchLost_ = false;
    ring_.ClearRing();
    SyncRingQueryCache();
    PropagateBootEpochEviction();
    diag_.RecordEvent(0U, "ClearRing(%s)", reason ? reason : "manual");
}

// ============================================================================
//  Mechanism 4A — Scope Guardrails & Arena Enumeration Delegation
// ============================================================================

void TasRewindEngine::ResetGuardrailBaseline() noexcept {
    guardrailTracker_.Reset();
}

std::uint32_t TasRewindEngine::PollScopeGuardrailsSEH(std::uintptr_t mhMain, std::uint32_t& outQuestId) noexcept {
    const std::uint32_t flags = guardrailTracker_.PollSEH(exeBase_, exeEnd_, mhMain, outQuestId);
    lastGuardrailFlags_.store(flags, std::memory_order_release);
    return flags;
}

bool TasRewindEngine::CollectLiveChunksAndHeaders(std::vector<TasRewindLiveChunkDesc>& outChunks,
                                                  std::vector<TasRewindArenaHeader>&   outHeaders,
                                                  bool                                 segregationActive) const noexcept {
    return mhw_state::CollectLiveChunksAndHeaders(
        exeBase_,
        bootApi_.load(std::memory_order_acquire),
        segregationActive,
        chunkScratch_,
        outChunks,
        outHeaders);
}

bool TasRewindEngine::CaptureExternalBlobs(TasRewindExternalState& ioExt) noexcept {
    try {
        // Wwise active GameObjIDs（BTD：MIRA / thk / crit 状态块已去掉）
        mhw_state::SnapshotActiveWwiseIdsSEH(exeBase_, ioExt.wwiseGameObjIds);
        return true;
    } catch (...) {
        return false;
    }
}

// ============================================================================
//  Periodic Keyframe Capture at `sMhMain::move` PRE-`orig`
// ============================================================================

bool TasRewindEngine::IsCaptureDueAt(std::uint32_t frame) const noexcept {
    if (!inited_) return false;
    const TasRewindConfig cfg = GetConfig();
    if (!cfg.enabled) return false;
    if (!ring_.HasKeyframes()) return true;
    const std::uint32_t newestKf = ring_.NewestFrame();
    const std::uint32_t interval = cfg.keyframeIntervalF;
    return newestKf != kTasRewindSlotEmpty && frame >= newestKf + interval;
}

RewindCaptureTick TasRewindEngine::OnActiveFramePre(std::uintptr_t mhMain,
                                                    std::uint32_t  mainTid,
                                                    std::uint32_t  curFrame,
                                                    bool           requireSingleThread) noexcept {
    RewindCaptureTick tick{};
    if (!inited_) return tick;
    diag_.TickPostRestoreVehWindow();

    // Pillar D (S6): Drain all queued config/clear requests strictly on the main thread
    // BEFORE any capture or epoch check!
    DrainPendingMainThreadOps();

    const TasRewindConfig cfg = GetConfig();
    if (!cfg.enabled) {
        status_.store(TasRewindStatus::Disabled, std::memory_order_release);
        return tick;
    }

    RefreshBootStatus();
    if (isD3D12_.load(std::memory_order_acquire)) {
        status_.store(TasRewindStatus::Dx12Unsupported, std::memory_order_release);
        return tick;
    }
    const MhwTasBootApi* api = bootApi_.load(std::memory_order_acquire);
    if (!api || !bootPresent_.load(std::memory_order_acquire)) {
        status_.store(TasRewindStatus::NoBootDll, std::memory_order_release);
        return tick;
    }

    const bool segAct = segregationActive_.load(std::memory_order_acquire);
    if (segAct != dataRunsIncludeWwise_) {
        RebuildDataBssRuns(segAct);
    }

    // Pillar A (S2): CommitCaptureEpoch runs at the END of CaptureKeyframe while allocBarrier is held;
    // on any non-capture / deferred / failed frame this RAII guard advances OnFrameAdvance(curFrame + 1U).
    struct ScopedFrameAdvance {
        const MhwTasBootApi* api       = nullptr;
        std::uint32_t        nextFrame = 0U;
        bool                 committed = false;
        ~ScopedFrameAdvance() noexcept {
            if (!committed && api && api->OnFrameAdvance) {
                api->OnFrameAdvance(nextFrame);
            }
        }
    } frameAdvanceGuard{ api, curFrame + 1U, false };

    // Mechanism 4A Scope Guardrails
    auto logSkipThrottled = [&](std::uint32_t code, const char* fmt, ...) noexcept {
        if (!log_) return;
        const std::uint64_t nowMs = ::GetTickCount64();
        if (code == lastCaptureSkipCode_ && (nowMs - lastCaptureSkipLogMs_) < 2000ULL) return;
        lastCaptureSkipCode_  = code;
        lastCaptureSkipLogMs_ = nowMs;
        char msg[256]{};
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        Logf("capture skipped @ F%u: %s", curFrame, msg);
    };

    std::uint32_t curQid = 0U;
    const std::uint32_t gFlags = PollScopeGuardrailsSEH(mhMain, curQid);
    if ((gFlags & kGuardrailAutoClearMask) != 0U) {
        if (ring_.HasKeyframes() || ring_.MinProtectedFrame() != kTasRewindSlotEmpty) {
            char reason[64]{};
            std::snprintf(reason, sizeof(reason), "guardrail_0x%02X", gFlags);
            ClearAll(reason);
        }
        logSkipThrottled(0x100U | gFlags, "guardrail auto-clear flags=0x%02X (Q%u)", gFlags, curQid);
        status_.store(TasRewindStatus::Ready, std::memory_order_release);
        return tick;
    }
    if ((gFlags & kGuardrailAsyncLoading) != 0U) {
        // Block keyframe capture while async streaming/loading or fade-out is active
        logSkipThrottled(0x200U | gFlags, "async loading / fade-out active (flags=0x%02X)", gFlags);
        status_.store(TasRewindStatus::Ready, std::memory_order_release);
        return tick;
    }
    if ((gFlags & kGuardrailPlayerDead) != 0U) {
        // Pause new rolling KF capture while hunter is carted (hp <= 0), preserving the ring
        logSkipThrottled(0x200U | gFlags, "player dead / carted (ring preserved, flags=0x%02X)", gFlags);
        status_.store(TasRewindStatus::Ready, std::memory_order_release);
        return tick;
    }

    // Proactive 70% quarantine journal watermark eviction
    constexpr std::uint32_t kQuarantineReleaseWatermark = 734003U; // 70% of 1,048,576
    constexpr std::uint32_t kQuarantineAddRefWatermark  = 734003U; // 70% of 1,048,576
    constexpr std::uint32_t kQuarantineBirthWatermark   = 367001U; // 70% of 524,288
    if (ring_.KeyframeCount() > 1U && api->EvictEpochsBefore &&
        (cachedBootStatus_.quarantinePending >= kQuarantineReleaseWatermark ||
         cachedBootStatus_.addRefPending     >= kQuarantineAddRefWatermark  ||
         cachedBootStatus_.birthPending      >= kQuarantineBirthWatermark)) {
        const std::uint32_t kfBefore       = ring_.KeyframeCount();
        const std::uint32_t oldMinProt     = ring_.MinProtectedFrame();
        const std::uint64_t clearGenBefore = ring_.RingClearGeneration();
        const std::uint32_t toEvict        = (kfBefore > 8U) ? (kfBefore / 4U) : ((kfBefore >= 4U) ? 2U : 1U);
        const std::uint32_t evicted        = ring_.EvictOldestKeyframes(toEvict, /*minKeep=*/1U);
        SyncRingQueryCache();
        if (evicted > 0U || ring_.RingClearGeneration() != clearGenBefore) {
            const std::uint32_t newMinProt = ring_.MinProtectedFrame();
            std::uint32_t flushedRel = 0U;
            if (newMinProt == kTasRewindSlotEmpty) {
                PropagateBootEpochEviction();
            } else {
                flushedRel = api->EvictEpochsBefore(newMinProt);
            }
            RefreshBootStatus();
            diag_.RecordEvent(curFrame,
                              "QuarWatermarkEvict(evict=%u minProt=%u->%u flushed=%u rel=%u addRef=%u birth=%u)",
                              evicted, oldMinProt, newMinProt, flushedRel,
                              cachedBootStatus_.quarantinePending,
                              cachedBootStatus_.addRefPending,
                              cachedBootStatus_.birthPending);
            Logf("quarantine watermark eviction @ F%u: evicted=%u kfs (%u->%u) minProt=%u->%u flushedRel=%u (rel=%u addRef=%u birth=%u)",
                 curFrame, evicted, kfBefore, ring_.KeyframeCount(),
                 oldMinProt, newMinProt, flushedRel,
                 cachedBootStatus_.quarantinePending,
                 cachedBootStatus_.addRefPending,
                 cachedBootStatus_.birthPending);
        }
    }

    const std::uint32_t interval = static_cast<std::uint32_t>(cfg.keyframeIntervalF);
    const bool needBaseline = !ring_.HasKeyframes();
    const std::uint32_t newestKf = ring_.NewestFrame();
    const bool dueKeyframe  = needBaseline ||
                              (interval > 0U &&
                               newestKf != kTasRewindSlotEmpty &&
                               curFrame >= newestKf + interval);
    if (!dueKeyframe) {
        captureDeferCount_ = 0U;
        status_.store(TasRewindStatus::Ready, std::memory_order_release);
        return tick;
    }
    tick.due = true;

    std::uint32_t qTNum = 0U;
    std::uint64_t qCH = 0ULL, qCT = 0ULL;
    std::uint8_t  qDx12 = 0U, qRBusy = 0U;
    if (!mhw_state::CheckQuiescentSEH(exeBase_, mhMain, &qTNum, &qCH, &qCT, &qDx12, &qRBusy, requireSingleThread)) {
        tick.notQuiescentThreads = (qTNum != 1U && qCH == qCT && qDx12 == 0U && qRBusy == 0U);
        if (!tick.notQuiescentThreads) {
            logSkipThrottled(0x300U, "not quiescent (tNum=%u cH=%llu cT=%llu dx12=%u rBusy=%u)",
                             qTNum, static_cast<unsigned long long>(qCH), static_cast<unsigned long long>(qCT),
                             static_cast<unsigned>(qDx12), static_cast<unsigned>(qRBusy));
        }
        status_.store(TasRewindStatus::Ready, std::memory_order_release);
        return tick;
    }

    // Commit any previous background LZ4/Mirror job BEFORE acquiring capture barriers (normally ~1 us!).
    FlushRingAndEvictBootEpochs(/*enforceBudget=*/true);

    // Recompute `needBaseline` AFTER flushing pending compression
    const bool needBaselineAfterFlush = !ring_.HasKeyframes() || ring_.IsMirrorDetached();

    mhw_state::ScopedCaptureUiGate      uiGate(gateCtrl_);
    mhw_state::ScopedCaptureWwiseGate   wwiseGate(gateCtrl_);
    mhw_state::ScopedCaptureMonCs       monCsGuard;
    mhw_state::ScopedBootRestoreBarrier allocBarrier;

    LARGE_INTEGER capFreq{}, capT0{}, capTBar{}, capTPoll{}, capTCol{}, capT1{};
    ::QueryPerformanceFrequency(&capFreq);
    ::QueryPerformanceCounter(&capT0);

    std::unique_ptr<mhw_state::ScopedRewindThreadGates> baselineGates;
    bool armedBaselineThisTick = false;
    if (needBaselineAfterFlush) {
        status_.store(TasRewindStatus::Capturing, std::memory_order_release);
        // P0: If boot hit quarantine/chunk-table overflow, ClearAll() BEFORE SetRewindArmed()
        RefreshBootStatus();
        if (cachedBootStatus_.quarantineOverflow != 0U || cachedBootStatus_.chunkTableOverflow != 0U) {
            ClearAll("boot_overflow_rearm");
            RefreshBootStatus();
        }
        // S2: Arm at `curFrame` (NOT `curFrame + 1U`)
        if (api->SetRewindArmed) {
            (void)api->SetRewindArmed(true, curFrame);
            armedBaselineThisTick = true;
        }
        baselineGates = std::make_unique<mhw_state::ScopedRewindThreadGates>(
            exeBase_, mainTid, gateCtrl_, 100U);
        if (!baselineGates->allClean) {
            if (armedBaselineThisTick && ring_.MinProtectedFrame() == kTasRewindSlotEmpty) {
                PropagateBootEpochEviction();
            }
            logSkipThrottled(0x350U, "baseline capture thread gates timeout (100ms)");
            status_.store(TasRewindStatus::Ready, std::memory_order_release);
            return tick;
        }
        if (!allocBarrier.Acquire(api, 50U)) {
            if (armedBaselineThisTick && ring_.MinProtectedFrame() == kTasRewindSlotEmpty) {
                PropagateBootEpochEviction();
            }
            logSkipThrottled(0x351U, "baseline capture alloc barrier timeout (50ms)");
            status_.store(TasRewindStatus::Ready, std::memory_order_release);
            return tick;
        }
    } else {
        const mhw_state::IncrementalCaptureGateResult incRes =
            mhw_state::TryAcquireIncrementalCaptureGatesSEH(
                exeBase_, mainTid, api, gateCtrl_,
                uiGate, wwiseGate, monCsGuard, allocBarrier, captureDeferCount_);
        if (!incRes.acquired) {
            if (incRes.shouldLog) {
                if (incRes.skipCode == 0x360U) {
                    logSkipThrottled(incRes.skipCode, "%s (state=%u)", incRes.skipReason, incRes.wwiseState);
                } else {
                    logSkipThrottled(incRes.skipCode, "%s", incRes.skipReason);
                }
            }
            status_.store(TasRewindStatus::Ready, std::memory_order_release);
            return tick;
        }
        status_.store(TasRewindStatus::Capturing, std::memory_order_release);
    }

    ::QueryPerformanceCounter(&capTBar);

    // Poll dirty pages from MEM_WRITE_WATCH (atomic reset).
    RefreshBootStatus();
    bool dirtyValid = false;
    bool polledAndResetWatch = false;
    std::uint32_t dirtyCnt = 0U;
    if (needBaselineAfterFlush || dirtyWatchLost_) {
        if (api->PollDirtyPages) {
            (void)api->PollDirtyPages(nullptr, 0U, true);
            polledAndResetWatch = true;
        }
    } else if (api->PollDirtyPages && !dirtyPageScratch_.empty()) {
        const std::uint32_t got = api->PollDirtyPages(
            dirtyPageScratch_.data(), static_cast<std::uint32_t>(dirtyPageScratch_.size()), true);
        polledAndResetWatch = true;
        if (got != 0xFFFFFFFFU) {
            dirtyCnt   = got;
            dirtyValid = true;
        }
    }
    lastChunkGen_ = cachedBootStatus_.chunkGeneration;

    ::QueryPerformanceCounter(&capTPoll);

    auto& chunks = chunksScratch_;
    TasRewindExternalState ext{};
    if (!CollectLiveChunksAndHeaders(chunks, ext.arenaHeaders, segAct)) {
        allocBarrier.Release();
        uiGate.Release();
        monCsGuard.Release();
        wwiseGate.Release();
        baselineGates.reset();
        if (polledAndResetWatch && !needBaselineAfterFlush) {
            dirtyWatchLost_ = true;
        }
        if (armedBaselineThisTick && ring_.MinProtectedFrame() == kTasRewindSlotEmpty) {
            PropagateBootEpochEviction();
        }
        logSkipThrottled(0x400U, "CollectLiveChunksAndHeaders returned 0 chunks (seg=%d)", segAct ? 1 : 0);
        status_.store(TasRewindStatus::Ready, std::memory_order_release);
        return tick;
    }
    (void)CaptureExternalBlobs(ext);

    ::QueryPerformanceCounter(&capTCol);

    const std::uint64_t clearGenBefore = ring_.RingClearGeneration();

    const TasRewindCaptureResult capRes = ring_.CaptureKeyframe(
        curFrame,
        chunks.data(), chunks.size(),
        dirtyPageScratch_.data(), dirtyCnt, dirtyValid,
        exeBase_ + mhw_state::kRvaDataBssStart,
        dataRuns_.data(), dataRuns_.size(),
        std::move(ext),
        /*verifyWriteWatch=*/false,
        /*asyncCompress=*/true);

    // Pillar A (S1/S2): Commit capture epoch STRICTLY AT THE END of `CaptureKeyframe` while
    // `allocBarrier` is STILL held!
    if (capRes.ok) {
        if (MhwTasBoot_HasCommitCaptureEpoch(api)) {
            api->CommitCaptureEpoch(curFrame);
            frameAdvanceGuard.committed = true;
        } else if (api->OnFrameAdvance) {
            api->OnFrameAdvance(curFrame + 1U);
            frameAdvanceGuard.committed = true;
        }
    }

    // Release all capture barriers IMMEDIATELY after raw snapshot staging + epoch commit complete!
    allocBarrier.Release();
    uiGate.Release();
    monCsGuard.Release();
    wwiseGate.Release();
    baselineGates.reset();

    SyncRingQueryCache();

    ::QueryPerformanceCounter(&capT1);
    const double capMs  = QpcElapsedMs(capT0, capT1, capFreq);
    const double barMs  = QpcElapsedMs(capT0, capTBar, capFreq);
    const double pollMs = QpcElapsedMs(capTBar, capTPoll, capFreq);
    const double colMs  = QpcElapsedMs(capTPoll, capTCol, capFreq);
    const double stgMs  = QpcElapsedMs(capTCol, capT1, capFreq);

    const bool ringClearedDuringCapture = (ring_.RingClearGeneration() != clearGenBefore);

    if (capRes.ok) {
        tick.captured  = true;
        tick.baseline  = capRes.wasBaseline;
        tick.captureUs = static_cast<std::uint32_t>(capMs * 1000.0 + 0.5);
        dirtyWatchLost_      = false;
        lastCaptureSkipCode_ = 0U;
        if (capRes.wwMissedPages > 0U) {
            Logf("WARNING: CaptureKF @ F%u repaired %u MEM_WRITE_WATCH missed pages (first slot=0x%02X @0x%llX)",
                 curFrame, capRes.wwMissedPages, capRes.wwMissedFirstSlot,
                 static_cast<unsigned long long>(capRes.wwMissedFirstBase));
        }
        if (ringClearedDuringCapture || capRes.evictedCount > 0U) {
            PropagateBootEpochEviction();
        }
        if (capRes.wasBaseline || (!capRes.wasBaseline && capMs > 5.0)) {
            diag_.RecordEvent(curFrame,
                              "CaptureKF(base=%d dirty=%u capMs=%.2f bar=%.2f poll=%.2f col=%.2f stg=%.2f comp=%zuB evict=%u)",
                              capRes.wasBaseline ? 1 : 0, capRes.dirtyPagesStored, capMs, barMs, pollMs, colMs, stgMs,
                              capRes.compressedBytes, capRes.evictedCount);
            const TasRewindRingStats rs = ring_.GetStats();
            Logf("CaptureKF @ F%u (base=%d chunks=%zu dirty=%u capMs=%.2f [bar=%.2f poll=%.2f col=%.2f stg=%.2f] comp=%zuB kfs=%u ram=%lluMB seg=%d)",
                 curFrame, capRes.wasBaseline ? 1 : 0, chunks.size(),
                 capRes.dirtyPagesStored, capMs, barMs, pollMs, colMs, stgMs,
                 capRes.compressedBytes,
                 rs.keyframeCount,
                 static_cast<unsigned long long>(rs.totalUsedBytes / (1024ULL * 1024ULL)),
                 segAct ? 1 : 0);
        }
    } else {
        if (polledAndResetWatch && !needBaselineAfterFlush) {
            dirtyWatchLost_ = true;
        }
        if (ringClearedDuringCapture || (armedBaselineThisTick && ring_.MinProtectedFrame() == kTasRewindSlotEmpty)) {
            PropagateBootEpochEviction();
        }
        logSkipThrottled(0x500U, "ring_.CaptureKeyframe failed (chunks=%zu)", chunks.size());
    }

    status_.store(TasRewindStatus::Ready, std::memory_order_release);
    return tick;
}

std::uint32_t TasRewindEngine::TrimToWindow(std::uint32_t keepF) noexcept {
    if (!inited_ || keepF == 0U) return 0U;
    std::vector<std::uint32_t> kfs;
    ring_.CopyKeyframeFrames(kfs);
    if (kfs.size() < 2U) return 0U;
    const std::uint32_t newest = kfs.back();
    if (newest < keepF) return 0U;
    const std::uint32_t edge = newest - keepF;
    // 最早那个关键帧只有在第二早的也已经 <= edge 时才没用
    std::uint32_t drop = 0U;
    while (drop + 1U < kfs.size() && kfs[drop + 1U] <= edge) ++drop;
    if (drop == 0U) return 0U;
    const std::uint64_t clearGenBefore = ring_.RingClearGeneration();
    const std::uint32_t evicted = ring_.EvictOldestKeyframes(drop, /*minKeep=*/1U);
    SyncRingQueryCache();
    if (evicted > 0U || ring_.RingClearGeneration() != clearGenBefore) {
        PropagateBootEpochEviction();
    }
    return evicted;
}

// ============================================================================
//  Full 4-Pillar Restore
// ============================================================================

bool TasRewindEngine::ExecuteRestoreToKeyframe(std::uintptr_t mhMain,
                                               std::uint32_t  mainTid,
                                               std::uint32_t  curFrame,
                                               std::uint32_t  keyframeFrame,
                                               bool           requireSingleThread,
                                               std::string*   outErr,
                                               bool*          outMemRestored) noexcept {
    if (outMemRestored) *outMemRestored = false;
    DrainPendingMainThreadOps();

    const std::uint32_t targetFrame = keyframeFrame;
    std::uint32_t outRestoredFrame = keyframeFrame;

    LARGE_INTEGER freq{}, tStart{}, tEnd{};
    ::QueryPerformanceFrequency(&freq);
    ::QueryPerformanceCounter(&tStart);

    RefreshBootStatus();
    const TasRewindConfig cfg = GetConfig();
    const MhwTasBootApi* api  = bootApi_.load(std::memory_order_acquire);
    const bool segAct         = segregationActive_.load(std::memory_order_acquire);
    const std::uint32_t lastQid = guardrailTracker_.LastQuestId();

    if (!cfg.enabled || !api || !bootPresent_.load(std::memory_order_acquire) ||
        isD3D12_.load(std::memory_order_acquire)) {
        if (outErr) *outErr = "rewind unavailable (disabled / no boot / DX12)";
        return false;
    }

    auto emitFailure = [&](const char* reason,
                           bool quiescentOk,
                           bool gatesClean,
                           bool gpuOk,
                           bool wwiseOk,
                           const std::vector<RewindDanglingPtrHit>* optHits,
                           std::uint32_t critCnt,
                           std::uint32_t warnCnt) {
        RewindFailureReport rep{};
        std::snprintf(rep.reason, sizeof(rep.reason), "%s", reason ? reason : "UNKNOWN_ERROR");
        std::snprintf(rep.tapeName, sizeof(rep.tapeName), "btd");
        rep.questId            = lastQid;
        rep.fromFrame          = curFrame;
        rep.toFrame            = targetFrame;
        rep.keyframeFrame      = keyframeFrame;
        ::QueryPerformanceCounter(&tEnd);
        rep.restoreMs          = QpcElapsedMs(tStart, tEnd, freq);
        const TasRewindRingStats rs = ring_.GetStats();
        rep.ringKeyframes      = rs.keyframeCount;
        rep.ringOldestFrame    = rs.oldestFrame;
        rep.ringNewestFrame    = rs.newestFrame;
        rep.ringUsedMb         = static_cast<std::uint32_t>(rs.totalUsedBytes / (1024ULL * 1024ULL));
        rep.ringBudgetMb       = cfg.ramBudgetMb;
        rep.quiescentOk        = quiescentOk;
        rep.gatesClean         = gatesClean;
        rep.gpuDrainOk         = gpuOk;
        rep.wwiseDrainOk       = wwiseOk;
        rep.bootHooked         = bootPresent_.load(std::memory_order_acquire);
        rep.segregationActive  = segAct;
        rep.quarantineOverflow = (cachedBootStatus_.quarantineOverflow != 0U || cachedBootStatus_.chunkTableOverflow != 0U);
        rep.guardrailFlags     = lastGuardrailFlags_.load(std::memory_order_acquire);
        rep.scannerCriticalCount = critCnt;
        rep.scannerWarningCount  = warnCnt;
        if (optHits) rep.scannerHits = *optHits;

        char baseName[64]{};
        (void)diag_.EmitFailureLog(rep, baseName);
        Logf("REWIND FAILURE (%s)%s%s", rep.reason, baseName[0] ? " -> logs\\" : "", baseName);
        if (outErr) {
            *outErr = rep.reason;
        }
    };

    // Pre-check: hard fail-safe guard before entering Phase A
    if (cachedBootStatus_.quarantineOverflow != 0U || cachedBootStatus_.chunkTableOverflow != 0U) {
        const bool isChunkOvf = (cachedBootStatus_.chunkTableOverflow != 0U);
        Logf("ERROR: boot overflow before restore (quarOvf=%u chunkOvf=%u rel=%u addRef=%u birth=%u chunks=%u/%u zombies=%u); aborting cleanly",
             static_cast<unsigned>(cachedBootStatus_.quarantineOverflow),
             static_cast<unsigned>(cachedBootStatus_.chunkTableOverflow),
             cachedBootStatus_.quarantinePending,
             cachedBootStatus_.addRefPending,
             cachedBootStatus_.birthPending,
             cachedBootStatus_.trackedChunkCount,
             cachedBootStatus_.trackedChunkCap,
             cachedBootStatus_.zombieChunkCount);
        status_.store(TasRewindStatus::Failed, std::memory_order_release);
        emitFailure(isChunkOvf ? "CHUNK_TABLE_OVERFLOW" : "QUARANTINE_JOURNAL_OVERFLOW",
                    false, false, false, false, nullptr, 0U, 0U);
        ClearAll(isChunkOvf ? "chunk_table_overflow" : "quarantine_overflow");
        return false;
    }

    if (!mhw_state::CheckQuiescentSEH(exeBase_, mhMain, nullptr, nullptr, nullptr, nullptr, nullptr,
                                      requireSingleThread)) {
        // 不算失败：调用方下一帧再试
        if (outErr) *outErr = "NOT_QUIESCENT_AT_RESTORE";
        return false;
    }

    // Flush any in-flight background staged Mirror/LZ4 worker WITHOUT enforcing budget
    FlushRingAndEvictBootEpochs(/*enforceBudget=*/false);

    // Fetch target external state's Wwise GameObjIDs + allocator headers beforehand
    TasRewindExternalState targetExtPreview{};
    if (!ring_.GetKeyframeExternalState(keyframeFrame, targetExtPreview)) {
        if (outErr) *outErr = "TARGET_KEYFRAME_NOT_IN_RING";
        return false;
    }

    status_.store(TasRewindStatus::Restoring, std::memory_order_release);
    diag_.BeginRestoreVehWindow(curFrame, targetFrame, keyframeFrame, mainTid, "btd", lastQid);

    // ========================================================================
    //  PHASE A — READ-ONLY PRE-FLIGHT (ZERO IRREVERSIBLE MUTATION! Pillar B/S3)
    // ========================================================================

    // A1: Pillar 4 Cooperative Thread Gates (250ms timeout -> ABORT BEFORE TOUCHING RAM!)
    mhw_state::ScopedRewindThreadGates gates(exeBase_, mainTid, gateCtrl_, mhw_state::kDefaultGateTimeoutMs);
    if (!gates.allClean) {
        diag_.DisarmVehWindow();
        status_.store(TasRewindStatus::Failed, std::memory_order_release);
        emitFailure("THREAD_GATE_TIMEOUT_250MS", true, false, false, false, nullptr, 0U, 0U);
        return false;
    }

    // A2: Pillar 1 async RenderDestroyThread idle wait STRICTLY BEFORE DX11 Immediate Context drain!
    const bool destroyIdle = mhw_state::WaitRenderDestroyThreadIdleSEH(exeBase_, 100U);
    const bool gpuOk       = destroyIdle && mhw_state::DrainDx11GpuSEH(exeBase_);
    if (!gpuOk) {
        diag_.DisarmVehWindow();
        status_.store(TasRewindStatus::Failed, std::memory_order_release);
        emitFailure(destroyIdle ? "GPU_DRAIN_TIMEOUT" : "RENDER_DESTROY_THREAD_TIMEOUT",
                    true, true, false, false, nullptr, 0U, 0U);
        return false;
    }

    // A3: Acquire Structural Allocator Restore Barrier BEFORE any destruction or VA pre-flight!
    mhw_state::ScopedBootRestoreBarrier barrier;
    if (!barrier.Acquire(api, mhw_state::kDefaultGateTimeoutMs)) {
        diag_.DisarmVehWindow();
        status_.store(TasRewindStatus::Failed, std::memory_order_release);
        emitFailure("ALLOCATOR_RESTORE_BARRIER_TIMEOUT_250MS", true, true, gpuOk, false, nullptr, 0U, 0U);
        return false;
    }

    // A4: Verify boot overflow flags under barrier (zero concurrent alloc/quarantine writers!)
    RefreshBootStatus();
    if (cachedBootStatus_.quarantineOverflow != 0U || cachedBootStatus_.chunkTableOverflow != 0U) {
        const bool isChunkOvf = (cachedBootStatus_.chunkTableOverflow != 0U);
        barrier.Release();
        Logf("ERROR: boot overflow under barrier (quarOvf=%u chunkOvf=%u rel=%u addRef=%u birth=%u chunks=%u/%u); aborting cleanly BEFORE mutation",
             static_cast<unsigned>(cachedBootStatus_.quarantineOverflow),
             static_cast<unsigned>(cachedBootStatus_.chunkTableOverflow),
             cachedBootStatus_.quarantinePending,
             cachedBootStatus_.addRefPending,
             cachedBootStatus_.birthPending,
             cachedBootStatus_.trackedChunkCount,
             cachedBootStatus_.trackedChunkCap);
        diag_.DisarmVehWindow();
        status_.store(TasRewindStatus::Failed, std::memory_order_release);
        emitFailure(isChunkOvf ? "CHUNK_TABLE_OVERFLOW" : "QUARANTINE_JOURNAL_OVERFLOW",
                    true, true, gpuOk, false, nullptr, 0U, 0U);
        ClearAll(isChunkOvf ? "chunk_table_overflow" : "quarantine_overflow");
        return false;
    }

    // A5: Read-Only VA Pre-Flight Validation of 100% target chunks, `.data/.bss` runs,
    //     `arenaHeaders`, and critical live overlay targets — ZERO mutation before 100% pass!
    TasRewindPreflightFail pfFail{};
    bool preflightOk = ring_.PreflightValidateKeyframe(keyframeFrame, exeBase_ + mhw_state::kRvaDataBssStart,
                                                       dataRuns_.data(), dataRuns_.size(), &pfFail);
    if (preflightOk) {
        mhw_state::PreflightFailure statePf{};
        if (!mhw_state::PreflightValidateArenaHeaders(targetExtPreview.arenaHeaders, statePf) ||
            !mhw_state::PreflightValidateRenderOverlaysSEH(exeBase_, statePf)) {
            pfFail.kind  = statePf.kind;
            pfFail.slot  = statePf.slot;
            pfFail.base  = statePf.base;
            pfFail.bytes = statePf.bytes;
            preflightOk  = false;
        }
    }
    if (!preflightOk) {
        barrier.Release();
        Logf("ERROR: Phase A VA pre-flight FAILED (kind=%s slot=0x%X base=0x%llX size=%zu); aborting restore BEFORE any destruction",
             pfFail.kind ? pfFail.kind : "unknown",
             pfFail.slot,
             static_cast<unsigned long long>(pfFail.base),
             pfFail.bytes);
        diag_.RecordEvent(keyframeFrame, "PreflightAbort(kind=%s slot=0x%X base=0x%llX sz=%zu)",
                          pfFail.kind ? pfFail.kind : "unknown",
                          pfFail.slot,
                          static_cast<unsigned long long>(pfFail.base),
                          pfFail.bytes);
        diag_.DisarmVehWindow();
        status_.store(TasRewindStatus::Failed, std::memory_order_release);
        emitFailure("PREFLIGHT_VA_UNMAPPED", true, true, gpuOk, false, nullptr, 0U, 0U);
        return false;
    }

    // ========================================================================
    //  PHASE B — ATOMIC COMMIT (All Phase A Pre-Conditions Verified!)
    // ========================================================================

    bool wwiseOk = false;
    auto fatalRestoreAbort = [&](const char* reason) noexcept -> bool {
        barrier.Release();
        diag_.DisarmVehWindow();
        Logf("FATAL_RESTORE_ABORT (%s) during F%u->KF%u: disarming rewind & clearing ring.",
             reason ? reason : "UNKNOWN", curFrame, keyframeFrame);
        emitFailure(reason ? reason : "FATAL_RESTORE_ABORT", true, true, gpuOk, wwiseOk, nullptr, 0U, 0U);
        ClearAll(reason ? reason : "fatal_restore_abort");
        status_.store(TasRewindStatus::Failed, std::memory_order_release);
        return false;
    };

    // B1: Pillar 2 Wwise Pre-Restore Drain & Diff (`T1 \ T0` unregister).
    //     Temporarily release `barrier` ONLY around AK::RenderAudio drain so AK Audio Thread can
    //     run `AK::FreeHook` in excluded `Slot 0x22` without blocking on `ScopedAllocBarrier`,
    //     while `ScopedRewindThreadGates` STILL holds UI/StreamLoop/Loader/WwiseQ1 parked!
    barrier.Release();
    std::vector<std::uint64_t> wwiseIdsT1;
    wwiseOk = mhw_state::PreRestoreWwiseDrainAndDiffSEH(
        exeBase_, targetExtPreview.wwiseGameObjIds, &gateCtrl_.WwiseParked(), wwiseIdsT1);

    // Re-acquire `ScopedBootRestoreBarrier` strictly BEFORE `RollbackToEpoch` & RAM writeback!
    if (!barrier.Acquire(api, mhw_state::kDefaultGateTimeoutMs)) {
        return fatalRestoreAbort("POST_WWISE_BARRIER_TIMEOUT");
    }

    // B2: Mechanism 3 Refcount-Conserving Epoch Rollback — STRICTLY INSIDE `ScopedBootRestoreBarrier`!
    if (api->RollbackToEpoch) {
        const bool rbClean = api->RollbackToEpoch(keyframeFrame);
        if (!rbClean) {
            Logf("ERROR: RollbackToEpoch(KF=%u) returned false (overflow/unclean rollback)", keyframeFrame);
            return fatalRestoreAbort("ROLLBACK_TO_EPOCH_FAILED");
        }
        (void)mhw_state::WaitRenderDestroyThreadIdleSEH(exeBase_, 5U);
    }

    // B3: Save Post-Rollback Live Render/Resource Spans + Live OS CRITICAL_SECTIONs + Excluded Allocator Headers
    std::uintptr_t                 liveCD3DPtr = 0U;
    std::uintptr_t                 liveResPtr  = 0U;
    mhw_state::SMhRenderLiveSpans  liveRender{};
    mhw_state::SPrimitiveLiveSpans livePrim{};
    static mhw_state::SavedCritSecs s_liveCritSecs{};
    std::vector<std::uintptr_t> snapAllocPtrs;
    snapAllocPtrs.reserve(targetExtPreview.arenaHeaders.size());
    for (const auto& h : targetExtPreview.arenaHeaders) {
        if (mhw_state::IsValidUserPtr(h.allocPtr)) snapAllocPtrs.push_back(h.allocPtr);
    }
    mhw_state::SaveRenderSpansSEH(exeBase_, overlayCD3DRender_.Data(), liveCD3DPtr, liveRender, livePrim,
                                  overlaySMhResTail_.Data(), liveResPtr);
    mhw_state::SaveLiveCritSecsSEH(exeBase_, snapAllocPtrs.data(),
                                   static_cast<std::uint32_t>(snapAllocPtrs.size()), s_liveCritSecs);

    // B4: Poll post-newest dirty pages & apply Mirror/Reverse-Delta to live RAM
    RefreshBootStatus();
    const std::uint64_t preRestoreChunkGen = cachedBootStatus_.chunkGeneration;
    const std::uint32_t minProtBefore      = ring_.MinProtectedFrame();
    TasRewindExternalState restoredExt{};
    bool          postDirtyValid = false;
    std::uint32_t postDirtyCnt   = 0U;
    if (dirtyWatchLost_) {
        if (api->PollDirtyPages) {
            (void)api->PollDirtyPages(nullptr, 0U, true);
        }
        postDirtyValid = false;
    } else if (api->PollDirtyPages && !dirtyPageScratch_.empty()) {
        const std::uint32_t got = api->PollDirtyPages(
            dirtyPageScratch_.data(), static_cast<std::uint32_t>(dirtyPageScratch_.size()), true);
        if (got != 0xFFFFFFFFU) {
            postDirtyCnt   = got;
            postDirtyValid = true;
        }
    }
    const TasRewindRestoreResult rr = ring_.RestoreKeyframe(
        keyframeFrame,
        dirtyPageScratch_.data(), postDirtyCnt, postDirtyValid,
        exeBase_ + mhw_state::kRvaDataBssStart,
        dataRuns_.data(), dataRuns_.size(),
        restoredExt,
        cfg.diagScan);
    const bool memOk = rr.ok && (rr.writeFailedPages == 0U);
    outRestoredFrame = rr.restoredFrame;
    if (rr.pagesWrittenBack > 0U && outMemRestored) {
        *outMemRestored = true;
    }

    if (!memOk) {
        if (outMemRestored) *outMemRestored = true; // 写了一部分就当已改动
        Logf("ERROR: mirror writeback FAILED F%u->KF%u (ok=%d failPages=%u firstSlot=0x%X firstBase=0x%llX firstSz=%zu)",
             curFrame, keyframeFrame, rr.ok ? 1 : 0, rr.writeFailedPages, rr.firstFailedSlot,
             static_cast<unsigned long long>(rr.firstFailedBase), rr.firstFailedBytes);
        return fatalRestoreAbort("MEMORY_RESTORE_FAILED");
    }
    if (outMemRestored) *outMemRestored = true;

    // B5: Re-stamp snapshotted sim allocator headers — CHECK EVERY `SafeMemcpySEH` return value!
    std::uint32_t  failedHdrSlot = 0U;
    std::uintptr_t failedHdrPtr  = 0U;
    std::size_t    failedHdrSz   = 0U;
    if (!mhw_state::RestoreArenaHeadersSEH(restoredExt.arenaHeaders, &failedHdrSlot, &failedHdrPtr, &failedHdrSz)) {
        Logf("ERROR: arenaHeader SafeMemcpySEH failed (slot=0x%X ptr=0x%llX sz=%zu)",
             failedHdrSlot, static_cast<unsigned long long>(failedHdrPtr), failedHdrSz);
        return fatalRestoreAbort("ARENA_HEADER_RESTORE_FAILED");
    }

    // Reset MEM_WRITE_WATCH right after Mirror(T0) + arenaHeaders writeback and STRICTLY BEFORE
    // live overlays (`RestoreRenderSpansSEH` + `RestoreLiveCritSecsSEH`), so any live T1 values
    // intentionally written back into watched sim pages remain dirty in hardware write-watch.
    if (api->PollDirtyPages) {
        (void)api->PollDirtyPages(nullptr, 0U, true);
    }

    // Re-stamp Live Render/Resource Overlays + Live OS CRITICAL_SECTIONs — CHECK ALL return values!
    const bool renderSpanOk = mhw_state::RestoreRenderSpansSEH(overlayCD3DRender_.Data(), liveCD3DPtr, liveRender, livePrim,
                                                               overlaySMhResTail_.Data(), liveResPtr);
    const bool critSecOk    = mhw_state::RestoreLiveCritSecsSEH(s_liveCritSecs);
    if (!renderSpanOk || !critSecOk) {
        Logf("ERROR: overlay restore failed (renderSpanOk=%d critSecOk=%d)", renderSpanOk ? 1 : 0, critSecOk ? 1 : 0);
        return fatalRestoreAbort("OVERLAY_RESTORE_FAILED");
    }

    (void)ring_.InvalidateSlotsAfter(outRestoredFrame);

    dirtyWatchLost_ = false;
    if (api->OnFrameAdvance) {
        api->OnFrameAdvance(outRestoredFrame + 1U);
    }
    RefreshBootStatus();
    lastChunkGen_ = cachedBootStatus_.chunkGeneration;
    SyncRingQueryCache();

    // Enumerate excluded regions dynamically (NO 8192U cap! S1)
    std::vector<MhwTasBootRegion> exclRegs;
    if (api->EnumExcludedRegions) {
        mhw_state::EnumBootRegionsDynamic(api->EnumExcludedRegions, exclRegs);
    }

    // Phase 6: Optional Mechanism 4B Dangling-Pointer Scanner (while barrier & thread gates are STILL held!)
    if (cfg.diagScan) {
        std::vector<TasRewindLiveChunkDesc> simSpans;
        ring_.GetMirrorChunkSpans(simSpans);
        std::vector<RewindDanglingPtrHit> hits;
        std::uint32_t critCnt = 0U, warnCnt = 0U;
        diag_.RunDanglingPointerScanSEH(simSpans.data(), simSpans.size(),
                                        exclRegs.data(), exclRegs.size(),
                                        hits, critCnt, warnCnt);
        if (critCnt > 0U) {
            emitFailure("DANGLING_POINTER_SCAN_CRITICAL_HITS",
                        true, true, gpuOk, wwiseOk, &hits, critCnt, warnCnt);
        }
    }

    // B6: Release `ScopedBootRestoreBarrier` BEFORE boot epoch eviction, post-restore DX11
    //     drawlist neutralization, GPU temporal history resets, and Phase 7 Wwise RenderAudio!
    barrier.Release();

    // P2: Propagate boot epoch eviction whenever Phase B raised `MinProtectedFrame()`
    if (ring_.MinProtectedFrame() != minProtBefore) {
        PropagateBootEpochEviction();
        RefreshBootStatus();
    }

    // Post-restore stale DX11 drawlist neutralization + native GPU temporal history resets + Font/SDF atlas re-arm.
    const mhw_state::DrawNeutralizeStats staleDrawSt = mhw_state::NeutralizeStaleDx11DrawListSEH(
        exeBase_, exeEnd_, exclRegs.data(), exclRegs.size());
    mhw_state::ArmGpuTemporalHistoryResetsSEH(exeBase_);
    mhw_state::RearmGuiTextureAtlasesSEH(exeBase_);
    mhw_state::RearmGuiDynamicVertexDirtyFlagsSEH(exeBase_);

    // Phase 7: Pillar 2 Wwise Post-Restore Diff (`T0 \ T1` re-register)
    mhw_state::PostRestoreWwiseResyncSEH(exeBase_, restoredExt.wwiseGameObjIds, wwiseIdsT1, &gateCtrl_.WwiseParked());

    ::QueryPerformanceCounter(&tEnd);
    const double elapsedMs = QpcElapsedMs(tStart, tEnd, freq);
    lastRestoreMs_.store(static_cast<std::uint32_t>(elapsedMs + 0.5), std::memory_order_release);

    Logf("restore F%u->KF%u in %.1fms: postDirty=%d(%u) steps=%u wrPages=%u repaired=%u(slot=0x%02X@0x%llX) staleNop=%u/%u gen=%llu/%llu gpu=%d ww=%d",
         curFrame, outRestoredFrame, elapsedMs,
         postDirtyValid ? 1 : 0, postDirtyCnt, rr.stepsWalked, rr.pagesWrittenBack,
         rr.verifyRepairedPages, rr.verifyFirstSlot,
         static_cast<unsigned long long>(rr.verifyFirstBase),
         staleDrawSt.neutralizedToNop, staleDrawSt.visited,
         static_cast<unsigned long long>(lastChunkGen_),
         static_cast<unsigned long long>(preRestoreChunkGen),
         gpuOk ? 1 : 0, wwiseOk ? 1 : 0);
    diag_.RecordEvent(outRestoredFrame, "RestoreKF(F%u->F%u in %.1fms gpu=%d ww=%d)",
                      curFrame, outRestoredFrame, elapsedMs, gpuOk ? 1 : 0, wwiseOk ? 1 : 0);
    status_.store(TasRewindStatus::Ready, std::memory_order_release);
    return true;
}

// ============================================================================
//  Status
// ============================================================================

bool TasRewindEngine::IsReady() const noexcept {
    RefreshBootStatus();
    const TasRewindConfig cfg = GetConfig();
    return cfg.enabled && bootPresent_.load(std::memory_order_acquire) && !isD3D12_.load(std::memory_order_acquire);
}

bool TasRewindEngine::IsBootPresent() const noexcept {
    return bootPresent_.load(std::memory_order_acquire);
}

bool TasRewindEngine::IsD3D12() const noexcept {
    return isD3D12_.load(std::memory_order_acquire);
}

std::uint32_t TasRewindEngine::OldestFrame() const noexcept {
    std::lock_guard<std::mutex> lk(pendingMx_);
    if (pendingClearAll_ || cachedKfFrames_.empty()) return kTasRewindSlotEmpty;
    return cachedKfFrames_.front();
}

std::uint32_t TasRewindEngine::NewestFrame() const noexcept {
    std::lock_guard<std::mutex> lk(pendingMx_);
    if (pendingClearAll_ || cachedKfFrames_.empty()) return kTasRewindSlotEmpty;
    return cachedKfFrames_.back();
}

std::uint32_t TasRewindEngine::KeyframeCount() const noexcept {
    std::lock_guard<std::mutex> lk(pendingMx_);
    if (pendingClearAll_) return 0U;
    return static_cast<std::uint32_t>(cachedKfFrames_.size());
}

std::uint32_t TasRewindEngine::KeyframeAtOrBefore(std::uint32_t frame) const noexcept {
    std::lock_guard<std::mutex> lk(pendingMx_);
    if (pendingClearAll_) return kTasRewindSlotEmpty;
    std::uint32_t best = kTasRewindSlotEmpty;
    for (std::uint32_t f : cachedKfFrames_) {
        if (f > frame) break;
        best = f;
    }
    return best;
}

TasRewindRingStats TasRewindEngine::CachedRingStats() const noexcept {
    std::lock_guard<std::mutex> lk(pendingMx_);
    return cachedRingStats_;
}

} // namespace tas
