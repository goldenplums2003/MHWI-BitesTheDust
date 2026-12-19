#include "safe_probe.h"
#include "mhw_state_thread_gates.h"
#include "mhw_state_addr.h"
#include "mhw_state_memory.h"
#include "mhw_state_wwise_bridge.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace mhw_state {

static_assert(sizeof(CRITICAL_SECTION) == kWin64CritSecSize,
              "Win64 CRITICAL_SECTION size must equal kWin64CritSecSize (40 bytes)");

namespace {

using PeekMessageWFn = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);

} // namespace

ThreadGateController* ThreadGateController::s_activeInstance_ = nullptr;

void ThreadGateController::Activate() noexcept {
    s_activeInstance_ = this;
}

void ThreadGateController::Deactivate() noexcept {
    DisarmAll();
    UninstallUiGateIat();
    if (s_activeInstance_ == this) {
        s_activeInstance_ = nullptr;
    }
}

int __stdcall ThreadGateController::Hook_PeekMessageW(void*        lpMsg,
                                                      void*        hWnd,
                                                      unsigned int wMsgFilterMin,
                                                      unsigned int wMsgFilterMax,
                                                      unsigned int wRemoveMsg) {
    auto* self = s_activeInstance_;
    if (self && self->uiGateArmed_.load(std::memory_order_acquire)) {
        const std::uint32_t mTid = self->uiMainTid_.load(std::memory_order_relaxed);
        if (mTid != 0U && static_cast<std::uint32_t>(::GetCurrentThreadId()) != mTid) {
            self->uiGateParked_.store(true, std::memory_order_release);
            const std::uint64_t safetyDeadline = ::GetTickCount64() + 1000ULL;
            while (self->uiGateArmed_.load(std::memory_order_acquire) &&
                   ::GetTickCount64() < safetyDeadline) {
                ::Sleep(1);
            }
            self->uiGateParked_.store(false, std::memory_order_release);
        }
    }
    void* rawOrig = self ? self->origPeekMsgW_.load(std::memory_order_acquire) : nullptr;
    PeekMessageWFn orig = reinterpret_cast<PeekMessageWFn>(rawOrig);
    if (!orig) {
        if (HMODULE hUser32 = ::GetModuleHandleW(L"user32.dll")) {
            orig = reinterpret_cast<PeekMessageWFn>(::GetProcAddress(hUser32, "PeekMessageW"));
        }
    }
    return orig ? orig(static_cast<LPMSG>(lpMsg), static_cast<HWND>(hWnd),
                       wMsgFilterMin, wMsgFilterMax, wRemoveMsg)
                : 0;
}

void ThreadGateController::OnWwiseQ1DrainPre() noexcept {
    if (!wwiseGateArmed_.load(std::memory_order_acquire)) return;
    wwiseGateParked_.store(true, std::memory_order_release);
    const std::uint64_t safetyDeadline = ::GetTickCount64() + 1000ULL;
    while (wwiseGateArmed_.load(std::memory_order_acquire) &&
           ::GetTickCount64() < safetyDeadline) {
        ::Sleep(1);
    }
    wwiseGateParked_.store(false, std::memory_order_release);
}

bool ThreadGateController::InstallUiGateIat(std::uintptr_t exeBase) noexcept {
    if (iatPeekSlot_ || !exeBase) return (iatPeekSlot_ != nullptr);
    void** slot = reinterpret_cast<void**>(exeBase + kRvaIatPeekMessageW);
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(slot, &mbi, sizeof(mbi)) == 0U || mbi.State != MEM_COMMIT) return false;
    DWORD oldProt = 0;
    if (!::VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
    void* const hookAddr = reinterpret_cast<void*>(&ThreadGateController::Hook_PeekMessageW);
    void* const preSlotVal = *slot;
    if (preSlotVal && preSlotVal != hookAddr) {
        origPeekMsgW_.store(preSlotVal, std::memory_order_release);
    }
    void* prev = ::InterlockedExchangePointer(slot, hookAddr);
    if (prev && prev != hookAddr) {
        origPeekMsgW_.store(prev, std::memory_order_release);
    }
    DWORD tmpProt = 0;
    ::VirtualProtect(slot, sizeof(void*), oldProt, &tmpProt);
    iatPeekSlot_ = slot;
    return true;
}

