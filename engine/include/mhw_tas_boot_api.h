#pragma once
// ============================================================================
//  MHW:I 15.23 Pre-MtMain Boot Hook & Structural Segregation ABI
//  Module : `nativePC\plugins\mhw_tas_boot.dll`
//  Export : `extern "C" const MhwTasBootApi* __fastcall MhwTasBoot_GetApi()`
//
//  Strict Pure-POD C ABI (ZERO `<windows.h>` dependency).
//  Consumed dynamically via `GetModuleHandleW(L"mhw_tas_boot.dll")` ->
//  `GetProcAddress(hMod, "MhwTasBoot_GetApi")` so `rng_tas.dll` has zero
//  hard link dependency and degrades cleanly to `RerunTo` when absent.
// ============================================================================
#include <cstddef>
#include <cstdint>

constexpr std::uint32_t kMhwTasBootMagic      = 0x5442544DU; // 'MTBT'
constexpr std::uint32_t kMhwTasBootApiVersion = 1U;
constexpr const char*   kMhwTasBootExportName = "MhwTasBoot_GetApi";
constexpr const wchar_t* kMhwTasBootDllNameW  = L"mhw_tas_boot.dll";

constexpr std::uint32_t kBootRegionFlagWriteWatch = 1U << 0; // Allocated with MEM_WRITE_WATCH
constexpr std::uint32_t kBootRegionFlagCommitted  = 1U << 1; // Backing pages committed
constexpr std::uint32_t kBootRegionFlagDecommit   = 1U << 2; // Partially/fully decommitted

enum MhwTasBootRegionKind : std::uint32_t {
    kBootRegionUnknown        = 0U,
    kBootRegionSimChunk       = 1U, // Watched sim allocator chunk (Slot 0x03/0x0C/0x14/etc.)
    kBootRegionExcludedSlot21 = 2U, // TLS Side-Arena (Slot 0x21)
    kBootRegionExcludedSlot22 = 3U, // AK SDK Pools (Slot 0x22)
    kBootRegionExcludedSlot12 = 4U, // Render / nDraw (Slot 0x12)
    kBootRegionExcludedOther  = 5U, // Excluded slots (0x04/0x0E/0x0F/0x10/0x11) or raw excluded allocs
    kBootRegionLiveSingleton  = 6U  // Live excluded singleton span (cD3DRender/sMhRender/sMhResource/sMhNetwork)
};

// Diagnostic callback severity levels for `MhwTasBootDiagFn`.
enum MhwTasBootDiagLevel : int {
    kBootDiagInfo  = 0,
    kBootDiagWarn  = 1,
    kBootDiagError = 2
};

using MhwTasBootDiagFn = void (__fastcall *)(int level, const char* msg, void* ctx);

#pragma pack(push, 8)

struct MhwTasBootRegion {
    std::uintptr_t base;       // Start VA of chunk or singleton span
    std::size_t    size;       // Byte length
    std::uint32_t  slotId;     // MT allocator slot ID (0..0x22), or 0xFFFFFFFFU for singleton/unknown
    std::uint32_t  kind;       // MhwTasBootRegionKind
    std::uint32_t  flags;      // kBootRegionFlag*
    std::uint32_t  reserved;
    char           tag[32];    // NUL-terminated descriptive tag (e.g. "Slot03", "Slot14", "cD3DRender")
};

struct MhwTasBootStatus {
    std::uint32_t structSize;            // Set to sizeof(MhwTasBootStatus) by callee
    std::uint8_t  bootHooked;            // 1 if boot hooks installed strictly pre-MtMain
    std::uint8_t  tooLate;               // 1 if loaded after sAllocatorTable[1] != NULL
    std::uint8_t  isD3D12;               // 1 if IsD3D12 != 0 observed at sRender::init (quarantine disarmed)
    std::uint8_t  segregationActive;     // 1 if Slot 0x21 + Slot 0x22 + Free true-owner dispatch active
    std::uint8_t  rewindArmed;           // 1 if Mechanism 3 epoch quarantine/journals currently armed
    std::uint8_t  quarantineOverflow;    // 1 if any birth/addRef/release journal hit capacity since last clear
    std::uint8_t  chunkTableOverflow;    // 1 if chunk tracking table hit capacity since last clean clear
    std::uint8_t  reserved0;             // Padding

    std::uint32_t slot21Id;              // 0x21 when created, else 0xFFFFFFFFU
    std::uint32_t slot21RegId;           // regId in sAllAllocators[64], else 0xFFFFFFFFU
    std::uint32_t slot22Id;              // 0x22 when created, else 0xFFFFFFFFU
    std::uint32_t slot22RegId;           // regId in sAllAllocators[64], else 0xFFFFFFFFU

    std::uint32_t trackedChunkCount;     // Live watched sim chunks (`MT_VirtualAlloc` with MEM_WRITE_WATCH)
    std::uint32_t excludedChunkCount;    // Live excluded chunks (Slot 0x21/0x22/0x12/0x04/0x0E..0x11)
    std::uint32_t writeWatchOk;          // Cumulative sim chunks granted MEM_WRITE_WATCH
    std::uint32_t writeWatchFail;        // Cumulative MEM_WRITE_WATCH fallbacks (expected 0)

