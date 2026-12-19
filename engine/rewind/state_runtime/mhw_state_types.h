#pragma once
// ============================================================================
//  MHW:I 15.23 Engine State Runtime — Pure POD Types & Constants
//  - Zero `<windows.h>`, zero `<d3d11.h>`, zero TAS/MIRA dependencies.
// ============================================================================
#include <cstddef>
#include <cstdint>

namespace mhw_state {

inline constexpr std::size_t   kPageSize             = 0x1000U;
inline constexpr std::size_t   kAllocHeaderSize      = 0x0658U;
inline constexpr std::size_t   kCD3DRenderSize       = 0x42720U;
inline constexpr std::size_t   kResLiveTailSize      = 0x8EC0U; // 0x219F60 - 0x2110A0
inline constexpr std::size_t   kWin64CritSecSize     = 40U;
inline constexpr std::uint32_t kDefaultGateTimeoutMs = 250U;

struct ArenaHeader {
    std::uint32_t  slot       = 0U;
    std::uint32_t  headerSize = static_cast<std::uint32_t>(kAllocHeaderSize);
    std::uintptr_t allocPtr   = 0U;
    std::uint8_t   header[kAllocHeaderSize]{};
};

struct LiveChunkDesc {
    std::uint32_t  slot       = 0U;
    std::uintptr_t liveBase   = 0U;
    std::size_t    bytes      = 0U;
    bool           writeWatch = false;
};

struct ByteRun {
    std::size_t offset = 0U;
    std::size_t length = 0U;
};

struct PreflightFailure {
    const char*    kind  = nullptr;
    std::uint32_t  slot  = 0U;
    std::uintptr_t base  = 0U;
    std::size_t    bytes = 0U;
};

// Scope guardrail bitmask (Mechanism 4A)
enum GuardrailFlags : std::uint32_t {
    kGuardrailNone            = 0U,
    kGuardrailLoading         = 1U << 0, // uGUINowLoading+0x1D04 == 1 or 2
    kGuardrailCutscene        = 1U << 1, // sEventDemo Path A or Path B active
    kGuardrailQuestChange     = 1U << 2, // sQuest state/status/end/questId changed
    kGuardrailAreaChange      = 1U << 3, // sMhArea isVillage or mStageId changed
    kGuardrailPlayerDead      = 1U << 4, // uPlayer HP <= 0 (level-triggered; pauses new capture without clearing ring/slots)
    kGuardrailAsyncLoading    = 1U << 5, // sMhResource queued/worker/stream active (blocks capture, no clear alone)
    kGuardrailPlayerPtrChange = 1U << 6  // uPlayer* pointer changed/reallocated (structural break -> auto-clear)
};

inline constexpr std::uint32_t kGuardrailAutoClearMask =
    kGuardrailLoading | kGuardrailCutscene | kGuardrailQuestChange |
    kGuardrailAreaChange | kGuardrailPlayerPtrChange;

} // namespace mhw_state
