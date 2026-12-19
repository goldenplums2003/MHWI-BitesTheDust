#pragma once
// ============================================================================
//  MHW:I 15.23 Standalone TAS — Mechanism 4B Rewind Diagnostics
//  - O(log C) Dangling-Pointer Scanner across excluded arenas (`Slot 0x21`/
//    `0x22`/`0x12`/singletons/excluded `.data/.bss`) vs restored sim chunks
//  - Scoped VEH crash logger (active during restore + post-restore window)
//  - Automatic structured `rewind_failure_<YYYYMMDD_HHMMSS>.log` writer
// ============================================================================
#include "mhw_tas_boot_api.h"
#include "tas_rewind_types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace tas {

struct RewindDanglingPtrHit {
    bool           isCritical      = false; // true = points into FREE sim sub-block; false = cross-boundary LIVE ref
    char           ownerTag[32]{};          // Singleton name or excluded arena tag
    std::uintptr_t ownerAddr       = 0U;    // Field address inside excluded region
    std::uint32_t  ownerVftRva     = 0U;    // Enclosing object vtable RVA (0 if unknown)
    std::uint32_t  fieldOff        = 0U;    // Byte offset from enclosing object/singleton base
    std::uintptr_t targetAddr      = 0U;    // Pointer value landing in sim chunk
    std::uint32_t  targetSlot      = 0U;    // Owning sim allocator slot
    std::uintptr_t targetChunkBase = 0U;
    std::uintptr_t targetBlockBase = 0U;
    std::uint32_t  targetBlockSize = 0U;
    std::uint8_t   targetBlockUsed = 1U;    // 0 = FREE (CRITICAL!), 1 = LIVE
    std::uint8_t   pad[3]{};
    std::uint32_t  targetVftRva    = 0U;
};

struct RewindVehCrashInfo {
    bool           hasCrash      = false;
    std::uint32_t  exceptionCode = 0U;
    std::uint64_t  rwFlag        = 0ULL; // 0=READ, 1=WRITE, 8=EXEC
    std::uint64_t  faultAddr     = 0ULL;
    std::uint64_t  rip           = 0ULL;
    std::uint64_t  ripRva        = 0ULL;
    bool           inExe         = false;
    std::uint32_t  tid           = 0U;
    std::uint32_t  mainTid       = 0U;
    char           modName[128]{};
    std::uint64_t  regs[16]{};           // RAX..R15
    std::uint64_t  stackRvas[12]{};
    std::uint32_t  stackRvaCount = 0U;
};

struct RewindEventEntry {
    std::uint64_t tickMs = 0ULL;
    std::uint32_t frame  = 0U;
    char          text[96]{};
};

struct RewindFailureReport {
    // [META]
    char          timestamp[32]{};
    char          reason[160]{};
    char          tapeName[64]{};
    std::uint32_t questId         = 0U;
    std::uint32_t fromFrame       = 0U;
    std::uint32_t toFrame         = 0U;
    std::uint32_t keyframeFrame   = 0U;
    double        restoreMs       = 0.0;
    std::uint32_t ringKeyframes   = 0U;
    std::uint32_t ringOldestFrame = kTasRewindSlotEmpty;
    std::uint32_t ringNewestFrame = kTasRewindSlotEmpty;
    std::uint32_t ringUsedMb      = 0U;
    std::uint32_t ringBudgetMb    = 0U;

    // [TRIGGERS]
    bool          quiescentOk        = true;
    bool          gatesClean         = true;
    bool          gpuDrainOk         = true;
    bool          wwiseDrainOk       = true;
    bool          bootHooked         = false;
    bool          segregationActive  = false;
    bool          quarantineOverflow = false;
    std::uint32_t guardrailFlags     = 0U;

    // [SCANNER_HITS]
    std::uint32_t                     scannerCriticalCount = 0U;
    std::uint32_t                     scannerWarningCount  = 0U;
    std::vector<RewindDanglingPtrHit> scannerHits;

    // [VEH_CRASH]
    RewindVehCrashInfo veh{};

    // [RING_EVENTS]
    std::vector<RewindEventEntry> events;
};

class TasRewindDiag {
public:
    static constexpr std::size_t kMaxEventRing     = 32U;
    static constexpr std::size_t kMaxScannerHits   = 64U;
    static constexpr std::uint32_t kPostRestoreVehFrames = 15U;

    TasRewindDiag() noexcept = default;
    ~TasRewindDiag() noexcept { Shutdown(); }