void ThreadGateController::UninstallUiGateIat() noexcept {
    void* const orig = origPeekMsgW_.load(std::memory_order_acquire);
    if (!iatPeekSlot_ || !orig) return;
    void** slot = static_cast<void**>(iatPeekSlot_);
    DWORD oldProt = 0;
    if (::VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
        (void)::InterlockedCompareExchangePointer(
            slot, orig, reinterpret_cast<void*>(&ThreadGateController::Hook_PeekMessageW));
        DWORD tmpProt = 0;
        ::VirtualProtect(slot, sizeof(void*), oldProt, &tmpProt);
    }
    iatPeekSlot_ = nullptr;
    origPeekMsgW_.store(nullptr, std::memory_order_release);
}

bool CheckQuiescentSEH(std::uintptr_t exeBase,
                       std::uintptr_t mhMain,
                       std::uint32_t* outTNum,
                       std::uint64_t* outCH,
                       std::uint64_t* outCT,
                       std::uint8_t*  outDx12,
                       std::uint8_t*  outRBusy,
                       bool           requireSingleThread) noexcept {
    if (!exeBase || !IsValidUserPtr(mhMain)) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        const std::uint32_t tNum = *reinterpret_cast<const volatile std::uint32_t*>(mhMain + kOffMainThreadNum);
        const std::uint64_t cH   = *reinterpret_cast<const volatile std::uint64_t*>(mhMain + kOffMainCleanupHead);
        const std::uint64_t cT   = *reinterpret_cast<const volatile std::uint64_t*>(mhMain + kOffMainCleanupTail);
        const std::uint8_t  dx12 = *reinterpret_cast<const volatile std::uint8_t*>(exeBase + kRvaIsD3D12Flag);
        const std::uintptr_t sR  = *reinterpret_cast<const volatile std::uintptr_t*>(exeBase + kRvaSMhRenderPtr);
        std::uint8_t rBusy = 1U;
        if (IsValidUserPtr(sR)) {
            rBusy = *reinterpret_cast<const volatile std::uint8_t*>(sR + kOffRenderBusy);
        }
        if (outTNum)  *outTNum  = tNum;
        if (outCH)    *outCH    = cH;
        if (outCT)    *outCT    = cT;
        if (outDx12)  *outDx12  = dx12;
        if (outRBusy) *outRBusy = rBusy;
        ok = ((tNum == 1U || !requireSingleThread) && cH == cT && dx12 == 0U && rBusy == 0U);
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool WaitFontManagerEventSEH(std::uintptr_t exeBase,
                             std::uint32_t  mgrPtrRva,
                             std::size_t    busyFlagOff,
                             std::size_t    doneEvtOff,
                             std::uint32_t  timeoutMs) noexcept {
    if (!exeBase) return true;
    std::uintptr_t mgr = 0U;
    if (!TryReadPtrSEH(exeBase + mgrPtrRva, mgr) || !IsValidUserPtr(mgr)) return true;
    std::uint8_t busy = 0U;
    if (!TryReadU8SEH(mgr + busyFlagOff, busy) || busy == 0U) return true;
    std::uintptr_t hEvtRaw = 0U;
    if (!TryReadPtrSEH(mgr + doneEvtOff, hEvtRaw) || hEvtRaw == 0U) return true;
    bool done = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        HANDLE hEvt = reinterpret_cast<HANDLE>(hEvtRaw);
        const DWORD wr = ::WaitForSingleObject(hEvt, static_cast<DWORD>(timeoutMs));
        if (wr == WAIT_OBJECT_0) {
            // Both OutlineFontManager and DistanceFieldManager create AUTO-RESET hDoneEvents.
            // Immediately re-signal so Main-Thread ::update still receives WAIT_OBJECT_0,
            // sets glyph+0x14 |= 1, uploads GPU atlases, and clears mBusy = 0.
            ::SetEvent(hEvt);
            done = true;
        }
    })) {
        done = false;
    }
    LeaveLocalSehProbe();
    return done;
}

