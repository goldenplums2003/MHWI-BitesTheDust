#pragma once
// ============================================================================
//  MHW:I 15.23 Standalone TAS — Rewind Engine Shared Types & Constants
//  - Zero `<windows.h>` dependency so unit tests & engine headers stay clean.
//
//  BTD 移植（独立版）：去掉了对 mhw-tas 其余部分（IPC 协议、录像、遥测、甜点统计）和
//  mhw-rng（MIRA / thk / crit 状态块）的依赖；回退计划（追帧）也去掉了，只回到关键帧。
//  kTasRewindSlotCount / kTasRewindSlotEmpty / TasRewindStatus 原在 tas_ipc_protocol.h，搬到这里。
// ============================================================================
#include "state_runtime/mhw_state_types.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace tas {

constexpr std::size_t   kTasRewindSlotCount = 5U;
constexpr std::uint32_t kTasRewindSlotEmpty = 0xFFFFFFFFU;

enum class TasRewindStatus : std::uint8_t {
    Disabled        = 0,
    NoBootDll       = 1,
    Dx12Unsupported = 2,
    Ready           = 3,
    Capturing       = 4,
    Restoring       = 5,
    CatchingUp      = 6,
    Failed          = 7
};

constexpr std::uint32_t kRewindMinBudgetMb      = 256U;
constexpr std::uint32_t kRewindMaxBudgetMb      = 4096U;
constexpr std::uint32_t kRewindDefaultBudgetMb  = 2048U;
constexpr std::uint16_t kRewindMinIntervalF     = 15U;
constexpr std::uint16_t kRewindMaxIntervalF     = 600U;
constexpr std::uint16_t kRewindDefaultIntervalF = 120U;

constexpr std::size_t   kRewindPageSize         = mhw_state::kPageSize;
constexpr std::size_t   kRewindAllocHeaderSize  = mhw_state::kAllocHeaderSize;

inline std::uint32_t ClampRewindBudgetMb(std::uint32_t mb) noexcept {
    if (mb < kRewindMinBudgetMb) return kRewindMinBudgetMb;
    if (mb > kRewindMaxBudgetMb) return kRewindMaxBudgetMb;
    return mb;
}

inline std::uint16_t ClampRewindIntervalF(std::uint32_t intervalF) noexcept {
    if (intervalF < kRewindMinIntervalF) return kRewindMinIntervalF;
    if (intervalF > kRewindMaxIntervalF) return kRewindMaxIntervalF;
    return static_cast<std::uint16_t>(intervalF);
}

inline const char* RewindStatusName(TasRewindStatus st) noexcept {
    switch (st) {
        case TasRewindStatus::Disabled:        return "DISABLED";
        case TasRewindStatus::NoBootDll:       return "NO_BOOT";
        case TasRewindStatus::Dx12Unsupported: return "DX12_UNSUPPORTED";
        case TasRewindStatus::Ready:           return "READY";
        case TasRewindStatus::Capturing:       return "CAPTURING";
        case TasRewindStatus::Restoring:       return "RESTORING";
        case TasRewindStatus::CatchingUp:      return "CATCHING_UP";
        case TasRewindStatus::Failed:          return "FAILED";
        default:                               return "UNKNOWN";
    }
}

struct TasRewindConfig {
    bool          enabled           = true;
    std::uint16_t keyframeIntervalF = kRewindDefaultIntervalF;
    std::uint32_t ramBudgetMb       = kRewindDefaultBudgetMb;
    bool          diagScan          = false;
};

using TasRewindArenaHeader   = mhw_state::ArenaHeader;
using TasRewindLiveChunkDesc = mhw_state::LiveChunkDesc;
using TasRewindByteRun       = mhw_state::ByteRun;

// External metadata attached to every keyframe and savestate slot
// （BTD：原来还有 MIRA / thk / crit 状态块和 TasEngine 的录像状态，独立版不需要）
struct TasRewindExternalState {
    std::vector<TasRewindArenaHeader> arenaHeaders;
    std::vector<std::uint64_t>        wwiseGameObjIds;

    std::size_t ApproxBytes() const noexcept {
        return arenaHeaders.size() * sizeof(TasRewindArenaHeader) +
               wwiseGameObjIds.size() * sizeof(std::uint64_t);
    }
};

// Scope guardrail bitmask (Mechanism 4A — re-exported from state_runtime/mhw_state_types.h)
using TasRewindGuardrailFlags = mhw_state::GuardrailFlags;
using mhw_state::kGuardrailNone;
using mhw_state::kGuardrailLoading;
using mhw_state::kGuardrailCutscene;
using mhw_state::kGuardrailQuestChange;
using mhw_state::kGuardrailAreaChange;
using mhw_state::kGuardrailPlayerDead;
using mhw_state::kGuardrailAsyncLoading;
using mhw_state::kGuardrailPlayerPtrChange;
using mhw_state::kGuardrailAutoClearMask;

} // namespace tas
