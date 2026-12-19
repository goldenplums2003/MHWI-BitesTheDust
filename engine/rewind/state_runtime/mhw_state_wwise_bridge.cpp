#include "safe_probe.h"
#include "mhw_state_wwise_bridge.h"
#include "mhw_state_addr.h"
#include "mhw_state_memory.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace mhw_state {
namespace {

using AkStopAllFn       = void(__fastcall*)(std::uint64_t);
using AkRenderAudioFn   = std::uint32_t(__fastcall*)(std::uint8_t);
using AkRegisterObjFn   = std::uint32_t(__fastcall*)(std::uint64_t, std::uint32_t);
using AkUnregisterObjFn = std::uint32_t(__fastcall*)(std::uint64_t);

} // namespace

void SnapshotActiveWwiseIdsSEH(std::uintptr_t exeBase, std::vector<std::uint64_t>& outIds) noexcept {
    outIds.clear();
    if (!exeBase) return;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        const std::uintptr_t regMgr = *reinterpret_cast<const volatile std::uintptr_t*>(exeBase + kRvaAkRegistryMgrPtr);
        if (IsValidUserPtr(regMgr)) {
            const std::uintptr_t buckets = *reinterpret_cast<const volatile std::uintptr_t*>(regMgr + 0x30U);
            const std::uint32_t  numBkt  = *reinterpret_cast<const volatile std::uint32_t*>(regMgr + 0x38U);
            if (IsValidUserPtr(buckets) && numBkt > 0U && numBkt <= 4096U) {
                std::uint32_t steps = 0U;
                for (std::uint32_t b = 0U; b < numBkt && steps < 8192U; ++b) {
                    std::uintptr_t node = *reinterpret_cast<const volatile std::uintptr_t*>(
                        buckets + static_cast<std::size_t>(b) * 8U);
                    while (IsValidUserPtr(node) && steps < 8192U) {
                        ++steps;
                        const std::uintptr_t obj = *reinterpret_cast<const volatile std::uintptr_t*>(node + 0x10U);
                        if (IsValidUserPtr(obj)) {
                            const std::uint32_t rc = (*reinterpret_cast<const volatile std::uint32_t*>(obj + 0xA0U)) & 0x3FFFFFFFU;
                            if (rc > 1U && outIds.size() < 4096U) {
                                const std::uint64_t goId = *reinterpret_cast<const volatile std::uint64_t*>(node + 0x08U);
                                outIds.push_back(goId);
                            }
                        }
                        const std::uintptr_t next = *reinterpret_cast<const volatile std::uintptr_t*>(node);
                        if (next == node) break;
                        node = next;
                    }
                }
            }
        }
    })) {
    }
    LeaveLocalSehProbe();
}

bool ContainsU64Vec(const std::vector<std::uint64_t>& vec, std::uint64_t val) noexcept {
    for (std::uint64_t v : vec) {
        if (v == val) return true;
    }
    return false;
}

std::uint32_t ClearOneWwiseQueueSEH(std::uintptr_t qAddr, std::size_t wrOff, std::size_t rdOff, std::size_t csOff) noexcept {
    if (!IsValidUserPtr(qAddr)) return 0U;
    std::uint32_t cleared = 0U;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        auto* cs = reinterpret_cast<CRITICAL_SECTION*>(qAddr + csOff);
        bool locked = false;
        for (int i = 0; i < 20; ++i) {
            if (::TryEnterCriticalSection(cs) != FALSE) { locked = true; break; }
            ::Sleep(1);
        }
        const std::uint32_t wr = *reinterpret_cast<const volatile std::uint32_t*>(qAddr + wrOff);
        const std::uint32_t rd = *reinterpret_cast<const volatile std::uint32_t*>(qAddr + rdOff);
        if (wr != rd) {
            *reinterpret_cast<volatile std::uint32_t*>(qAddr + wrOff) = rd;
            cleared = 1U;
        }
        if (locked) ::LeaveCriticalSection(cs);
    })) {
    }
    LeaveLocalSehProbe();
    return cleared;
}

void ClearAllWwiseQueuesSEH(std::uintptr_t exeBase) noexcept {
    (void)ClearOneWwiseQueueSEH(exeBase + kRvaWwiseQueue1, 0x28U, 0x2CU, 0x30U);
    (void)ClearOneWwiseQueueSEH(exeBase + kRvaWwiseQueue2, 0x28U, 0x2CU, 0x30U);
    (void)ClearOneWwiseQueueSEH(exeBase + kRvaWwiseQueue3, 0x48U, 0x4CU, 0x50U);
    (void)ClearOneWwiseQueueSEH(exeBase + kRvaWwiseQueue4, 0x38U, 0x3CU, 0x40U);
}