bool IsFontManagerBusySEH(std::uintptr_t exeBase) noexcept {
    if (!exeBase) return false;
    if (!WaitFontManagerEventSEH(exeBase, kRvaOutlineFontMgrPtr,   0x61U, 0x58U, 0U)) return true;
    if (!WaitFontManagerEventSEH(exeBase, kRvaDistanceFieldMgrPtr, 0x51U, 0x48U, 0U)) return true;
    return false;
}

bool IsRenderDestroyThreadIdleSEH(std::uintptr_t exeBase) noexcept {
    std::uintptr_t sRender = 0U;
    if (!TryReadPtrSEH(exeBase + kRvaSMhRenderPtr, sRender) || !IsValidUserPtr(sRender)) return true;
    std::uint8_t idle = 1U;
    return TryReadU8SEH(sRender + 0x7B6F1U, idle) && idle != 0U;
}

bool WaitRenderDestroyThreadIdleSEH(std::uintptr_t exeBase, std::uint32_t timeoutMs) noexcept {
    std::uintptr_t sRender = 0U;
    if (!TryReadPtrSEH(exeBase + kRvaSMhRenderPtr, sRender) || !IsValidUserPtr(sRender)) return true;
    const std::uint64_t deadline = ::GetTickCount64() + timeoutMs;
    while (::GetTickCount64() < deadline) {
        std::uint8_t idle = 1U;
        if (TryReadU8SEH(sRender + 0x7B6F1U, idle) && idle != 0U) return true;
        ::Sleep(1);
    }
    std::uint8_t idleFinal = 1U;
    return TryReadU8SEH(sRender + 0x7B6F1U, idleFinal) && idleFinal != 0U;
}

bool AreAsyncResourceLoadersIdleSEH(std::uintptr_t sResPtr) noexcept {
    if (!IsValidUserPtr(sResPtr)) return true;
    std::uint32_t q1Cnt = 0U, q2Cnt = 0U;
    std::uint8_t  q1Busy = 0U, q2Busy = 0U;
    (void)TryReadU32SEH(sResPtr + kOffResLoaderQ1Count, q1Cnt);
    (void)TryReadU8SEH (sResPtr + kOffResLoaderQ1Busy,  q1Busy);
    (void)TryReadU32SEH(sResPtr + kOffResLoaderQ2Count, q2Cnt);
    (void)TryReadU8SEH (sResPtr + kOffResLoaderQ2Busy,  q2Busy);
    return (q1Cnt == 0U && q1Busy == 0U && q2Cnt == 0U && q2Busy == 0U);
}

bool TryEnterMonitorCsSEH(std::uintptr_t sResPtr) noexcept {
    if (!IsValidUserPtr(sResPtr)) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        ok = (::TryEnterCriticalSection(reinterpret_cast<CRITICAL_SECTION*>(sResPtr + kOffResMonitorCs)) != FALSE);
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

void LeaveMonitorCsSEH(std::uintptr_t sResPtr) noexcept {
    if (!IsValidUserPtr(sResPtr)) return;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        ::LeaveCriticalSection(reinterpret_cast<CRITICAL_SECTION*>(sResPtr + kOffResMonitorCs));
    })) {
    }
    LeaveLocalSehProbe();
}

