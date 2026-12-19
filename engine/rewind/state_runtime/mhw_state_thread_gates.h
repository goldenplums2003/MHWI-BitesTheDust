#pragma once
// ============================================================================
//  MHW:I 15.23 Engine State Runtime — Cooperative Thread Gates & Guardrails
//  - Zero `<windows.h>`, zero `<d3d11.h>`, zero TAS/MIRA dependencies.
// ============================================================================
#include "mhw_state_types.h"
#include "mhw_tas_boot_api.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace mhw_state {

class ThreadGateController {
public:
    ThreadGateController() noexcept = default;
    ~ThreadGateController() noexcept { Deactivate(); }

    ThreadGateController(const ThreadGateController&)            = delete;
    ThreadGateController& operator=(const ThreadGateController&) = delete;

    void Activate() noexcept;
    void Deactivate() noexcept;

    bool InstallUiGateIat(std::uintptr_t exeBase) noexcept;
    void UninstallUiGateIat() noexcept;

    // Hook #28 (`WwiseQueue1::drain @ 0x142651620`) cooperative pause gate
    void OnWwiseQ1DrainPre() noexcept;

    void DisarmAll() noexcept {
        uiGateArmed_.store(false, std::memory_order_release);
        wwiseGateArmed_.store(false, std::memory_order_release);
    }

    std::atomic<bool>&          UiArmed() noexcept { return uiGateArmed_; }
    std::atomic<bool>&          UiParked() noexcept { return uiGateParked_; }
    std::atomic<std::uint32_t>& UiMainTid() noexcept { return uiMainTid_; }
    std::atomic<bool>&          WwiseArmed() noexcept { return wwiseGateArmed_; }
    std::atomic<bool>&          WwiseParked() noexcept { return wwiseGateParked_; }
    const std::atomic<bool>&    WwiseParked() const noexcept { return wwiseGateParked_; }

    static int __stdcall Hook_PeekMessageW(void*        lpMsg,
                                           void*        hWnd,
                                           unsigned int wMsgFilterMin,
                                           unsigned int wMsgFilterMax,
                                           unsigned int wRemoveMsg);

private:
    static ThreadGateController* s_activeInstance_;

    void*                      iatPeekSlot_ = nullptr;
    std::atomic<void*>         origPeekMsgW_{ nullptr };
    std::atomic<bool>          uiGateArmed_{ false };
    std::atomic<bool>          uiGateParked_{ false };
    std::atomic<std::uint32_t> uiMainTid_{ 0U };
    std::atomic<bool>          wwiseGateArmed_{ false };
    std::atomic<bool>          wwiseGateParked_{ false };
};

bool CheckQuiescentSEH(std::uintptr_t exeBase,
                       std::uintptr_t mhMain,
                       std::uint32_t* outTNum  = nullptr,
                       std::uint64_t* outCH    = nullptr,
                       std::uint64_t* outCT    = nullptr,
                       std::uint8_t*  outDx12  = nullptr,
                       std::uint8_t*  outRBusy = nullptr,
                       bool           requireSingleThread = true) noexcept; // BTD：false = 不要求 sMain+0xCC == 1

bool WaitFontManagerEventSEH(std::uintptr_t exeBase,
                             std::uint32_t  mgrPtrRva,
                             std::size_t    busyFlagOff,
                             std::size_t    doneEvtOff,
                             std::uint32_t  timeoutMs) noexcept;
bool IsFontManagerBusySEH(std::uintptr_t exeBase) noexcept;
bool IsRenderDestroyThreadIdleSEH(std::uintptr_t exeBase) noexcept;
bool WaitRenderDestroyThreadIdleSEH(std::uintptr_t exeBase, std::uint32_t timeoutMs) noexcept;
bool AreAsyncResourceLoadersIdleSEH(std::uintptr_t sResPtr) noexcept;
bool TryEnterMonitorCsSEH(std::uintptr_t sResPtr) noexcept;
void LeaveMonitorCsSEH(std::uintptr_t sResPtr) noexcept;

// Pillar 4 Cooperative Thread Gates (250ms bounded timeout)
struct ScopedRewindThreadGates {
    std::uintptr_t              exeBase             = 0U;
    std::atomic<bool>&          uiArmed;
    std::atomic<bool>&          uiParked;
    std::atomic<std::uint32_t>& uiMainTid;
    std::atomic<bool>&          wwArmed;
    std::atomic<bool>&          wwParked;
    std::uintptr_t              sResPtr             = 0U;
    bool                        hasSavedRes         = false;
    std::uint8_t                savedResVal         = 1U;
    bool                        hasSavedLoaderPause = false;
    std::uint8_t                savedLoaderPause1   = 0U;
    std::uint8_t                savedLoaderPause2   = 0U;
    bool                        resMonCsHeld        = false;
    bool                        allClean            = true;

    ScopedRewindThreadGates(std::uintptr_t              base,
                            std::uint32_t               mainTid,
                            std::atomic<bool>&          armed,
                            std::atomic<bool>&          parked,
                            std::atomic<std::uint32_t>& mTid,
                            std::atomic<bool>&          wwiseArmed,
                            std::atomic<bool>&          wwiseParked,
                            std::uint32_t               timeoutMs = kDefaultGateTimeoutMs) noexcept;

    ScopedRewindThreadGates(std::uintptr_t        base,
                            std::uint32_t         mainTid,
                            ThreadGateController& ctrl,
                            std::uint32_t         timeoutMs = kDefaultGateTimeoutMs) noexcept
        : ScopedRewindThreadGates(base, mainTid,
                                  ctrl.UiArmed(), ctrl.UiParked(), ctrl.UiMainTid(),
                                  ctrl.WwiseArmed(), ctrl.WwiseParked(),
                                  timeoutMs) {}