    std::uint32_t quarantinePending;     // Pending deferred releases in epoch queue
    std::uint32_t addRefPending;         // Pending journaled addRefs in epoch queue
    std::uint32_t birthPending;          // Pending journaled births in epoch queue
    std::uint32_t hooksInstalledMask;    // Bitmask of installed boot hooks for diagnostics

    std::uint64_t chunkGeneration;       // Monotonic counter bumped on watched chunk add/remove/decommit
    std::uint64_t freeRedirects;         // Cumulative MtScalableAllocator::Free true-owner rcx redirects
    std::uint64_t akAllocsRedirected;    // Cumulative AK::AllocHook calls routed to Slot 0x22
    std::uint64_t sideAllocsRedirected;  // Cumulative TLS side-arena allocs routed to Slot 0x21

    char          initError[128];        // Empty on clean init, else NUL-terminated error summary

    std::uint32_t trackedChunkCap;       // Capacity of chunk tracking table (e.g. 65536)
    std::uint32_t zombieChunkCount;      // Retained zombie slab entries
    std::uint32_t quarantinedFreedCount; // Quarantined-freed sim chunks awaiting eviction
    std::uint32_t reserved1;
    std::uint64_t captureSerial;         // Current monotonic capture epoch serial (starts at 1)
};

struct MhwTasBootApi {
    std::uint32_t magic;       // == kMhwTasBootMagic ('MTBT')
    std::uint32_t apiVersion;  // == kMhwTasBootApiVersion (1)
    std::uint32_t structSize;  // == sizeof(MhwTasBootApi)
    std::uint32_t reserved0;

    // Populates `outStatus` with current boot/segregation/quarantine telemetry.
    void (__fastcall *GetStatus)(MhwTasBootStatus* outStatus);

    // Increments / decrements thread-local `t_sideArenaDepth`.
    // While > 0, `genericAlloc` / `Slot 0x03` allocations on the calling thread are
    // routed to excluded `Slot 0x21` (free-safe across threads via Hook_Free).
    // Intended for `rng_tas.dll` around Hook #9 (`sMhRender::move`) & Hook #18 (`sNetwork::move`).
    void (__fastcall *EnterSideArena)();
    void (__fastcall *LeaveSideArena)();

    // Enumerates live watched sim chunks (candidates for Mirror + MEM_WRITE_WATCH delta capture).
    // Writes up to `cap` entries into `outRegions` and returns the TOTAL live watched chunk count.
    // Pass `outRegions == nullptr, cap == 0` to query count only.
    std::uint32_t (__fastcall *EnumWatchedRegions)(MhwTasBootRegion* outRegions, std::uint32_t cap);

    // Polls `GetWriteWatch` across all `MEM_WRITE_WATCH` watched sim chunks.
    // - Normal poll: writes unique dirty 4KB page addresses into `outAddrs[0..cap)` and returns
    //   the number of addresses written. If `reset == true`, resets write-watch state on polled
    //   chunks atomically (`WRITE_WATCH_FLAG_RESET`).
    // - Fast reset-only mode: pass `outAddrs == nullptr, cap == 0, reset == true` to call
    //   `ResetWriteWatch` on all watched chunks and return `0U`.
    // - Overflow: returns `0xFFFFFFFFU` if total dirty pages exceeded `cap` (caller should fall
    //   back to full watched-chunk comparison for that frame).
    std::uint32_t (__fastcall *PollDirtyPages)(void** outAddrs, std::uint32_t cap, bool reset);

    // Enumerates excluded arenas (`Slot 0x21`, `Slot 0x22`, `Slot 0x12`, other excluded slots)
    // plus live excluded singleton spans (`cD3DRender`, `sMhRender`, `sMhResource`, `sMhNetwork`)
    // for Mechanism 4B's post-rollback Dangling-Pointer Scanner.
    // Writes up to `cap` entries and returns TOTAL live excluded region count.
    std::uint32_t (__fastcall *EnumExcludedRegions)(MhwTasBootRegion* outRegions, std::uint32_t cap);

    // Arms or disarms Mechanism 3 refcount-conserving epoch quarantine & journals.
    // Disarming (`armed == false`) flushes all deferred releases and clears journals cleanly.
    // Returns `false` if `!bootHooked`, `tooLate`, or `isD3D12` (zero-overhead pass-through).
    bool (__fastcall *SetRewindArmed)(bool armed, std::uint32_t curFrame);

    // Updates the current monotonic TAS frame epoch used to stamp birth/addRef/release records.
    void (__fastcall *OnFrameAdvance)(std::uint32_t curFrame);