ScopedRewindThreadGates::ScopedRewindThreadGates(std::uintptr_t              base,
                                                 std::uint32_t               mainTid,
                                                 std::atomic<bool>&          armed,
                                                 std::atomic<bool>&          parked,
                                                 std::atomic<std::uint32_t>& mTid,
                                                 std::atomic<bool>&          wwiseArmed,
                                                 std::atomic<bool>&          wwiseParked,
                                                 std::uint32_t               timeoutMs) noexcept
    : exeBase(base), uiArmed(armed), uiParked(parked), uiMainTid(mTid),
      wwArmed(wwiseArmed), wwParked(wwiseParked) {
    uiMainTid.store(mainTid, std::memory_order_release);
    uiParked.store(false, std::memory_order_release);
    uiArmed.store(true, std::memory_order_release);
    wwParked.store(false, std::memory_order_release);
    wwArmed.store(true, std::memory_order_release);

    if (TryReadPtrSEH(exeBase + kRvaSMhResourcePtr, sResPtr) && IsValidUserPtr(sResPtr)) {
        if (TryReadU8SEH(sResPtr + kOffResStreamPauseFlag, savedResVal)) {
            hasSavedRes = true;
            (void)TryWriteU8SEH(sResPtr + kOffResStreamPauseFlag, 0U);
        }
    }

    const bool fontOk = WaitFontManagerEventSEH(exeBase, kRvaOutlineFontMgrPtr,   0x61U, 0x58U, 50U);
    const bool sdfOk  = WaitFontManagerEventSEH(exeBase, kRvaDistanceFieldMgrPtr, 0x51U, 0x48U, 50U);

    auto tryLockResMonitorCs = [&]() noexcept -> bool {
        if (!hasSavedRes || !IsValidUserPtr(sResPtr)) return true;
        if (resMonCsHeld) return true;
        bool gotOrSkip = false;
        EnterLocalSehProbe();
        if (!probe::Try([&]() {
            auto* cs = reinterpret_cast<CRITICAL_SECTION*>(sResPtr + kOffResMonitorCs);
            if (::TryEnterCriticalSection(cs) != FALSE) {
                resMonCsHeld = true;
                gotOrSkip    = true;
            }
        })) {
            gotOrSkip = true;
        }
        LeaveLocalSehProbe();
        return gotOrSkip;
    };

    const std::uint64_t deadline = ::GetTickCount64() + timeoutMs;
    bool resOk = false, wwOk = false, monOk = false;
    std::uint32_t spinCount = 0U;
    while (::GetTickCount64() < deadline) {
        resOk = true;
        if (hasSavedRes && IsValidUserPtr(sResPtr)) {
            std::uint64_t sAct = 0ULL;
            (void)TryReadU64SEH(sResPtr + kOffResStreamActiveCnt, sAct);
            // Drain BOTH Queue 1 (`0x1422255F0`) and Queue 2 (`0x142220F40`) BEFORE latching
            // `[+0x219381] = 1` / `[+0x219382] = 1`!
            bool loadersIdle = AreAsyncResourceLoadersIdleSEH(sResPtr);
            if (loadersIdle && !hasSavedLoaderPause) {
                if (TryReadU8SEH(sResPtr + kOffResLoaderQ1Pause, savedLoaderPause1) &&
                    TryReadU8SEH(sResPtr + kOffResLoaderQ2Pause, savedLoaderPause2)) {
                    hasSavedLoaderPause = true;
                    (void)TryWriteU8SEH(sResPtr + kOffResLoaderQ1Pause, 1U);
                    (void)TryWriteU8SEH(sResPtr + kOffResLoaderQ2Pause, 1U);
                    loadersIdle = AreAsyncResourceLoadersIdleSEH(sResPtr);
                }
            }
            // Require all live StreamLoop worker threads [0..5] to acknowledge park at
            // `[sResPtr + 0x2193F1 + i] == 1` (`0x142226585`).
            bool allStreamParked = true;
            for (std::size_t si = 0U; si < 6U; ++si) {
                std::uintptr_t thrPtr = 0U;
                if (TryReadPtrSEH(sResPtr + kOffResStreamThreads + si * 8U, thrPtr) &&
                    IsValidUserPtr(thrPtr)) {
                    std::uint8_t slotParked = 0U;
                    if (!TryReadU8SEH(sResPtr + kOffResStreamParkedArr + si, slotParked) || slotParked == 0U) {
                        allStreamParked = false;
                        break;
                    }
                }
            }
            resOk = (sAct == 0ULL && loadersIdle && allStreamParked);
        }
        monOk = resOk ? tryLockResMonitorCs() : false;

        std::uint32_t wwState = 3U;
        (void)TryReadU32SEH(exeBase + kRvaWwiseWorkerState, wwState);
        wwOk = (wwState == 3U) || wwParked.load(std::memory_order_acquire);

        if (resOk && monOk && wwOk) break;
        if (spinCount < 16U) {
            ++spinCount;
            ::Sleep(0);
        } else {
            ::Sleep(1);
        }
    }
    allClean = (fontOk && sdfOk && resOk && monOk && wwOk);
}

