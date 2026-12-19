#pragma once
// ============================================================================
//  MHW:I 15.23 Engine State Runtime — Wwise Audio Diff-Resync Bridge
//  - Zero `<windows.h>`, zero `<d3d11.h>`, zero TAS/MIRA dependencies.
// ============================================================================
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace mhw_state {

void SnapshotActiveWwiseIdsSEH(std::uintptr_t              exeBase,
                               std::vector<std::uint64_t>& outIds) noexcept;
bool ContainsU64Vec(const std::vector<std::uint64_t>& vec, std::uint64_t val) noexcept;
std::uint32_t ClearOneWwiseQueueSEH(std::uintptr_t qAddr,
                                    std::size_t    wrOff,
                                    std::size_t    rdOff,
                                    std::size_t    csOff) noexcept;
void ClearAllWwiseQueuesSEH(std::uintptr_t exeBase) noexcept;
void WaitWwiseWorkerIdleSEH(std::uintptr_t           exeBase,
                            std::uint32_t            maxMs,
                            const std::atomic<bool>* wwiseGateParked) noexcept;
bool CallWwiseStopAndDrainSEH(std::uintptr_t exeBase) noexcept;
void CallWwiseRenderAudioSEH(std::uintptr_t exeBase) noexcept;
void CallWwiseUnregisterSEH(std::uintptr_t exeBase, std::uint64_t id) noexcept;
void CallWwiseRegisterSEH(std::uintptr_t exeBase, std::uint64_t id) noexcept;
bool ReadWwiseWorkerStateSEH(std::uintptr_t exeBase, std::uint32_t& outState) noexcept;

// Cohesive Pillar 2 restore phase helpers
bool PreRestoreWwiseDrainAndDiffSEH(std::uintptr_t                    exeBase,
                                    const std::vector<std::uint64_t>& targetIdsT0,
                                    const std::atomic<bool>*          wwiseGateParked,
                                    std::vector<std::uint64_t>&       outIdsT1) noexcept;

void PostRestoreWwiseResyncSEH(std::uintptr_t                    exeBase,
                               const std::vector<std::uint64_t>& restoredIdsT0,
                               const std::vector<std::uint64_t>& idsT1,
                               const std::atomic<bool>*          wwiseGateParked) noexcept;

} // namespace mhw_state