    // MUST be called during quiescence (after waiting for `sMhResource+0x2110A0 == 0` and
    // BEFORE overwriting sim RAM with the target snapshot!).
    // Conserves exact refcounts across `Slot 0x12` (`nDraw::Resource`, `nDraw` base) and RO `cResource`:
    //   1. Discards deferred `release` entries with `frame > targetFrame`
    //   2. Undoes journaled `addRef` entries with `frame > targetFrame`
    //   3. Force-releases post-`targetFrame` `birth` entries (`frame > targetFrame`) while memory is valid
    // Returns `true` if conservation completed without prior journal overflow.
    bool (__fastcall *RollbackToEpoch)(std::uint32_t targetFrame);

    // Called when the rewind ring evicts keyframes older than `oldestFrame`:
    //   1. Drops `birth` & `addRef` entries with `frame <= oldestFrame` (now committed permanently)
    //   2. Executes deferred `release` entries with `frame <= oldestFrame` (freeing obsolete GPU/RO resources)
    // Returns the number of deferred releases executed.
    std::uint32_t (__fastcall *EvictEpochsBefore)(std::uint32_t oldestFrame);

    // Safely executes all pending deferred releases and clears birth/addRef journals
    // (called on Scope Guardrail auto-clear: loading, cutscene, quest/stage transition, death).
    void (__fastcall *ClearAllEpochs)();

    // Registers an optional diagnostic logger callback (pass `nullptr, nullptr` to detach on unload).
    void (__fastcall *SetDiagCallback)(MhwTasBootDiagFn fn, void* ctx);

    // Structural Allocator Restore Barrier:
    // Blocks all non-calling threads at MT allocator / VM entry points (`genericAlloc`,
    // `AllocTagged`, `AllocFromShard`, `Free`, `MT_VirtualAlloc`, `MT_VirtualFree_*`,
    // `AK::AllocHook`, `AK::FreeHook`) and waits up to `timeoutMs` for all in-flight
    // non-main allocator calls to drain (`inFlight == 0`).
    // Call AFTER Phase 1..3 + `RollbackToEpoch` and BEFORE Phase 4..6 (`SaveRenderSpans` /
    // `SaveLiveCritSecs` / `RestoreKeyframe` / `RestoreRenderSpans` / `DanglingPtrScan`).
    // Returns `true` when drained cleanly; on `false` (timeout), auto-disarms before returning
    // and caller MUST abort restore before writing RAM. `EndRestoreBarrier()` is idempotent.
    bool (__fastcall *BeginRestoreBarrier)(std::uint32_t timeoutMs);
    void (__fastcall *EndRestoreBarrier)();

    // Returns true if the calling thread is currently inside a caught `__try/__except`
    // SEH memory probe inside `mhw_tas_boot.dll` (e.g. `CollectAsyncMaterialChildrenSEH`).
    // Used by `rng_tas.dll`'s first-chance VEH (`TasRewindDiag::VehHandler`) to avoid
    // falsely logging caught SEH probes as `rewind_failure_*.log` errors.
    bool (__fastcall *IsInSehProbe)();

    // Atomically advances the monotonic 64-bit capture epoch serial AND sets
    // g_curFrame = capturedFrame + 1U (call at the END of CaptureKeyframe / SaveSlot
    // while ScopedBootRestoreBarrier is STILL held).
    // Any sim chunk born and freed at the same captureSerial was never observed by any
    // keyframe or savestate slot and is released immediately without quarantine.
    void (__fastcall *CommitCaptureEpoch)(std::uint32_t capturedFrame);
};

#pragma pack(pop)

using MhwTasBoot_GetApiFn = const MhwTasBootApi* (__fastcall *)();

inline constexpr std::size_t kMhwTasBootApiV1MinSize =
    offsetof(MhwTasBootApi, EndRestoreBarrier) + sizeof(void*);
inline constexpr std::size_t kMhwTasBootApiSehProbeSize =
    offsetof(MhwTasBootApi, IsInSehProbe) + sizeof(void*);
inline constexpr std::size_t kMhwTasBootApiCommitCaptureSize =
    offsetof(MhwTasBootApi, CommitCaptureEpoch) + sizeof(void*);

inline bool MhwTasBoot_IsApiValid(const MhwTasBootApi* api) noexcept {
    return api != nullptr &&
           api->magic == kMhwTasBootMagic &&
           api->apiVersion == kMhwTasBootApiVersion &&
           api->structSize >= kMhwTasBootApiV1MinSize &&
           api->GetStatus != nullptr;
}

inline bool MhwTasBoot_HasRestoreBarrier(const MhwTasBootApi* api) noexcept {
    return MhwTasBoot_IsApiValid(api) &&
           api->BeginRestoreBarrier != nullptr &&
           api->EndRestoreBarrier != nullptr;
}

inline bool MhwTasBoot_HasSehProbeQuery(const MhwTasBootApi* api) noexcept {
    return MhwTasBoot_IsApiValid(api) &&
           api->structSize >= kMhwTasBootApiSehProbeSize &&
           api->IsInSehProbe != nullptr;
}

inline bool MhwTasBoot_HasCommitCaptureEpoch(const MhwTasBootApi* api) noexcept {
    return MhwTasBoot_IsApiValid(api) &&
           api->structSize >= kMhwTasBootApiCommitCaptureSize &&
           api->CommitCaptureEpoch != nullptr;
}