ScopedRewindThreadGates::~ScopedRewindThreadGates() noexcept {
    if (resMonCsHeld && IsValidUserPtr(sResPtr)) {
        EnterLocalSehProbe();
        if (!probe::Try([&]() {
            ::LeaveCriticalSection(reinterpret_cast<CRITICAL_SECTION*>(sResPtr + kOffResMonitorCs));
        })) {
        }
        LeaveLocalSehProbe();
        resMonCsHeld = false;
    }
    if (hasSavedLoaderPause && IsValidUserPtr(sResPtr)) {
        (void)TryWriteU8SEH(sResPtr + kOffResLoaderQ1Pause, savedLoaderPause1);
        (void)TryWriteU8SEH(sResPtr + kOffResLoaderQ2Pause, savedLoaderPause2);
        hasSavedLoaderPause = false;
    }
    if (hasSavedRes && IsValidUserPtr(sResPtr)) {
        (void)TryWriteU8SEH(sResPtr + kOffResStreamPauseFlag, savedResVal);
    }
    wwArmed.store(false, std::memory_order_release);
    uiArmed.store(false, std::memory_order_release);
}

IncrementalCaptureGateResult TryAcquireIncrementalCaptureGatesSEH(
    std::uintptr_t            exeBase,
    std::uint32_t             mainTid,
    const MhwTasBootApi*      bootApi,
    ThreadGateController&     gateCtrl,
    ScopedCaptureUiGate&      uiGate,
    ScopedCaptureWwiseGate&   wwiseGate,
    ScopedCaptureMonCs&       monCsGuard,
    ScopedBootRestoreBarrier& allocBarrier,
    std::uint32_t&            ioCaptureDeferCount) noexcept {
    IncrementalCaptureGateResult res{};
    constexpr std::uint32_t kMaxIncrementalCaptureDefer = 8U;

    auto releaseAll = [&]() noexcept {
        allocBarrier.Release();
        monCsGuard.Release();
        wwiseGate.Release();
        uiGate.Release();
    };

    // S7: Non-blocking idle checks for RenderDestroyThread & Font/SDF workers before arming gates
    if (!IsRenderDestroyThreadIdleSEH(exeBase)) {
        if (ioCaptureDeferCount < kMaxIncrementalCaptureDefer) {
            ++ioCaptureDeferCount;
            return res;
        }
        if (!WaitRenderDestroyThreadIdleSEH(exeBase, 5U)) {
            ioCaptureDeferCount = 0U;
            res.shouldLog  = true;
            res.skipCode   = 0x363U;
            res.skipReason = "incremental capture deferred: RenderDestroyThread busy";
            return res;
        }
    }
    if (IsFontManagerBusySEH(exeBase)) {
        if (ioCaptureDeferCount < kMaxIncrementalCaptureDefer) {
            ++ioCaptureDeferCount;
            return res;
        }
        const bool fontIdle = WaitFontManagerEventSEH(exeBase, kRvaOutlineFontMgrPtr,   0x61U, 0x58U, 5U);
        const bool sdfIdle  = WaitFontManagerEventSEH(exeBase, kRvaDistanceFieldMgrPtr, 0x51U, 0x48U, 5U);
        if (!fontIdle || !sdfIdle) {
            ioCaptureDeferCount = 0U;
            res.shouldLog  = true;
            res.skipCode   = 0x364U;
            res.skipReason = "incremental capture deferred: Font/SDF workers busy";
            return res;
        }
    }

    // S7: Arm UI gate and Wwise gate during the shortened incremental capture window
    uiGate.Arm(mainTid);
    wwiseGate.Arm();
    std::uint32_t wwState = 3U;
    (void)ReadWwiseWorkerStateSEH(exeBase, wwState);
    if (wwState != 3U) {
        if (ioCaptureDeferCount < kMaxIncrementalCaptureDefer) {
            ++ioCaptureDeferCount;
            releaseAll();
            return res;
        }
        WaitWwiseWorkerIdleSEH(exeBase, 10U, &gateCtrl.WwiseParked());
        (void)ReadWwiseWorkerStateSEH(exeBase, wwState);
        if (wwState != 3U && !gateCtrl.WwiseParked().load(std::memory_order_acquire)) {
            ioCaptureDeferCount = 0U;
            releaseAll();
            res.shouldLog  = true;
            res.skipCode   = 0x360U;
            res.wwiseState = wwState;
            res.skipReason = "incremental capture deferred: Wwise busy";
            return res;
        }
    }

    std::uintptr_t capResPtr = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhResourcePtr, capResPtr) && IsValidUserPtr(capResPtr)) {
        if (!AreAsyncResourceLoadersIdleSEH(capResPtr)) {
            ++ioCaptureDeferCount;
            releaseAll();
            if (ioCaptureDeferCount > kMaxIncrementalCaptureDefer) {
                res.shouldLog  = true;
                res.skipCode   = 0x365U;
                res.skipReason = "incremental capture deferred: Loader Q1/Q2 busy";
            }
            return res;
        }
        if (TryEnterMonitorCsSEH(capResPtr)) {
            monCsGuard.sResPtr = capResPtr;
            monCsGuard.held    = true;
        } else {
            ++ioCaptureDeferCount;
            releaseAll();
            if (ioCaptureDeferCount > kMaxIncrementalCaptureDefer) {
                res.shouldLog  = true;
                res.skipCode   = 0x361U;
                res.skipReason = "incremental capture deferred: sResMonitorCs busy";
            }
            return res;
        }
        // Re-verify Loader Q1/Q2 idle after acquiring monitor CS (closes TOCTOU window)
        if (!AreAsyncResourceLoadersIdleSEH(capResPtr)) {
            ++ioCaptureDeferCount;
            releaseAll();
            if (ioCaptureDeferCount > kMaxIncrementalCaptureDefer) {
                res.shouldLog  = true;
                res.skipCode   = 0x365U;
                res.skipReason = "incremental capture deferred: Loader Q1/Q2 active";
            }
            return res;
        }
    }

    if (!allocBarrier.Acquire(bootApi, 5U)) {
        ++ioCaptureDeferCount;
        releaseAll();
        if (ioCaptureDeferCount > kMaxIncrementalCaptureDefer) {
            res.shouldLog  = true;
            res.skipCode   = 0x362U;
            res.skipReason = "incremental capture deferred: alloc barrier busy (5ms)";
        }
        return res;
    }

    ioCaptureDeferCount = 0U;
    res.acquired = true;
    return res;
}