    TasRewindDiag(const TasRewindDiag&)            = delete;
    TasRewindDiag& operator=(const TasRewindDiag&) = delete;

    void Init(std::uintptr_t exeBase, std::uintptr_t exeEnd, const char* tasDir) noexcept;
    void Shutdown() noexcept;
    void SetBootSehProbeFn(bool (__fastcall *fn)()) noexcept {
        bootSehProbeFn_.store(fn, std::memory_order_release);
    }

    // Thread-local guard for rng_tas.dll's own intentional __try/__except SEH probes
    // so first-chance VehHandler never emits false crash logs or burns vehCrashCount_.
    static void EnterLocalSehProbe() noexcept;
    static void LeaveLocalSehProbe() noexcept;
    static bool IsInLocalSehProbe() noexcept;

    struct ScopedLocalSehProbe {
        ScopedLocalSehProbe() noexcept { TasRewindDiag::EnterLocalSehProbe(); }
        ~ScopedLocalSehProbe() noexcept { TasRewindDiag::LeaveLocalSehProbe(); }
        ScopedLocalSehProbe(const ScopedLocalSehProbe&)            = delete;
        ScopedLocalSehProbe& operator=(const ScopedLocalSehProbe&) = delete;
    };

    void RecordEvent(std::uint32_t frame, const char* fmt, ...) noexcept;
    std::vector<RewindEventEntry> CopyRecentEvents() const;

    // Scoped VEH window: active during restore + 15 post-restore frames
    void BeginRestoreVehWindow(std::uint32_t fromFrame,
                               std::uint32_t toFrame,
                               std::uint32_t keyframeFrame,
                               std::uint32_t mainTid,
                               const char*   tapeName,
                               std::uint32_t questId) noexcept;
    void TickPostRestoreVehWindow() noexcept;
    void DisarmVehWindow() noexcept;

    // Mechanism 4B O(log C) Dangling-Pointer Scanner (must run while non-sim threads are parked)
    void RunDanglingPointerScanSEH(
        const TasRewindLiveChunkDesc*      simChunks,
        std::size_t                        simChunkCount,
        const MhwTasBootRegion*            excludedRegions,
        std::size_t                        excludedRegionCount,
        std::vector<RewindDanglingPtrHit>& outHits,
        std::uint32_t&                     outCriticalCount,
        std::uint32_t&                     outWarningCount) const noexcept;

    // Pure formatter (100% unit-testable offline)
    static std::string FormatFailureLog(const RewindFailureReport& rep);

    // Writes `<tasDir>\logs\rewind_failure_<YYYYMMDD_HHMMSS>.log`, bumps `failCount_`,
    // and updates `lastFailLog_`. Returns true on write success.
    bool EmitFailureLog(RewindFailureReport& rep, char outBasename[64] = nullptr) noexcept;

    std::uint32_t FailCount() const noexcept { return failCount_.load(std::memory_order_acquire); }
    void CopyLastFailLog(char outBuf[64]) const noexcept;

private:
    static long __stdcall VehHandler(void* exceptionPointers);
    static TasRewindDiag* s_activeInstance_;

    std::uintptr_t exeBase_ = 0U;
    std::uintptr_t exeEnd_  = 0U;
    char           logsDir_[300]{};
    void*          vehHandle_ = nullptr;

    std::atomic<bool (__fastcall *)()> bootSehProbeFn_{ nullptr };
    std::atomic<bool>          vehArmed_{ false };
    std::atomic<std::uint32_t> vehRemainingFrames_{ 0U };
    std::atomic<std::uint32_t> vehCrashCount_{ 0U };
    std::atomic<std::uint32_t> vehMainTid_{ 0U };
    std::atomic<std::uint32_t> vehFromFrame_{ 0U };
    std::atomic<std::uint32_t> vehToFrame_{ 0U };
    std::atomic<std::uint32_t> vehKeyframeFrame_{ 0U };
    std::atomic<std::uint32_t> vehQuestId_{ 0U };
    char                       vehTapeName_[64]{};

    std::atomic<std::uint32_t> failCount_{ 0U };
    mutable std::mutex         diagMx_;
    char                       lastFailLog_[64]{};
    RewindEventEntry           eventRing_[kMaxEventRing]{};
    std::uint32_t              eventWritePos_ = 0U;
    std::uint32_t              eventCount_    = 0U;
};

} // namespace tas
