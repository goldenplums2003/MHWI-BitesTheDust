#pragma once
// ============================================================================
//  mhw_tas_boot.dll — Mechanism 3: Exact Refcount-Conserving Epoch Quarantine
//  Covers:
//    - `nDraw::Resource` (+0x48 refcount): ctor, addRef, releaseA, releaseB
//    - `nDraw` base (+0x08 refcount): InitRenderResourceBase, addRef, release
//    - `cResource` (+0x5C refcount): ctor, addRef, loadResource, FUN_1422225b0, release
//  Zero overhead pass-through when disarmed or on DX12 (`isD3D12 == 1`).
// ============================================================================
#include "../include/mhw_tas_boot_api.h"

#include <cstddef>
#include <cstdint>

namespace tas_boot {

// Allocates fixed-capacity VirtualAlloc journal rings and installs Mechanism 3 hooks.
bool InstallQuarantineHooks(std::uintptr_t exeBase,
                            std::uint32_t& ioHooksMask,
                            char*          errBuf,
                            std::size_t    errCap) noexcept;

// Called by `boot_segregation.cpp` if `IsD3D12 != 0` is detected at `sRender::init`.
void DisarmQuarantineForD3D12() noexcept;

// Public ABI implementations forwarded from `MhwTasBootApi`.
bool          __fastcall Api_SetRewindArmed(bool armed, std::uint32_t curFrame) noexcept;
void          __fastcall Api_OnFrameAdvance(std::uint32_t curFrame) noexcept;
bool          __fastcall Api_RollbackToEpoch(std::uint32_t targetFrame) noexcept;
std::uint32_t __fastcall Api_EvictEpochsBefore(std::uint32_t oldestFrame) noexcept;
void          __fastcall Api_ClearAllEpochs() noexcept;

void FillQuarantineStatus(MhwTasBootStatus& st) noexcept;
void FillQuarantineStatusTryLock(MhwTasBootStatus& st) noexcept;
bool IsQuarantineArmed() noexcept;
std::uint32_t GetQuarantineFrame() noexcept;
void SetQuarantineFrame(std::uint32_t curFrame) noexcept;

} // namespace tas_boot