void ScopeGuardrailTracker::Reset() noexcept {
    initialized_   = false;
    lastQuestId_   = 0U;
    lastStageId_   = 0U;
    lastPlayerPtr_ = 0U;
}

std::uint32_t ScopeGuardrailTracker::PollSEH(std::uintptr_t exeBase,
                                             std::uintptr_t exeEnd,
                                             std::uintptr_t mhMain,
                                             std::uint32_t& outQuestId) noexcept {
    outQuestId = 0U;
    std::uint32_t flags = kGuardrailNone;
    if (!exeBase || exeEnd <= exeBase + 0x051C5000U) return flags;

    // 1. Loading Screen (`uGUINowLoading+0x1D04`: 1=fade-in, 2=solid load -> auto-clear; 3=fade-out -> pause capture only)
    std::uintptr_t sGui = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhGuiPtr, sGui) && IsValidUserPtr(sGui)) {
        std::uint32_t guiCnt = 0U;
        std::uintptr_t guiArr = 0U;
        if (TryReadU32SEH(sGui + 0x268U, guiCnt) && guiCnt > 4U &&
            TryReadPtrSEH(sGui + 0x278U, guiArr) && IsValidUserPtr(guiArr)) {
            std::uintptr_t nowLoading = 0U;
            if (TryReadPtrSEH(guiArr + 0x20U, nowLoading) && IsValidUserPtr(nowLoading)) {
                std::uint32_t dispState = 0U;
                if (TryReadU32SEH(nowLoading + 0x1D04U, dispState)) {
                    if (dispState == 1U || dispState == 2U) {
                        flags |= kGuardrailLoading;
                    } else if (dispState != 0U) {
                        // dispState == 3 (fade-out): player already has control under Early-Ctrl F0 anchor;
                        // wait for fade-out to finish before capturing without auto-clearing.
                        flags |= kGuardrailAsyncLoading;
                    }
                }
            }
        }
    }

    // 2. Cutscene / Mini-Demo (`sMhMain + 0xAF940 -> sEventDemo*`)
    std::uintptr_t ev = 0U;
    if (IsValidUserPtr(mhMain) && TryReadPtrSEH(mhMain + kOffMhMainEventDemo, ev) && IsValidUserPtr(ev)) {
        std::uintptr_t evPtrA = 0U;
        std::uint32_t  evStA  = 0U;
        std::uint32_t  evStB  = 0U;
        std::uintptr_t evPtrB = 0U;
        const bool pathA = (TryReadPtrSEH(ev + 0x38U, evPtrA) && evPtrA != 0U &&
                            TryReadU32SEH(ev + 0x58U, evStA) && evStA == 5U);
        const bool pathB = (TryReadU32SEH(ev + 0x49CU, evStB) && evStB == 2U &&
                            TryReadPtrSEH(ev + 0x4B0U, evPtrB) && evPtrB != 0U);
        if (pathA || pathB) {
            flags |= kGuardrailCutscene;
        }
    }

    // 3. Quest / Area / Stage Transition (`sQuest` & `sMhArea`)
    std::uint32_t curQid   = 0U;
    std::uint32_t curStage = 0U;
    std::uintptr_t sQuest = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSQuestPtr, sQuest) && IsValidUserPtr(sQuest)) {
        std::uint32_t qState = 0U, qStatus = 0U, qEnd = 0U;
        (void)TryReadU32SEH(sQuest + 0x38U, qState);
        (void)TryReadU32SEH(sQuest + 0x4CU, curQid);
        (void)TryReadU32SEH(sQuest + 0x54U, qStatus);
        (void)TryReadU32SEH(sQuest + 0x58U, qEnd);
        outQuestId = curQid;
        if (qState != 2U || qStatus != 2U || qEnd != 0U) {
            flags |= kGuardrailQuestChange;
        } else if (initialized_ && curQid != lastQuestId_) {
            flags |= kGuardrailQuestChange;
        }
    }

    std::uintptr_t sArea = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhAreaPtr, sArea) && IsValidUserPtr(sArea)) {
        std::uint8_t isVillage = 0U;
        (void)TryReadU8SEH(sArea + 0xD2EAU, isVillage);
        (void)TryReadU32SEH(sArea + 0xD328U, curStage);
        if (isVillage != 0U || (initialized_ && curStage != lastStageId_)) {
            flags |= kGuardrailAreaChange;
        }
    }

    // 4. Player Pointer Change (`uPlayer*` reallocated -> auto-clear) &
    //    Player Death / Cart (`uPlayer+0x7630 -> +0x64 <= 0.0f` -> level-triggered pause capture only)
    std::uintptr_t curPl  = 0U;
    bool           isDead = false;
    std::uintptr_t sPl    = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSPlayerPtr, sPl) && IsValidUserPtr(sPl)) {
        (void)TryReadPtrSEH(sPl + 0x80U, curPl);
        if (IsValidUserPtr(curPl)) {
            std::uintptr_t hpMgr = 0U;
            float hp = 1.0f;
            if (TryReadPtrSEH(curPl + 0x7630U, hpMgr) && IsValidUserPtr(hpMgr) &&
                TryReadF32SEH(hpMgr + 0x64U, hp)) {
                isDead = (hp <= 0.0f);
            }
        }
    }
    if (initialized_ && curPl != lastPlayerPtr_ && lastPlayerPtr_ != 0U) {
        flags |= kGuardrailPlayerPtrChange;
    }
    if (isDead) {
        flags |= kGuardrailPlayerDead;
    }

    // 5. Async Resource Load Queues (Pillar 1 #425/#426: check BOTH Queue 1 & Queue 2
    //    counts AND busy flags, 0 ms non-blocking!).
    std::uintptr_t sRes = 0U;
    if (TryReadPtrSEH(exeBase + kRvaSMhResourcePtr, sRes) && IsValidUserPtr(sRes)) {
        if (!AreAsyncResourceLoadersIdleSEH(sRes)) {
            flags |= kGuardrailAsyncLoading;
        }
    }

    if ((flags & kGuardrailAutoClearMask) == 0U && curQid != 0U && IsValidUserPtr(curPl)) {
        initialized_   = true;
        lastQuestId_   = curQid;
        lastStageId_   = curStage;
        lastPlayerPtr_ = curPl;
    }

    return flags;
}

} // namespace mhw_state