    ~ScopedRewindThreadGates() noexcept;

    ScopedRewindThreadGates(const ScopedRewindThreadGates&)            = delete;
    ScopedRewindThreadGates& operator=(const ScopedRewindThreadGates&) = delete;
};

struct ScopedBootRestoreBarrier {
    const MhwTasBootApi* api    = nullptr;
    bool                 active = false;

    ScopedBootRestoreBarrier() noexcept = default;
    ScopedBootRestoreBarrier(const ScopedBootRestoreBarrier&)            = delete;
    ScopedBootRestoreBarrier& operator=(const ScopedBootRestoreBarrier&) = delete;

    bool Acquire(const MhwTasBootApi* a, std::uint32_t timeoutMs) noexcept {
        if (!MhwTasBoot_HasRestoreBarrier(a)) return true;
        if (a->BeginRestoreBarrier(timeoutMs)) {
            api    = a;
            active = true;
            return true;
        }
        return false;
    }
    void Release() noexcept {
        if (active && api && api->EndRestoreBarrier) {
            api->EndRestoreBarrier();
        }
        active = false;
        api    = nullptr;
    }
    ~ScopedBootRestoreBarrier() noexcept { Release(); }
};

struct ScopedCaptureUiGate {
    std::atomic<bool>&          armed;
    std::atomic<bool>&          parked;
    std::atomic<std::uint32_t>& mTid;
    bool                        active = false;

    ScopedCaptureUiGate(std::atomic<bool>& a, std::atomic<bool>& p, std::atomic<std::uint32_t>& t) noexcept
        : armed(a), parked(p), mTid(t) {}
    explicit ScopedCaptureUiGate(ThreadGateController& ctrl) noexcept
        : armed(ctrl.UiArmed()), parked(ctrl.UiParked()), mTid(ctrl.UiMainTid()) {}

    ScopedCaptureUiGate(const ScopedCaptureUiGate&)            = delete;
    ScopedCaptureUiGate& operator=(const ScopedCaptureUiGate&) = delete;

    void Arm(std::uint32_t mainTidVal) noexcept {
        mTid.store(mainTidVal, std::memory_order_release);
        parked.store(false, std::memory_order_release);
        armed.store(true, std::memory_order_release);
        active = true;
    }
    void Release() noexcept {
        if (active) {
            armed.store(false, std::memory_order_release);
            active = false;
        }
    }
    ~ScopedCaptureUiGate() noexcept { Release(); }
};

struct ScopedCaptureWwiseGate {
    std::atomic<bool>& armed;
    std::atomic<bool>& parked;
    bool               active = false;

    ScopedCaptureWwiseGate(std::atomic<bool>& a, std::atomic<bool>& p) noexcept
        : armed(a), parked(p) {}
    explicit ScopedCaptureWwiseGate(ThreadGateController& ctrl) noexcept
        : armed(ctrl.WwiseArmed()), parked(ctrl.WwiseParked()) {}

    ScopedCaptureWwiseGate(const ScopedCaptureWwiseGate&)            = delete;
    ScopedCaptureWwiseGate& operator=(const ScopedCaptureWwiseGate&) = delete;

    void Arm() noexcept {
        parked.store(false, std::memory_order_release);
        armed.store(true, std::memory_order_release);
        active = true;
    }
    void Release() noexcept {
        if (active) {
            armed.store(false, std::memory_order_release);
            active = false;
        }
    }
    ~ScopedCaptureWwiseGate() noexcept { Release(); }
};

struct ScopedCaptureMonCs {
    std::uintptr_t sResPtr = 0U;
    bool           held    = false;

    ScopedCaptureMonCs() noexcept = default;
    ScopedCaptureMonCs(const ScopedCaptureMonCs&)            = delete;
    ScopedCaptureMonCs& operator=(const ScopedCaptureMonCs&) = delete;

    void Release() noexcept {
        if (held) {
            LeaveMonitorCsSEH(sResPtr);
            held = false;
        }
    }
    ~ScopedCaptureMonCs() noexcept { Release(); }
};

struct IncrementalCaptureGateResult {
    bool          acquired   = false;
    bool          shouldLog  = false;
    std::uint32_t skipCode   = 0U;
    std::uint32_t wwiseState = 3U;
    const char*   skipReason = "";
};

IncrementalCaptureGateResult TryAcquireIncrementalCaptureGatesSEH(
    std::uintptr_t            exeBase,
    std::uint32_t             mainTid,
    const MhwTasBootApi*      bootApi,
    ThreadGateController&     gateCtrl,
    ScopedCaptureUiGate&      uiGate,
    ScopedCaptureWwiseGate&   wwiseGate,
    ScopedCaptureMonCs&       monCsGuard,
    ScopedBootRestoreBarrier& allocBarrier,
    std::uint32_t&            ioCaptureDeferCount) noexcept;

// Mechanism 4A — Scope Guardrails
class ScopeGuardrailTracker {
public:
    void Reset() noexcept;
    std::uint32_t PollSEH(std::uintptr_t exeBase,
                          std::uintptr_t exeEnd,
                          std::uintptr_t mhMain,
                          std::uint32_t& outQuestId) noexcept;
    std::uint32_t LastQuestId() const noexcept { return lastQuestId_; }

private:
    bool           initialized_   = false;
    std::uint32_t  lastQuestId_   = 0U;
    std::uint32_t  lastStageId_   = 0U;
    std::uintptr_t lastPlayerPtr_ = 0U;
};

} // namespace mhw_state
