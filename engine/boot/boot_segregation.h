#pragma once
// ============================================================================
//  mhw_tas_boot.dll — Mechanism 2: Structural Allocator Segregation
//  - Slot 0x22 (`AK_SDK`): isolates Wwise SDK pools out of Slot 0x14
//  - Slot 0x21 (`TAS_SideArena`): isolates non-sim singletons & threads
//  - `MtScalableAllocator::Free` O(1) true-owner dispatch (`sAllAllocators[regId]`)
//  - `MT_VirtualAlloc` `MEM_WRITE_WATCH` injection & chunk tracking
// ============================================================================
#include "../include/mhw_tas_boot_api.h"

#include <cstdint>

namespace tas_boot {

// Initializes Win32 TLS slots before installing any hooks.
bool InitSegregationTls() noexcept;

// Installs all Mechanism 2 allocator, VM, AK SDK, singleton & non-sim thread hooks.
bool InstallSegregationHooks(std::uintptr_t exeBase,
                             std::uint32_t& ioHooksMask,
                             char*          errBuf,
                             std::size_t    errCap) noexcept;

// Public ABI implementations forwarded from `MhwTasBootApi`.
void          __fastcall Api_EnterSideArena() noexcept;
void          __fastcall Api_LeaveSideArena() noexcept;
std::uint32_t __fastcall Api_EnumWatchedRegions(MhwTasBootRegion* outRegions, std::uint32_t cap) noexcept;
std::uint32_t __fastcall Api_PollDirtyPages(void** outAddrs, std::uint32_t cap, bool reset) noexcept;
std::uint32_t __fastcall Api_EnumExcludedRegions(MhwTasBootRegion* outRegions, std::uint32_t cap) noexcept;
bool          __fastcall Api_BeginRestoreBarrier(std::uint32_t timeoutMs) noexcept;
void          __fastcall Api_EndRestoreBarrier() noexcept;
void          __fastcall Api_CommitCaptureEpoch(std::uint32_t capturedFrame) noexcept;

// Status & shared TLS helpers used by `boot_main.cpp` and `boot_quarantine.cpp`.
void FillSegregationStatus(MhwTasBootStatus& st) noexcept;
void FillSegregationStatusTryLock(MhwTasBootStatus& st) noexcept;
bool IsD3D12Detected() noexcept;
bool IsSideArenaActive() noexcept;
void EnterForceSideArena() noexcept;
void LeaveForceSideArena() noexcept;
bool IsForceSideArenaActive() noexcept;
bool IsAkSdkArenaActive() noexcept;
void EnterResourceLoad() noexcept;
void LeaveResourceLoad() noexcept;
bool IsInResourceLoad() noexcept;
bool IsExcludedObjectSEH(const void* obj) noexcept;
bool IsInQuarantineOp() noexcept;
void SetInQuarantineOp(bool active) noexcept;
void EnterBootSehProbe() noexcept;
void LeaveBootSehProbe() noexcept;
bool IsInBootSehProbe() noexcept;
void* GetTlsLastCResBirth() noexcept;
void  SetTlsLastCResBirth(void* obj) noexcept;
void  EmitBootDiag(int level, const char* msg) noexcept;
void  SetBootDiagCallback(MhwTasBootDiagFn fn, void* ctx) noexcept;

// Mechanism 3 VM chunk epoch quarantine (MT_VirtualFree_Release / Decommit)
void          RollbackVmChunksToEpoch(std::uint32_t targetFrame) noexcept;
std::uint32_t EvictVmChunksBefore(std::uint32_t oldestFrame) noexcept;
void          ClearAllQuarantinedVmChunks() noexcept;
bool          IsChunkTableOverflowed() noexcept;

// Crash-time diagnostic formatter (non-blocking lock-free/try-lock; safe inside VEH).
int FormatAddrVmDiag(std::uintptr_t addr, char* outBuf, std::size_t outCap) noexcept;

} // namespace tas_boot