void WaitWwiseWorkerIdleSEH(std::uintptr_t exeBase, std::uint32_t maxMs, const std::atomic<bool>* wwiseGateParked) noexcept {
    const std::uint64_t deadline = ::GetTickCount64() + maxMs;
    while (::GetTickCount64() < deadline) {
        if (wwiseGateParked && wwiseGateParked->load(std::memory_order_acquire)) return;
        std::uint32_t st = 3U;
        if (TryReadU32SEH(exeBase + kRvaWwiseWorkerState, st) && st == 3U) return;
        ::Sleep(1);
    }
}

bool CallWwiseStopAndDrainSEH(std::uintptr_t exeBase) noexcept {
    if (!exeBase) return false;
    bool drained = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        const auto fnStop   = reinterpret_cast<AkStopAllFn>(exeBase + kRvaAkStopAll);
        const auto fnRender = reinterpret_cast<AkRenderAudioFn>(exeBase + kRvaAkRenderAudio);
        fnStop(0xFFFFFFFFFFFFFFFFULL);
        (void)fnRender(1U);

        const std::uint64_t deadline = ::GetTickCount64() + 100ULL;
        while (::GetTickCount64() < deadline) {
            std::uintptr_t audioMgr = 0U;
            if (TryReadPtrSEH(exeBase + kRvaAkAudioMgrPtr, audioMgr) && IsValidUserPtr(audioMgr)) {
                std::uint32_t pending = 0U;
                if (TryReadU32SEH(audioMgr + 0x8CU, pending) && pending == 0U) {
                    drained = true;
                    break;
                }
            }
            (void)fnRender(1U);
            ::Sleep(1);
        }
    })) {
        drained = false;
    }
    LeaveLocalSehProbe();
    return drained;
}

void CallWwiseRenderAudioSEH(std::uintptr_t exeBase) noexcept {
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        reinterpret_cast<AkRenderAudioFn>(exeBase + kRvaAkRenderAudio)(1U);
    })) {
    }
    LeaveLocalSehProbe();
}

void CallWwiseUnregisterSEH(std::uintptr_t exeBase, std::uint64_t id) noexcept {
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        (void)reinterpret_cast<AkUnregisterObjFn>(exeBase + kRvaAkUnregisterGameObj)(id);
    })) {
    }
    LeaveLocalSehProbe();
}

void CallWwiseRegisterSEH(std::uintptr_t exeBase, std::uint64_t id) noexcept {
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        (void)reinterpret_cast<AkRegisterObjFn>(exeBase + kRvaAkRegisterGameObj)(id, 0U);
    })) {
    }
    LeaveLocalSehProbe();
}

bool ReadWwiseWorkerStateSEH(std::uintptr_t exeBase, std::uint32_t& outState) noexcept {
    outState = 3U;
    if (!exeBase) return false;
    return TryReadU32SEH(exeBase + kRvaWwiseWorkerState, outState);
}

bool PreRestoreWwiseDrainAndDiffSEH(std::uintptr_t                    exeBase,
                                    const std::vector<std::uint64_t>& targetIdsT0,
                                    const std::atomic<bool>*          wwiseGateParked,
                                    std::vector<std::uint64_t>&       outIdsT1) noexcept {
    SnapshotActiveWwiseIdsSEH(exeBase, outIdsT1);
    const bool wwiseOk = CallWwiseStopAndDrainSEH(exeBase);
    WaitWwiseWorkerIdleSEH(exeBase, 50U, wwiseGateParked);
    ClearAllWwiseQueuesSEH(exeBase);
    for (std::uint64_t id : outIdsT1) {
        if (!ContainsU64Vec(targetIdsT0, id)) {
            CallWwiseUnregisterSEH(exeBase, id);
        }
    }
    CallWwiseRenderAudioSEH(exeBase);
    WaitWwiseWorkerIdleSEH(exeBase, 50U, wwiseGateParked);
    ClearAllWwiseQueuesSEH(exeBase);
    return wwiseOk;
}

void PostRestoreWwiseResyncSEH(std::uintptr_t                    exeBase,
                               const std::vector<std::uint64_t>& restoredIdsT0,
                               const std::vector<std::uint64_t>& idsT1,
                               const std::atomic<bool>*          wwiseGateParked) noexcept {
    for (std::uint64_t id : restoredIdsT0) {
        if (!ContainsU64Vec(idsT1, id)) {
            CallWwiseRegisterSEH(exeBase, id);
        }
    }
    CallWwiseRenderAudioSEH(exeBase);
    WaitWwiseWorkerIdleSEH(exeBase, 50U, wwiseGateParked);
    ClearAllWwiseQueuesSEH(exeBase);
}

} // namespace mhw_state
