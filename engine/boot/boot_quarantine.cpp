#include "safe_probe.h"
#include "boot_quarantine.h"
#include "boot_addresses.h"
#include "boot_hook.h"
#include "boot_segregation.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cstring>

namespace tas_boot {
namespace {

constexpr std::uint32_t kMaxBirths            = 524288U;
constexpr std::uint32_t kMaxAddRefs           = 1048576U;
constexpr std::uint32_t kMaxReleases          = 1048576U;
constexpr std::uint32_t kMaxExclCResAcq       = 131072U;
constexpr std::uint32_t kMaxExclCResOrphans   = 131072U;
constexpr std::uint32_t kOrphanHashBuckets    = 262144U; // Power of 2 (2x kMaxExclCResOrphans, max load <= 0.5)
constexpr std::uint32_t kOrphanHashMask       = kOrphanHashBuckets - 1U;
constexpr std::uint32_t kMaxExecBatch         = kMaxBirths + kMaxAddRefs + kMaxExclCResAcq; // 1,703,936U: structurally covers all births + addRefs + dup excl acquires
constexpr std::uint32_t kInvalidOrphanIdx     = 0xFFFFFFFFU;
constexpr std::uint32_t kCancelTailWin        = 256U;  // O(1) same-frame addRef->release cancellation window
constexpr std::uint32_t kCancelReleaseTailWin = 1024U; // O(1) same-frame release->addRef cancellation window

enum ResKind : std::uint8_t {
    kResNDrawResource  = 1U,
    kResNDrawBase      = 2U,
    kResCResource      = 3U,
    kResOutlineGlyph   = 4U, // Pillar 3: OutlineFontManager glyph (+0x60 uint16_t refcount, POD in Slot 0x21)
    kResDistFieldGlyph = 5U  // Pillar 3: DistanceFieldManager glyph (+0x40 uint16_t refcount, POD in Slot 0x21)
};

struct JournalEntry {
    void*         obj;
    void*         mgr;            // sMhResource* for kResCResource (nullptr for nDraw)
    std::uint32_t frame;
    std::uint8_t  kind;           // ResKind
    std::uint8_t  releaseVariant; // 0=releaseA (0x142471C50), 1=releaseB (0x14239DA00)
    std::uint16_t reserved;
};

std::uintptr_t             g_exeBase = 0U;
std::atomic<bool>          g_rewindArmed{ false };
std::atomic<bool>          g_overflowed{ false };
std::atomic<std::uint32_t> g_curFrame{ 0U };

SRWLOCK       g_quarLock             = SRWLOCK_INIT;
JournalEntry* g_births               = nullptr;
std::uint32_t g_birthCount           = 0U;
JournalEntry* g_addRefs              = nullptr;
std::uint32_t g_addRefCount          = 0U;
JournalEntry* g_releases             = nullptr;
std::uint32_t g_releaseCount         = 0U;
JournalEntry* g_exclCResAcquires     = nullptr; // Pillar 1: excluded-slot cResource acquires (+1 ref); orphaned on rollback, never destroyed early
std::uint32_t g_exclCResAcquireCount = 0U;
JournalEntry* g_exclCResOrphans      = nullptr; // Pillar 1/3: deduplicated orphaned excluded-slot refs (at most 1 pin per unique (obj, kind))
std::uint32_t g_exclCResOrphanCount  = 0U;
std::uint32_t g_orphanHash[kOrphanHashBuckets]{}; // Open-addressed O(1) dedup index into g_exclCResOrphans[] (0=empty, else idx+1)
JournalEntry* g_execBatch            = nullptr; // Dedicated non-heap scratch buffer for lock-free release execution

inline std::uint32_t HashOrphanKey(const void* obj, std::uint8_t kind) noexcept {
    std::uint64_t x = reinterpret_cast<std::uintptr_t>(obj) ^ (static_cast<std::uint64_t>(kind) * 0x9E3779B97F4A7C15ULL);
    x ^= x >> 33U;
    x *= 0xFF51AFD7ED558CCDULL;
    x ^= x >> 33U;
    x *= 0xC4CEB9FE1A85EC53ULL;
    x ^= x >> 33U;
    return static_cast<std::uint32_t>(x) & kOrphanHashMask;
}

bool HasOrphanLocked(const void* obj, std::uint8_t kind) noexcept {
    if (!obj || !g_exclCResOrphans || g_exclCResOrphanCount == 0U) return false;
    std::uint32_t b = HashOrphanKey(obj, kind);
    for (std::uint32_t probe = 0U; probe < kOrphanHashBuckets; ++probe) {
        const std::uint32_t entry = g_orphanHash[b];
        if (entry == 0U) return false;
        const JournalEntry& e = g_exclCResOrphans[entry - 1U];
        if (e.obj == obj && e.kind == kind) return true;
        b = (b + 1U) & kOrphanHashMask;
    }
    return false;
}

void InsertOrphanHashLocked(const void* obj, std::uint8_t kind, std::uint32_t idx) noexcept {
    std::uint32_t b = HashOrphanKey(obj, kind);
    for (std::uint32_t probe = 0U; probe < kOrphanHashBuckets; ++probe) {
        if (g_orphanHash[b] == 0U) {
            g_orphanHash[b] = idx + 1U;
            return;
        }
        b = (b + 1U) & kOrphanHashMask;
    }
}

void RemoveOrphanHashLocked(const void* obj, std::uint8_t kind, std::uint32_t idx) noexcept {
    std::uint32_t b   = HashOrphanKey(obj, kind);
    std::uint32_t pos = kOrphanHashBuckets;
    for (std::uint32_t probe = 0U; probe < kOrphanHashBuckets; ++probe) {
        const std::uint32_t entry = g_orphanHash[b];
        if (entry == 0U) return;
        if (entry == idx + 1U) {
            pos = b;
            break;
        }
        b = (b + 1U) & kOrphanHashMask;
    }
    if (pos >= kOrphanHashBuckets) return;

    std::uint32_t hole = pos;
    std::uint32_t cur  = (hole + 1U) & kOrphanHashMask;
    while (g_orphanHash[cur] != 0U) {
        const std::uint32_t curIdx   = g_orphanHash[cur] - 1U;
        const JournalEntry& curEntry = g_exclCResOrphans[curIdx];
        const std::uint32_t ideal    = HashOrphanKey(curEntry.obj, curEntry.kind);
        const std::uint32_t distHole = (hole - ideal) & kOrphanHashMask;
        const std::uint32_t distCur  = (cur  - ideal) & kOrphanHashMask;
        if (distHole < distCur) {
            g_orphanHash[hole] = g_orphanHash[cur];
            hole = cur;
        }
        cur = (cur + 1U) & kOrphanHashMask;
    }
    g_orphanHash[hole] = 0U;
}

void UpdateOrphanHashIdxLocked(const void* obj, std::uint8_t kind, std::uint32_t oldIdx, std::uint32_t newIdx) noexcept {
    std::uint32_t b = HashOrphanKey(obj, kind);
    for (std::uint32_t probe = 0U; probe < kOrphanHashBuckets; ++probe) {
        const std::uint32_t entry = g_orphanHash[b];
        if (entry == 0U) return;
        if (entry == oldIdx + 1U) {
            g_orphanHash[b] = newIdx + 1U;
            return;
        }
        b = (b + 1U) & kOrphanHashMask;
    }
}

void RebuildOrphanHashLocked() noexcept {
    std::memset(g_orphanHash, 0, sizeof(g_orphanHash));
    if (!g_exclCResOrphans) return;
    for (std::uint32_t i = 0U; i < g_exclCResOrphanCount; ++i) {
        if (g_exclCResOrphans[i].obj != nullptr) {
            InsertOrphanHashLocked(g_exclCResOrphans[i].obj, g_exclCResOrphans[i].kind, i);
        }
    }
}

struct ScopedResourceLoadGuard {
    ScopedResourceLoadGuard() noexcept  { EnterResourceLoad(); }
    ~ScopedResourceLoadGuard() noexcept { LeaveResourceLoad(); }
    ScopedResourceLoadGuard(const ScopedResourceLoadGuard&)            = delete;
    ScopedResourceLoadGuard& operator=(const ScopedResourceLoadGuard&) = delete;
};

struct ScopedForceSideArenaGuard {
    ScopedForceSideArenaGuard() noexcept  { EnterForceSideArena(); }
    ~ScopedForceSideArenaGuard() noexcept { LeaveForceSideArena(); }
    ScopedForceSideArenaGuard(const ScopedForceSideArenaGuard&)            = delete;
    ScopedForceSideArenaGuard& operator=(const ScopedForceSideArenaGuard&) = delete;
};

struct ScopedSideArenaGuard {
    ScopedSideArenaGuard() noexcept  { Api_EnterSideArena(); }
    ~ScopedSideArenaGuard() noexcept { Api_LeaveSideArena(); }
    ScopedSideArenaGuard(const ScopedSideArenaGuard&)            = delete;
    ScopedSideArenaGuard& operator=(const ScopedSideArenaGuard&) = delete;
};

// Active batch execution state (used ONLY on the Main Thread while `IsInQuarantineOp()` is true
// during `Api_RollbackToEpoch` or `Api_ClearAllEpochs`, so transitive child releases inside parent
// destructors cancel their duplicate pending entry in `g_execBatch`!).
enum ExecBatchTag : std::uint16_t {
    kExecTagNormal     = 0U, // Birth (in Rollback) or legitimate deferred release from g_releases (in Evict/ClearAll)
    kExecTagAddRefUndo = 1U, // AddRef undo (in Rollback Tiers 0..4)
    kExecTagExclOrphan = 2U  // Speculative excluded-slot orphan / Tier-5 dup orphan (cancellable in Rollback & ClearAll)
};

enum BatchExecMode : std::uint8_t {
    kBatchModeNone     = 0U, // Api_EvictEpochsBefore: no cancellation, no ForceSyncDestroy
    kBatchModeRollback = 1U, // Api_RollbackToEpoch: full cancellation + ForceSyncDestroy (GPU drained)
    kBatchModeClearAll = 2U  // Api_ClearAllEpochs: cancel ONLY kExecTagExclOrphan; NO ForceSyncDestroy (GPU live)
};

constexpr std::uintptr_t kRvaMtObjectVft             = 0x02E4F640ULL; // MtObject::vft (destroyed sentinel; +0x28 == 0)
constexpr std::uintptr_t kRvaNDrawMaterialVft        = 0x03518AC8ULL; // nDraw::Material::vft (composite owner)
constexpr std::uintptr_t kRvaNDrawRtvVft             = 0x0351C7F0ULL; // nDraw::RenderTargetView::vft (leaf view owned by Texture)
constexpr std::uintptr_t kRvaNDrawDsvVft             = 0x0351C830ULL; // nDraw::DepthStencilView::vft (leaf view owned by Texture)
constexpr std::uintptr_t kRvaNDrawTextureVft         = 0x0351C870ULL; // nDraw::Texture::vft (owns RTV/DSV children)
constexpr std::uintptr_t kRvaInlinedBaseVft          = 0x03545740ULL; // cD3D11SRV/RTV vft whose dtor inlines lock xadd [rcx+8], -1
constexpr std::uintptr_t kRvaInlinedBaseDtor         = 0x02553D80ULL; // 0x142553D80: inlined nDraw::Base release on [this+0x18]
// Verified 15.23 rTexture & subclass vftables (all call rTexture::ctor @ 0x1422E9C80)
constexpr std::uintptr_t kRvaRTextureVft             = 0x03512160ULL; // rTexture::vft (0x143512160)
constexpr std::uintptr_t kRvaRExternalTextureVft     = 0x02F84A78ULL; // rExternalTexture::vft (0x142F84A78)
constexpr std::uintptr_t kRvaRRenderTargetTextureVft = 0x03522978ULL; // rRenderTargetTexture::vft (0x143522978)
constexpr std::uintptr_t kRvaRSceneTextureVft        = 0x0353C510ULL; // rSceneTexture::vft (0x14353C510)
// Verified 15.23 StreamRing layout (FUN_142220470, FUN_1422211c0, FUN_142225b50, FUN_142226400):
//   - Global array `void* StreamRing[10][0x2000]` at VA 0x145123A40 (RVA 0x05123A40, 0xA0000 bytes).
//   - `sMhResource+0x2193FC`: `uint32_t maxIdx[10]` (inclusive max slot index per ring).
//   - `sMhResource+0x217190`: `void* evictQueue[0x400]` (0x2000 bytes, pending MonitorThread -> FUN_1422211c0 evictions).
//   - `sMhResource+0x219428`: `void* inflightQueue[0x100]` (0x800 bytes, in-flight mip-stream completions).
constexpr std::uintptr_t kRvaStreamRing              = 0x05123A40ULL;
constexpr std::uint32_t  kStreamRingCount            = 10U;
constexpr std::uint32_t  kStreamRingSlots            = 0x2000U;
constexpr std::size_t    kOffSMhResEvictQueue        = 0x00217190U;
constexpr std::uint32_t  kSMhResEvictQueueSlots      = 0x0400U;
constexpr std::size_t    kOffSMhResStreamMaxIdx      = 0x002193FCU;
constexpr std::size_t    kOffSMhResInflightQueue     = 0x00219428U;
constexpr std::uint32_t  kSMhResInflightQueueSlots   = 0x0100U;
// Verified error-cleanup & StreamRing eviction call-next RVAs where `cResource::release`
// (`0x1422174D0`, tail-calling `sMhResource::releaseResource`) MUST run immediately:
//   - 0x1422250D1 -> next 0x1422250D6 (TryLoadFile cache-hit wait failure)
//   - 0x1422253CE -> next 0x1422253D3 (TryLoadFile fresh-birth load failure)
//   - 0x1422228B0 -> next 0x1422228B5 (FUN_1422225b0 load failure)
//   - 0x1422212CE -> next 0x1422212D3 (FUN_1422211c0 StreamRing eviction when mRefCount == 1)
constexpr std::uintptr_t kRvaCResErrCleanupRet1      = 0x022250D6ULL;
constexpr std::uintptr_t kRvaCResErrCleanupRet2      = 0x022253D3ULL;
constexpr std::uintptr_t kRvaCResErrCleanupRet3      = 0x022228B5ULL;
constexpr std::uintptr_t kRvaStreamRingEvictRet      = 0x022212D3ULL;
std::atomic<std::uint8_t> g_batchExecMode{ kBatchModeNone };
std::uint32_t             g_rollbackBatchCurIdx    = 0U;
std::uint32_t             g_rollbackBatchEnd       = 0U;
std::uint32_t             g_rollbackNewOrphanStart = kInvalidOrphanIdx;

// Mechanism 3 detours
BootDetour g_hkNDrawResCtor;
BootDetour g_hkNDrawResAddRef;
BootDetour g_hkNDrawResReleaseA;
BootDetour g_hkNDrawResReleaseB;
BootDetour g_hkNDrawBaseInit;
BootDetour g_hkNDrawBaseAddRef;
BootDetour g_hkNDrawBaseRelease;
BootDetour g_hkCResCtor;
BootDetour g_hkCResAddRef;
BootDetour g_hkCResLoadResource;
BootDetour g_hkCResFun2225b0;
BootDetour g_hkCResRelease;
BootDetour g_hkOutlineFontRequest;
BootDetour g_hkOutlineFontRelease;
BootDetour g_hkDistanceFieldRequest;
BootDetour g_hkDistanceFieldRelease;

using NDrawResCtorFn    = void* (__fastcall *)(void* self);
using NDrawResAddRefFn  = std::uint8_t (__fastcall *)(void* self);
using NDrawBaseInitFn   = void* (__fastcall *)(void* self);
using VoidPtr1Fn        = void (__fastcall *)(void* self);
using CResCtorFn        = void* (__fastcall *)(void* self);
using CResAddRefFn      = void (__fastcall *)(void* mgr, void* res);
using CResLoadResFn     = void* (__fastcall *)(void* mgr, void* dti, const char* path, std::uint32_t flags);
using CResFun2225b0Fn   = void* (__fastcall *)(void* mgr, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4, std::uint32_t a5);
using CResReleaseFn     = void (__fastcall *)(void* mgr, void* res);
using OutlineFontReqFn  = void* (__fastcall *)(
    void* self, void* font, std::uint32_t a3, std::uint32_t a4,
    std::uint32_t a5, std::uint32_t a6, float a7, std::uint8_t a8, std::uint8_t a9);
using DistFieldReqFn    = void* (__fastcall *)(void* self, std::uint64_t a2, void* a3, std::uint8_t a4, std::uint8_t a5);
using GlyphReleaseFn    = void (__fastcall *)(void* mgr, void* glyph);

inline bool ShouldTrack() noexcept {
    // Never journal births/addRefs/releases inside `ScopedSideArena` (`StreamLoop`, `RenderingThread`,
    // `sMhRender::move`, `OutlineFontThread`, `DistanceFieldThread`, etc.): objects created there are
    // owned by excluded memory (e.g. `rTexture+0x2A8` in `Slot 0x10`, `sMhResource+0x219428` in `Slot 0x21`),
    // which `RestoreKeyframe` never reverts — force-releasing them on rollback causes UAF!
    // Fail-closed on overflow: once ANY journal ring hits capacity, stop recording into ALL rings
    // immediately so `g_addRefs`/`g_births` can NEVER accumulate unpaired post-overflow entries.
    return g_rewindArmed.load(std::memory_order_acquire) &&
           !g_overflowed.load(std::memory_order_acquire) &&
           !IsD3D12Detected() &&
           !IsInQuarantineOp() &&
           !IsSideArenaActive() &&
           !IsAkSdkArenaActive();
}

void* GetLiveSMhResource() noexcept {
    if (!g_exeBase) return nullptr;
    return *reinterpret_cast<void* const*>(g_exeBase + addr::kRvaSMhResourceInstance);
}

void RecordBirth(void* obj, void* mgr, std::uint8_t kind) noexcept {
    if (!obj || !g_births) return;
    const std::uint32_t frame = g_curFrame.load(std::memory_order_acquire);
    ::AcquireSRWLockExclusive(&g_quarLock);
    if (g_overflowed.load(std::memory_order_acquire)) {
        ::ReleaseSRWLockExclusive(&g_quarLock);
        return;
    }
    if (g_birthCount < kMaxBirths) {
        JournalEntry& e = g_births[g_birthCount++];
        e.obj            = obj;
        e.mgr            = mgr;
        e.frame          = frame;
        e.kind           = kind;
        e.releaseVariant = 0U;
        e.reserved       = 0U;
    } else {
        g_overflowed.store(true, std::memory_order_release);
    }
    ::ReleaseSRWLockExclusive(&g_quarLock);
}

inline bool IsCResFailedLoadCleanupRet(std::uintptr_t retAddr) noexcept {
    if (!g_exeBase) return false;
    const std::uintptr_t rva = retAddr - g_exeBase;
    return rva == kRvaCResErrCleanupRet1 ||
           rva == kRvaCResErrCleanupRet2 ||
           rva == kRvaCResErrCleanupRet3;
}

inline bool IsCResStreamRingEvictRet(std::uintptr_t retAddr) noexcept {
    if (!g_exeBase) return false;
    return (retAddr - g_exeBase) == kRvaStreamRingEvictRet;
}

inline bool IsRTextureVft(std::uintptr_t vft) noexcept {
    if (!g_exeBase) return false;
    return vft == (g_exeBase + kRvaRTextureVft) ||
           vft == (g_exeBase + kRvaRExternalTextureVft) ||
           vft == (g_exeBase + kRvaRRenderTargetTextureVft) ||
           vft == (g_exeBase + kRvaRSceneTextureVft);
}

bool IsRTextureObjectSEH(const void* obj) noexcept {
    if (!obj || !g_exeBase) return false;
    bool res = false;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        const std::uintptr_t vft = *reinterpret_cast<const std::uintptr_t*>(obj);
        res = IsRTextureVft(vft);
    })) {
        res = false;
    }
    LeaveBootSehProbe();
    return res;
}

// Read-only SEH-protected StreamRing membership guard for `rTexture` (Crash B / 16316.dmp fix):
// `rTexture::load` (`0x1422EA5C6`) calls `FUN_142225b50(sMhResource, tex, r8b=1)` which executes
// `cResource::addRef(tex)` (+1 ref owned by StreamRing) and inserts `tex` into global
// `StreamRing[10][0x2000]` at `exeBase + 0x05123A40`. StreamRing retains that +1 ref until
// `MonitorThread` moves `tex` to `[sMhResource + 0x217190]` and `FUN_1422211c0` observes
// `mRefCount == 1` and releases it (`ret 0x022212D3`).
// Therefore:
//   - Hard floor (`minRefFloor == 1`, all quarantine `kResCResource` releases): while `tex` is
//     present in StreamRing (or its pending eviction / in-flight queues), `curRef <= 1` means ONLY
//     StreamRing holds a ref -> dropping `1 -> 0` ALWAYS destroys `[tex+0xA8]` underneath
//     `MonitorThread` (`FUN_142220ac0+0x54`)!
//   - Speculative orphan / Tier-5 floor (`minRefFloor == 2`, `kExecTagExclOrphan`): when `curRef <= 2`
//     for a StreamRing-registered `rTexture`, at most 1 external ref remains alongside StreamRing's
//     own ref; skipping the speculative orphan release prevents a latent `-1` deficit if that ref
//     belongs to a surviving excluded-slot / Hub owner (trading a rare benign 1-texture cache
//     retention for 100% immunity against deferred `MonitorThread` crashes on Hub unload).
bool ShouldSkipStreamRingTextureReleaseSEH(const void* obj, std::int32_t minRefFloor) noexcept {
    if (!obj || !g_exeBase || minRefFloor <= 0) return false;
    bool shouldSkip = false;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        const std::uintptr_t vft = *reinterpret_cast<const std::uintptr_t*>(obj);
        if (IsRTextureVft(vft)) {
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(obj);
            const std::int32_t curRef = *reinterpret_cast<const volatile std::int32_t*>(bytes + 0x5CU);
            if (curRef <= minRefFloor) {
                const auto* const streamRing = reinterpret_cast<void* const volatile*>(g_exeBase + kRvaStreamRing);
                const void* const mgr        = GetLiveSMhResource();
                const auto* const mgrBytes   = reinterpret_cast<const std::uint8_t*>(mgr);
                const std::uint32_t hintedRing = *reinterpret_cast<const std::uint32_t*>(bytes + 0xD4U);

                // 1. Scan full hinted ring (0..0x1FFF) first to avoid any race with maxIdx[ring] update.
                if (hintedRing < kStreamRingCount) {
                    const std::size_t ringBase = static_cast<std::size_t>(hintedRing) * kStreamRingSlots;
                    for (std::uint32_t s = 0U; s < kStreamRingSlots; ++s) {
                        if (streamRing[ringBase + s] == obj) {
                            shouldSkip = true;
                            break;
                        }
                    }
                }

                // 2. Scan remaining rings up to inclusive maxIdx[r] + 1 (or full ring if mgr is unavailable).
                if (!shouldSkip) {
                    const auto* const maxIdxArr = mgrBytes
                        ? reinterpret_cast<const volatile std::uint32_t*>(mgrBytes + kOffSMhResStreamMaxIdx)
                        : nullptr;
                    for (std::uint32_t r = 0U; r < kStreamRingCount && !shouldSkip; ++r) {
                        if (r == hintedRing) continue;
                        std::uint32_t limit = kStreamRingSlots;
                        if (maxIdxArr != nullptr) {
                            const std::uint32_t m = maxIdxArr[r];
                            limit = (m < kStreamRingSlots) ? (m + 1U) : kStreamRingSlots;
                        }
                        const std::size_t ringBase = static_cast<std::size_t>(r) * kStreamRingSlots;
                        for (std::uint32_t s = 0U; s < limit; ++s) {
                            if (streamRing[ringBase + s] == obj) {
                                shouldSkip = true;
                                break;
                            }
                        }
                    }
                }

                // 3. Also check MonitorThread -> FUN_1422211c0 pending eviction & in-flight mip queues.
                if (!shouldSkip && mgrBytes != nullptr) {
                    const auto* const evictQ = reinterpret_cast<void* const volatile*>(mgrBytes + kOffSMhResEvictQueue);
                    for (std::uint32_t i = 0U; i < kSMhResEvictQueueSlots; ++i) {
                        if (evictQ[i] == obj) {
                            shouldSkip = true;
                            break;
                        }
                    }
                }
                if (!shouldSkip && mgrBytes != nullptr) {
                    const auto* const inflightQ = reinterpret_cast<void* const volatile*>(mgrBytes + kOffSMhResInflightQueue);
                    for (std::uint32_t i = 0U; i < kSMhResInflightQueueSlots; ++i) {
                        if (inflightQ[i] == obj) {
                            shouldSkip = true;
                            break;
                        }
                    }
                }
            }
        }
    })) {
        shouldSkip = false;
    }
    LeaveBootSehProbe();
    return shouldSkip;
}

void RecordExclAcquire(void* obj, void* mgr, std::uint8_t kind) noexcept {
    if (!obj || !g_exclCResAcquires) return;
    const std::uint32_t frame = g_curFrame.load(std::memory_order_acquire);
    ::AcquireSRWLockExclusive(&g_quarLock);
    if (g_overflowed.load(std::memory_order_acquire)) {
        ::ReleaseSRWLockExclusive(&g_quarLock);
        return;
    }
    if (g_exclCResAcquireCount < kMaxExclCResAcq) {
        JournalEntry& e = g_exclCResAcquires[g_exclCResAcquireCount++];
        e.obj            = obj;
        e.mgr            = mgr;
        e.frame          = frame;
        e.kind           = kind;
        e.releaseVariant = 0U;
        e.reserved       = 0U;
    } else {
        g_overflowed.store(true, std::memory_order_release);
    }
    ::ReleaseSRWLockExclusive(&g_quarLock);
}

void RecordAddRef(void* obj, void* mgr, std::uint8_t kind) noexcept {
    if (!obj || !g_addRefs) return;
    const std::uint32_t frame = g_curFrame.load(std::memory_order_acquire);
    ::AcquireSRWLockExclusive(&g_quarLock);
    if (g_overflowed.load(std::memory_order_acquire)) {
        ::ReleaseSRWLockExclusive(&g_quarLock);
        return;
    }
    if (g_addRefCount < kMaxAddRefs) {
        JournalEntry& e = g_addRefs[g_addRefCount++];
        e.obj            = obj;
        e.mgr            = mgr;
        e.frame          = frame;
        e.kind           = kind;
        e.releaseVariant = 0U;
        e.reserved       = 0U;
    } else {
        g_overflowed.store(true, std::memory_order_release);
    }
    ::ReleaseSRWLockExclusive(&g_quarLock);
}

// Symmetric same-frame `Release -> AddRef` cancellation:
// When a per-frame rebind loop (e.g. `nEffect::Emitter::updateMaterial @ 0x14262C010`) calls
// `T->release()` (deferred in `g_releases[]`, skipping `orig_Release`) and then `T->addRef()`
// on the SAME `curFrame`, cancelling the deferred release and skipping `orig_AddRef` yields exact
// net 0 refcount change and 0 journal growth across both `g_releases[]` and `g_addRefs[]`.
// Also cancels deferred releases for excluded `cResource`s (`kind == kResCResource`), since both
// watched and excluded `cResource` releases defer into `g_releases[]`.
bool TryCancelSameFrameRelease(void* obj, std::uint8_t kind) noexcept {
    if (!obj || !g_releases) return false;
    const std::uint32_t frame = g_curFrame.load(std::memory_order_acquire);
    ::AcquireSRWLockExclusive(&g_quarLock);
    if (g_overflowed.load(std::memory_order_acquire)) {
        ::ReleaseSRWLockExclusive(&g_quarLock);
        return false;
    }
    if (g_releaseCount > 0U) {
        const std::uint32_t minIdx = (g_releaseCount > kCancelReleaseTailWin)
            ? (g_releaseCount - kCancelReleaseTailWin) : 0U;
        for (std::uint32_t i = g_releaseCount; i > minIdx; --i) {
            const JournalEntry& e = g_releases[i - 1U];
            if (e.frame != frame) break; // entries are monotonic in frame
            if (e.kind == kind && e.obj == obj) {
                // Swap-remove within the `e.frame == frame` tail, preserving frame-monotonicity!
                g_releases[i - 1U] = g_releases[g_releaseCount - 1U];
                --g_releaseCount;
                ::ReleaseSRWLockExclusive(&g_quarLock);
                return true;
            }
        }
    }
    ::ReleaseSRWLockExclusive(&g_quarLock);
    return false;
}

bool DeferRelease(void* obj, void* mgr, std::uint8_t kind, std::uint8_t variant) noexcept {
    if (!obj || !g_releases) return false;
    const std::uint32_t frame = g_curFrame.load(std::memory_order_acquire);
    bool deferred = false;
    ::AcquireSRWLockExclusive(&g_quarLock);
    if (g_overflowed.load(std::memory_order_acquire)) {
        ::ReleaseSRWLockExclusive(&g_quarLock);
        return false;
    }

    // Same-frame addRef/release cancellation: +1 followed by -1 within the same `curFrame`
    // has exact net effect 0 for every rollback target (< curFrame AND >= curFrame).
    // Cancelling eliminates >95% of transient per-frame GPU/render refcount churn and prevents overflow!
    if (g_addRefs && g_addRefCount > 0U) {
        const std::uint32_t minIdx = (g_addRefCount > kCancelTailWin) ? (g_addRefCount - kCancelTailWin) : 0U;
        for (std::uint32_t i = g_addRefCount; i > minIdx; --i) {
            const JournalEntry& a = g_addRefs[i - 1U];
            if (a.frame != frame) break; // entries are monotonic in frame
            if (a.kind == kind && a.obj == obj) {
                // Swap-remove from g_addRefs and return false so caller runs orig_Release immediately!
                g_addRefs[i - 1U] = g_addRefs[g_addRefCount - 1U];
                --g_addRefCount;
                ::ReleaseSRWLockExclusive(&g_quarLock);
                return false;
            }
        }
    }

    if ((kind == kResCResource || kind == kResOutlineGlyph || kind == kResDistFieldGlyph) &&
        g_exclCResAcquires && g_exclCResAcquireCount > 0U) {
        const std::uint32_t minIdx = (g_exclCResAcquireCount > kCancelTailWin)
            ? (g_exclCResAcquireCount - kCancelTailWin) : 0U;
        for (std::uint32_t i = g_exclCResAcquireCount; i > minIdx; --i) {
            const JournalEntry& a = g_exclCResAcquires[i - 1U];
            if (a.frame != frame) break;
            if (a.kind == kind && a.obj == obj) {
                g_exclCResAcquires[i - 1U] = g_exclCResAcquires[g_exclCResAcquireCount - 1U];
                --g_exclCResAcquireCount;
                ::ReleaseSRWLockExclusive(&g_quarLock);
                return false;
            }
        }
    }

    if (g_releaseCount < kMaxReleases) {
        JournalEntry& e = g_releases[g_releaseCount++];
        e.obj            = obj;
        e.mgr            = mgr;
        e.frame          = frame;
        e.kind           = kind;
        e.releaseVariant = variant;
        e.reserved       = 0U;
        deferred         = true;
    } else {
        g_overflowed.store(true, std::memory_order_release);
    }
    ::ReleaseSRWLockExclusive(&g_quarLock);
    return deferred;
}

bool IsCompositeNDrawObjectSEH(const void* obj) noexcept {
    if (!obj || !g_exeBase) return false;
    bool res = false;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        const std::uintptr_t vft = *reinterpret_cast<const std::uintptr_t*>(obj);
        res = (vft == (g_exeBase + kRvaNDrawMaterialVft));
    })) {
        res = false;
    }
    LeaveBootSehProbe();
    return res;
}

bool IsLeafNDrawViewSEH(const void* obj) noexcept {
    if (!obj || !g_exeBase) return false;
    bool res = false;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        const std::uintptr_t vft = *reinterpret_cast<const std::uintptr_t*>(obj);
        res = (vft == (g_exeBase + kRvaNDrawRtvVft)) ||
              (vft == (g_exeBase + kRvaNDrawDsvVft));
    })) {
        res = false;
    }
    LeaveBootSehProbe();
    return res;
}

bool IsLiveTrackedObjectSEH(const void* obj, std::uint8_t kind) noexcept {
    if (!obj || !g_exeBase) return false;
    bool res = false;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(obj);
        if (kind == kResOutlineGlyph) {
            // POD glyph struct (0x68 B in Slot 0x21, no vftable); uint16_t mRefCount at +0x60.
            res = (reinterpret_cast<std::uintptr_t>(obj) >= 0x10000ULL) &&
                  (*reinterpret_cast<const std::uint16_t*>(bytes + 0x60U) > 0U);
        } else if (kind == kResDistFieldGlyph) {
            // POD glyph struct (0x48 B in Slot 0x21, no vftable); uint16_t mRefCount at +0x40.
            res = (reinterpret_cast<std::uintptr_t>(obj) >= 0x10000ULL) &&
                  (*reinterpret_cast<const std::uint16_t*>(bytes + 0x40U) > 0U);
        } else {
            const std::uintptr_t vft = *reinterpret_cast<const std::uintptr_t*>(obj);
            if (vft >= g_exeBase && vft < g_exeBase + 0x06000000ULL &&
                vft != g_exeBase + kRvaMtObjectVft) {
                if (kind == kResNDrawResource) {
                    res = (*reinterpret_cast<const std::int32_t*>(bytes + 0x48U) > 0);
                } else if (kind == kResNDrawBase) {
                    res = (*reinterpret_cast<const std::int32_t*>(bytes + 0x08U) > 0);
                } else if (kind == kResCResource) {
                    res = (*reinterpret_cast<const std::int32_t*>(bytes + 0x5CU) > 0);
                } else {
                    res = true;
                }
            }
        }
    })) {
        res = false;
    }
    LeaveBootSehProbe();
    return res;
}

// Before an `nDraw::Material` (`vft == exe+0x03518AC8`) drops its last reference (`refCount <= 1`),
// sanitize its `[mat + 0x458]` resource array (`count = *(uint8_t*)(mat + 0x447)`, stride `0x10`):
// for any entry with `(flags & 0xF) == 1 || 2` whose `child = *(void**)(entry + 8)` is already
// destroyed (`!IsLiveTrackedObjectSEH(child, kResNDrawResource)`, e.g. `MtObject::vft` after a
// post-T child was torn down on rollback while the pre-T Slot 0x12 Material stayed mutated),
// zero `*(void**)(entry + 8)` so `nDraw::Material::clearBuffer @ 0x14235E6E0` skips it cleanly.
void SanitizeMaterialBeforeReleaseSEH(void* obj) noexcept {
    if (!obj || !g_exeBase) return;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        const std::uintptr_t vft = *reinterpret_cast<const std::uintptr_t*>(obj);
        if (vft == (g_exeBase + kRvaNDrawMaterialVft)) {
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(obj);
            if (*reinterpret_cast<const std::int32_t*>(bytes + 0x48U) <= 1) {
                const std::uint32_t count = static_cast<std::uint32_t>(bytes[0x447U]);
                if (count > 0U) {
                    auto* entries = *reinterpret_cast<std::uint8_t* const*>(bytes + 0x458U);
                    if (reinterpret_cast<std::uintptr_t>(entries) >= 0x10000ULL) {
                        for (std::uint32_t i = 0U; i < count; ++i) {
                            std::uint8_t* entry = entries + static_cast<std::size_t>(i) * 0x10U;
                            const std::uint32_t kindBits = (*reinterpret_cast<const std::uint32_t*>(entry)) & 0xFU;
                            if (kindBits != 1U && kindBits != 2U) continue;
                            auto** childSlot = reinterpret_cast<void**>(entry + 8U);
                            void* child = *childSlot;
                            if (child != nullptr && !IsLiveTrackedObjectSEH(child, kResNDrawResource)) {
                                *childSlot = nullptr;
                            }
                        }
                    }
                }
            }
        }
    })) {
    }
    LeaveBootSehProbe();
}

// Belt-and-suspenders guard before an `nDraw::Texture` (`vft == exe+0x0351C870`) drops its last
// reference (`refCount <= 1`): verified against `nDraw::Texture::cleanup @ 0x14239D100`, which
// calls `[child]->vft[+0x28]` on `[tex+0xB0][0..+0xE8]`, `[tex+0xB8][0..+0xE8]`, `[tex+0xC0]`,
// `[tex+0xD0]`, and `[tex+0xA0]`. Null any already-destroyed (`!IsLiveTrackedObjectSEH`) entry
// so `nDraw::Texture::cleanup` skips it cleanly instead of jumping through `MtObject::vft[+0x28]`.
void SanitizeTextureBeforeReleaseSEH(void* obj) noexcept {
    if (!obj || !g_exeBase) return;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        const std::uintptr_t vft = *reinterpret_cast<const std::uintptr_t*>(obj);
        if (vft == (g_exeBase + kRvaNDrawTextureVft)) {
            auto* bytes = reinterpret_cast<std::uint8_t*>(obj);
            if (*reinterpret_cast<const std::int32_t*>(bytes + 0x48U) <= 1) {
                const std::uint32_t count = *reinterpret_cast<const std::uint32_t*>(bytes + 0xE8U);
                if (count > 0U && count <= 4096U) {
                    static constexpr std::size_t kArrOffsets[2] = { 0xB0U, 0xB8U };
                    for (std::size_t off : kArrOffsets) {
                        auto** arr = *reinterpret_cast<void***>(bytes + off);
                        if (reinterpret_cast<std::uintptr_t>(arr) >= 0x10000ULL) {
                            for (std::uint32_t i = 0U; i < count; ++i) {
                                void* child = arr[i];
                                if (child != nullptr && !IsLiveTrackedObjectSEH(child, kResNDrawResource)) {
                                    arr[i] = nullptr;
                                }
                            }
                        }
                    }
                }
                static constexpr std::size_t kSingleOffsets[3] = { 0xA0U, 0xC0U, 0xD0U };
                for (std::size_t off : kSingleOffsets) {
                    auto** childSlot = reinterpret_cast<void**>(bytes + off);
                    void* child = *childSlot;
                    if (child != nullptr && !IsLiveTrackedObjectSEH(child, kResNDrawResource)) {
                        *childSlot = nullptr;
                    }
                }
            }
        }
    })) {
    }
    LeaveBootSehProbe();
}

// Extract child `nDraw::Resource*` entries from an `nDraw::Material` BEFORE `orig_Release`
// when `refCount <= 1` during `Api_RollbackToEpoch` (eliminates TOCTOU UAF against
// `RenderDestroyThread` and supports the full `uint8_t` count up to 255 via `cap = 256`).
std::uint32_t CollectMaterialChildrenBeforeReleaseSEH(const void* obj, void** outChildren, std::uint32_t cap) noexcept {
    if (!obj || !g_exeBase || !outChildren || cap == 0U) return 0U;
    std::uint32_t outCnt = 0U;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        const std::uintptr_t vft = *reinterpret_cast<const std::uintptr_t*>(obj);
        if (vft == (g_exeBase + kRvaNDrawMaterialVft)) {
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(obj);
            if (*reinterpret_cast<const std::int32_t*>(bytes + 0x48U) <= 1) {
                const std::uint32_t count = static_cast<std::uint32_t>(bytes[0x447U]);
                if (count > 0U) {
                    const auto* entries = *reinterpret_cast<const std::uint8_t* const*>(bytes + 0x458U);
                    if (reinterpret_cast<std::uintptr_t>(entries) >= 0x10000ULL) {
                        for (std::uint32_t i = 0U; i < count && outCnt < cap; ++i) {
                            const std::uint8_t* entry = entries + static_cast<std::size_t>(i) * 0x10U;
                            const std::uint32_t kindBits = (*reinterpret_cast<const std::uint32_t*>(entry)) & 0xFU;
                            if (kindBits != 1U && kindBits != 2U) continue;
                            void* child = *reinterpret_cast<void* const*>(entry + 8U);
                            if (child != nullptr) {
                                outChildren[outCnt++] = child;
                            }
                        }
                    }
                }
            }
        }
    })) {
        outCnt = 0U;
    }
    LeaveBootSehProbe();
    return outCnt;
}

// During `Api_RollbackToEpoch` ONLY (when Phase 2 has already drained the DX11 GPU and waited
// for `RenderDestroyThread`), reset `[obj + 0x40]` to `-1` (the `nDraw::Resource::ctor` sentinel
// at `0x1424717E6`) when `refCount <= 1` so ALL `nDraw::Resource` subclasses destruct synchronously
// on the Main Thread instead of enqueuing onto `sMhRender::mDestroyQueue`, deterministically
// cancelling every transitive `nDraw::Resource`/`nDraw::Base` child entry in `g_execBatch[]`.
// NEVER call during `Api_EvictEpochsBefore` or `Api_ClearAllEpochs` (when GPU is live)!
void ForceSyncDestroyFenceSEH(void* obj) noexcept {
    if (!obj || !g_exeBase) return;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        auto* bytes = reinterpret_cast<std::uint8_t*>(obj);
        if (*reinterpret_cast<const std::int32_t*>(bytes + 0x48U) <= 1) {
            *reinterpret_cast<std::int64_t*>(bytes + 0x40U) = -1LL;
        }
    })) {
    }
    LeaveBootSehProbe();
}

// Check whether an `nDraw::Base` (`+0x08` refCount) about to destruct (`refCount <= 1`) uses
// `0x142553D80` (`cD3D11SRV`/`RTV` dtor, which inlines `lock xadd [rcx+8], -1` on `[this+0x18]`
// without calling `Detour_NDrawBaseRelease @ 0x142554F90`). Returns `[this+0x18]` so the caller
// can cancel its pending `kResNDrawBase` rollback entry and prevent an `ID3D11Resource` double-release!
void* GetInlinedBaseChildSEH(const void* obj) noexcept {
    if (!obj || !g_exeBase) return nullptr;
    void* res = nullptr;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(obj);
        if (*reinterpret_cast<const std::int32_t*>(bytes + 0x08U) <= 1) {
            const std::uintptr_t vft = *reinterpret_cast<const std::uintptr_t*>(obj);
            if (vft >= g_exeBase && vft < g_exeBase + 0x06000000ULL &&
                (vft == (g_exeBase + kRvaInlinedBaseVft) ||
                 *reinterpret_cast<const std::uintptr_t*>(vft) == (g_exeBase + kRvaInlinedBaseDtor))) {
                res = *reinterpret_cast<void* const*>(bytes + 0x18U);
            }
        }
    })) {
        res = nullptr;
    }
    LeaveBootSehProbe();
    return res;
}

// Called from Release detours when a parent destructor (e.g. `nDraw::Material::~Material`)
// fires a nested child `Release(obj)` during `Api_RollbackToEpoch`. Cancels ONE matching
// pending slot in `g_execBatch[g_rollbackBatchCurIdx + 1 .. g_rollbackBatchEnd)` (preferring
// an `AddRef` undo slot first, else a `Birth` slot) so the child is never double-released.
// Monotonic counter (never reset mid-recursion!) eliminates single-bool nesting clobbering (S4).
std::uint32_t g_nestedChildCancelCounter = 0U;

void CancelPendingRollbackEntry(void* obj, std::uint8_t kind) noexcept {
    if (!obj || !IsInQuarantineOp()) return;
    const std::uint8_t mode = g_batchExecMode.load(std::memory_order_acquire);
    if (mode == kBatchModeNone) return;
    ++g_nestedChildCancelCounter;

    if (mode == kBatchModeClearAll) {
        // ClearAllEpochs mode: cancel ONLY speculative excluded-slot orphan pins (`kExecTagExclOrphan`),
        // NEVER legitimate deferred game releases (`kExecTagNormal`), so parent dtors releasing child
        // rTextures/glyphs cannot double-decrement `mRefCount` while distinct deferred releases still run!
        if (g_execBatch) {
            const std::uint32_t start = g_rollbackBatchCurIdx + 1U;
            const std::uint32_t end   = g_rollbackBatchEnd;
            for (std::uint32_t i = start; i < end; ++i) {
                JournalEntry& e = g_execBatch[i];
                if (e.reserved == kExecTagExclOrphan && e.kind == kind && e.obj == obj) {
                    e.obj = nullptr;
                    return;
                }
            }
        }
        if ((kind == kResCResource || kind == kResOutlineGlyph || kind == kResDistFieldGlyph) &&
            g_exclCResOrphans) {
            ::AcquireSRWLockExclusive(&g_quarLock);
            for (std::uint32_t i = 0U; i < g_exclCResOrphanCount; ++i) {
                const JournalEntry& e = g_exclCResOrphans[i];
                if (e.obj == obj && e.kind == kind) {
                    RemoveOrphanHashLocked(obj, kind, i);
                    const std::uint32_t last = g_exclCResOrphanCount - 1U;
                    if (i != last) {
                        const JournalEntry moved = g_exclCResOrphans[last];
                        g_exclCResOrphans[i] = moved;
                        UpdateOrphanHashIdxLocked(moved.obj, moved.kind, last, i);
                    }
                    g_exclCResOrphans[last].obj = nullptr;
                    --g_exclCResOrphanCount;
                    break;
                }
            }
            ::ReleaseSRWLockExclusive(&g_quarLock);
        }
        return;
    }

    if (g_execBatch) {
        const std::uint32_t start = g_rollbackBatchCurIdx + 1U;
        const std::uint32_t end   = g_rollbackBatchEnd;
        if (start < end) {
            for (std::uint32_t i = start; i < end; ++i) {
                JournalEntry& e = g_execBatch[i];
                if ((e.reserved == kExecTagAddRefUndo || e.reserved == kExecTagExclOrphan) &&
                    e.kind == kind && e.obj == obj) {
                    e.obj = nullptr;
                    return;
                }
            }
            for (std::uint32_t i = start; i < end; ++i) {
                JournalEntry& e = g_execBatch[i];
                if (e.reserved == kExecTagNormal && e.kind == kind && e.obj == obj) {
                    e.obj = nullptr;
                    return;
                }
            }
        }
    }
    // If a Tier-0 cResource dtor releases a first-time orphaned excluded cResource/glyph inserted
    // during this rollback (no duplicate slot in g_execBatch), cancel that newly-inserted orphan
    // pin in O(1) swap-remove so Api_ClearAllEpochs never double-releases it!
    if ((kind == kResCResource || kind == kResOutlineGlyph || kind == kResDistFieldGlyph) &&
        g_exclCResOrphans && g_rollbackNewOrphanStart != kInvalidOrphanIdx) {
        ::AcquireSRWLockExclusive(&g_quarLock);
        for (std::uint32_t i = g_rollbackNewOrphanStart; i < g_exclCResOrphanCount; ++i) {
            const JournalEntry& e = g_exclCResOrphans[i];
            if (e.obj == obj && e.kind == kind) {
                RemoveOrphanHashLocked(obj, kind, i);
                const std::uint32_t last = g_exclCResOrphanCount - 1U;
                if (i != last) {
                    const JournalEntry moved = g_exclCResOrphans[last];
                    g_exclCResOrphans[i] = moved;
                    UpdateOrphanHashIdxLocked(moved.obj, moved.kind, last, i);
                }
                g_exclCResOrphans[last].obj = nullptr;
                --g_exclCResOrphanCount;
                break;
            }
        }
        ::ReleaseSRWLockExclusive(&g_quarLock);
    }
}

void ExecuteSingleRelease(const JournalEntry& e) noexcept {
    if (!e.obj) return;
    if (!IsLiveTrackedObjectSEH(e.obj, e.kind)) return;
    const bool inRollback = IsInQuarantineOp() &&
                            (g_batchExecMode.load(std::memory_order_acquire) == kBatchModeRollback);
    switch (e.kind) {
        case kResNDrawResource: {
            SanitizeMaterialBeforeReleaseSEH(e.obj);
            SanitizeTextureBeforeReleaseSEH(e.obj);
            void*         matChildren[256];
            std::uint32_t matChildCount = 0U;
            std::uint32_t cancelBefore  = 0U;
            if (inRollback) {
                matChildCount = CollectMaterialChildrenBeforeReleaseSEH(e.obj, matChildren, 256U);
                ForceSyncDestroyFenceSEH(e.obj);
                cancelBefore = g_nestedChildCancelCounter;
            }
            if (e.releaseVariant == 1U) {
                g_hkNDrawResReleaseB.Original<VoidPtr1Fn>()(e.obj);
            } else {
                g_hkNDrawResReleaseA.Original<VoidPtr1Fn>()(e.obj);
            }
            // Belt-and-suspenders: if a Material did not fire nested child releases synchronously,
            // cancel the pre-collected children without touching `e.obj` post-release (zero TOCTOU).
            if (inRollback && matChildCount > 0U && g_nestedChildCancelCounter == cancelBefore) {
                for (std::uint32_t i = 0U; i < matChildCount; ++i) {
                    CancelPendingRollbackEntry(matChildren[i], kResNDrawResource);
                }
            }
            break;
        }
        case kResNDrawBase: {
            if (inRollback) {
                void* underlying = GetInlinedBaseChildSEH(e.obj);
                if (underlying != nullptr) {
                    CancelPendingRollbackEntry(underlying, kResNDrawBase);
                }
            }
            g_hkNDrawBaseRelease.Original<VoidPtr1Fn>()(e.obj);
            break;
        }
        case kResCResource: {
            const std::int32_t streamRingFloor = (e.reserved == kExecTagExclOrphan) ? 2 : 1;
            if (ShouldSkipStreamRingTextureReleaseSEH(e.obj, streamRingFloor)) {
                break;
            }
            void* mgr = e.mgr ? e.mgr : GetLiveSMhResource();
            if (mgr) {
                g_hkCResRelease.Original<CResReleaseFn>()(mgr, e.obj);
            }
            break;
        }
        case kResOutlineGlyph: {
            if (e.mgr && g_hkOutlineFontRelease.IsInstalled()) {
                ScopedForceSideArenaGuard forceScope;
                g_hkOutlineFontRelease.Original<GlyphReleaseFn>()(e.mgr, e.obj);
            }
            break;
        }
        case kResDistFieldGlyph: {
            if (e.mgr && g_hkDistanceFieldRelease.IsInstalled()) {
                ScopedForceSideArenaGuard forceScope;
                g_hkDistanceFieldRelease.Original<GlyphReleaseFn>()(e.mgr, e.obj);
            }
            break;
        }
        default:
            break;
    }
}

void ExecuteBatchReleases(JournalEntry* batch, std::uint32_t count, BatchExecMode mode) noexcept {
    if (!batch || count == 0U) return;
    SetInQuarantineOp(true);
    if (mode != kBatchModeNone) {
        g_rollbackBatchEnd    = count;
        g_rollbackBatchCurIdx = 0U;
        g_batchExecMode.store(mode, std::memory_order_release);
    }
    for (std::uint32_t i = 0U; i < count; ++i) {
        if (mode != kBatchModeNone) {
            g_rollbackBatchCurIdx = i;
        }
        if (batch[i].obj != nullptr) {
            ExecuteSingleRelease(batch[i]);
        }
    }
    if (mode != kBatchModeNone) {
        g_batchExecMode.store(kBatchModeNone, std::memory_order_release);
        g_rollbackBatchCurIdx = 0U;
        g_rollbackBatchEnd    = 0U;
    }
    SetInQuarantineOp(false);
}

// ---- Mechanism 3 Detours ----

void* __fastcall Detour_NDrawResCtor(void* self) noexcept {
    void* r = g_hkNDrawResCtor.Original<NDrawResCtorFn>()(self);
    // Pillar 1: never record nDraw::Resource births inside cResource loading so Pass 2 never
    // tears down GPU textures/buffers owned by cached cResource instances!
    if (r && ShouldTrack() && !IsInResourceLoad()) {
        RecordBirth(r, nullptr, kResNDrawResource);
    }
    return r;
}

std::uint8_t __fastcall Detour_NDrawResAddRef(void* self) noexcept {
    // Symmetric same-frame Release -> AddRef cancellation:
    // Verified ABI of nDraw::Resource::addRef @ 0x1424718E0 returns uint8_t (1 on success, 0 if refCount < 0).
    // A deferred release kept the caller's live ref intact (refCount >= 1), so skipping orig_AddRef
    // and returning 1U preserves exact refcount and ABI return value with zero journal growth.
    if (self && ShouldTrack() && !IsInResourceLoad() &&
        TryCancelSameFrameRelease(self, kResNDrawResource)) {
        return 1U;
    }
    const std::uint8_t ok = g_hkNDrawResAddRef.Original<NDrawResAddRefFn>()(self);
    if (ok && self && ShouldTrack() && !IsInResourceLoad()) {
        RecordAddRef(self, nullptr, kResNDrawResource);
    }
    return ok;
}

void __fastcall Detour_NDrawResReleaseA(void* self) noexcept {
    const bool    inRollback = (self != nullptr) && IsInQuarantineOp() &&
                               (g_batchExecMode.load(std::memory_order_acquire) == kBatchModeRollback);
    void*         matChildren[256];
    std::uint32_t matChildCount = 0U;
    std::uint32_t cancelBefore  = 0U;
    if (inRollback) {
        CancelPendingRollbackEntry(self, kResNDrawResource);
    } else if (self && ShouldTrack() && DeferRelease(self, nullptr, kResNDrawResource, 0U)) {
        return;
    }
    if (self) {
        SanitizeMaterialBeforeReleaseSEH(self);
        SanitizeTextureBeforeReleaseSEH(self);
    }
    if (inRollback) {
        matChildCount = CollectMaterialChildrenBeforeReleaseSEH(self, matChildren, 256U);
        ForceSyncDestroyFenceSEH(self);
        cancelBefore = g_nestedChildCancelCounter;
    }
    g_hkNDrawResReleaseA.Original<VoidPtr1Fn>()(self);
    if (inRollback && matChildCount > 0U && g_nestedChildCancelCounter == cancelBefore) {
        for (std::uint32_t i = 0U; i < matChildCount; ++i) {
            CancelPendingRollbackEntry(matChildren[i], kResNDrawResource);
        }
    }
}

void __fastcall Detour_NDrawResReleaseB(void* self) noexcept {
    const bool    inRollback = (self != nullptr) && IsInQuarantineOp() &&
                               (g_batchExecMode.load(std::memory_order_acquire) == kBatchModeRollback);
    void*         matChildren[256];
    std::uint32_t matChildCount = 0U;
    std::uint32_t cancelBefore  = 0U;
    if (inRollback) {
        CancelPendingRollbackEntry(self, kResNDrawResource);
    } else if (self && ShouldTrack() && DeferRelease(self, nullptr, kResNDrawResource, 1U)) {
        return;
    }
    if (self) {
        SanitizeMaterialBeforeReleaseSEH(self);
        SanitizeTextureBeforeReleaseSEH(self);
    }
    if (inRollback) {
        matChildCount = CollectMaterialChildrenBeforeReleaseSEH(self, matChildren, 256U);
        ForceSyncDestroyFenceSEH(self);
        cancelBefore = g_nestedChildCancelCounter;
    }
    g_hkNDrawResReleaseB.Original<VoidPtr1Fn>()(self);
    if (inRollback && matChildCount > 0U && g_nestedChildCancelCounter == cancelBefore) {
        for (std::uint32_t i = 0U; i < matChildCount; ++i) {
            CancelPendingRollbackEntry(matChildren[i], kResNDrawResource);
        }
    }
}

void* __fastcall Detour_NDrawBaseInit(void* self) noexcept {
    void* r = g_hkNDrawBaseInit.Original<NDrawBaseInitFn>()(self);
    // Pillar 1: protect cD3D11Texture2D/SRV/Buffer created inside cResource loading from Pass 2 teardown!
    if (r && ShouldTrack() && !IsInResourceLoad()) {
        RecordBirth(r, nullptr, kResNDrawBase);
    }
    return r;
}

void __fastcall Detour_NDrawBaseAddRef(void* self) noexcept {
    // Verified ABI of nDraw::Base::addRef @ 0x142553FE0 (`lock inc dword ptr [rcx+8]; ret`) returns void.
    if (self && ShouldTrack() && !IsInResourceLoad() &&
        TryCancelSameFrameRelease(self, kResNDrawBase)) {
        return;
    }
    g_hkNDrawBaseAddRef.Original<VoidPtr1Fn>()(self);
    if (self && ShouldTrack() && !IsInResourceLoad()) {
        RecordAddRef(self, nullptr, kResNDrawBase);
    }
}

void __fastcall Detour_NDrawBaseRelease(void* self) noexcept {
    if (!self) return;
    if (IsInQuarantineOp() && g_batchExecMode.load(std::memory_order_acquire) == kBatchModeRollback) {
        CancelPendingRollbackEntry(self, kResNDrawBase);
        void* underlying = GetInlinedBaseChildSEH(self);
        if (underlying != nullptr) {
            CancelPendingRollbackEntry(underlying, kResNDrawBase);
        }
    } else if (ShouldTrack() && DeferRelease(self, nullptr, kResNDrawBase, 0U)) {
        return;
    }
    g_hkNDrawBaseRelease.Original<VoidPtr1Fn>()(self);
}

void* __fastcall Detour_CResCtor(void* self) noexcept {
    void* r = g_hkCResCtor.Original<CResCtorFn>()(self);
    if (r && ShouldTrack()) {
        // Preserve the FIRST fresh cResource constructed inside a loadResource/FUN_1422225b0
        // scope so a direct sub-cResource ctor inside load()/postLoad() cannot overwrite it.
        if (GetTlsLastCResBirth() == nullptr) {
            SetTlsLastCResBirth(r);
        }
        // Only record direct cResource construction outside loadResource/FUN_1422225b0/ReloadFile;
        // loads are recorded once on non-null return at depth 0 (preventing failed-load/nested duplicates).
        if (!IsInResourceLoad()) {
            if (IsExcludedObjectSEH(r)) {
                RecordExclAcquire(r, GetLiveSMhResource(), kResCResource);
            } else {
                RecordBirth(r, GetLiveSMhResource(), kResCResource);
            }
        }
    }
    return r;
}

void __fastcall Detour_CResAddRef(void* mgr, void* res) noexcept {
    // Verified ABI of sMhResource::addRef @ 0x142222330 returns void.
    // Both watched and excluded cResource releases defer into `g_releases[]` (kind == kResCResource),
    // so same-frame cancellation cleanly balances both without appending to g_addRefs or g_exclCResAcquires!
    if (res && ShouldTrack() && !IsInResourceLoad() &&
        TryCancelSameFrameRelease(res, kResCResource)) {
        return;
    }
    g_hkCResAddRef.Original<CResAddRefFn>()(mgr, res);
    // Skip internal addRefs during cResource loading (e.g. mip-streaming ring 0x142225B50,
    // which is balanced directly by StreamLoop in ScopedSideArena).
    if (res && ShouldTrack() && !IsInResourceLoad()) {
        if (IsExcludedObjectSEH(res)) {
            RecordExclAcquire(res, mgr, kResCResource);
        } else {
            RecordAddRef(res, mgr, kResCResource);
        }
    }
}

void* __fastcall Detour_CResLoadResource(void* mgr, void* dti, const char* path, std::uint32_t flags) noexcept {
    const bool alreadyInLoad = IsInResourceLoad();
    ScopedResourceLoadGuard resLoadGuard;

    if (alreadyInLoad || !ShouldTrack()) {
        return g_hkCResLoadResource.Original<CResLoadResFn>()(mgr, dti, path, flags);
    }

    void* prevBirth = GetTlsLastCResBirth();
    SetTlsLastCResBirth(nullptr);

    void* res = g_hkCResLoadResource.Original<CResLoadResFn>()(mgr, dti, path, flags);

    void* newBirth = GetTlsLastCResBirth();
    SetTlsLastCResBirth(prevBirth);

    if (res != nullptr) {
        void* relMgr = mgr ? mgr : GetLiveSMhResource();
        if (res != newBirth && relMgr != nullptr && g_hkCResRelease.IsInstalled() &&
            TryCancelSameFrameRelease(res, kResCResource)) {
            // Symmetric same-frame Release -> LoadResource cache-hit cancellation:
            // orig_LoadResource already incremented [res+0x5C] (+1) while the deferred release
            // skipped -1; cancelling the deferred release and running orig_Release drops refCount
            // cleanly from >=2 back to >=1 with zero journal growth.
            g_hkCResRelease.Original<CResReleaseFn>()(relMgr, res);
        } else if (IsExcludedObjectSEH(res)) {
            // Pillar 1 monotonic cache: NEVER destroy excluded-slot cResources on rollback;
            // track the sim caller's +1 ref so rollback orphans it for zero-leak ClearAllEpochs cleanup!
            RecordExclAcquire(res, mgr, kResCResource);
        } else if (res == newBirth) {
            RecordBirth(res, mgr, kResCResource);
        } else {
            // Watched-slot cache hit -> loadResource incremented [res+0x5C]
            RecordAddRef(res, mgr, kResCResource);
        }
    }
    return res;
}

void* __fastcall Detour_CResFun2225b0(void* mgr, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4, std::uint32_t a5) noexcept {
    const bool alreadyInLoad = IsInResourceLoad();
    ScopedResourceLoadGuard resLoadGuard;

    if (alreadyInLoad || !ShouldTrack()) {
        return g_hkCResFun2225b0.Original<CResFun2225b0Fn>()(mgr, a2, a3, a4, a5);
    }

    void* prevBirth = GetTlsLastCResBirth();
    SetTlsLastCResBirth(nullptr);

    void* res = g_hkCResFun2225b0.Original<CResFun2225b0Fn>()(mgr, a2, a3, a4, a5);

    void* newBirth = GetTlsLastCResBirth();
    SetTlsLastCResBirth(prevBirth);

    if (res != nullptr) {
        void* relMgr = mgr ? mgr : GetLiveSMhResource();
        if (res != newBirth && relMgr != nullptr && g_hkCResRelease.IsInstalled() &&
            TryCancelSameFrameRelease(res, kResCResource)) {
            g_hkCResRelease.Original<CResReleaseFn>()(relMgr, res);
        } else if (IsExcludedObjectSEH(res)) {
            RecordExclAcquire(res, mgr, kResCResource);
        } else if (res == newBirth) {
            RecordBirth(res, mgr, kResCResource);
        } else {
            RecordAddRef(res, mgr, kResCResource);
        }
    }
    return res;
}

void __fastcall Detour_CResRelease(void* mgr, void* res) noexcept {
    const auto retAddr = reinterpret_cast<std::uintptr_t>(__builtin_return_address(0))  /* BTD 移植：MSVC 的 _ReturnAddress */;
    if (res && IsInQuarantineOp() && g_batchExecMode.load(std::memory_order_acquire) != kBatchModeNone) {
        CancelPendingRollbackEntry(res, kResCResource);
    } else if (res && IsCResStreamRingEvictRet(retAddr)) {
        // FUN_1422211c0 (0x1422212CE -> ret 0x1422212D3): StreamRing eviction release when
        // mRefCount == 1 (already removed from StreamRing by MonitorThread). Never defer into
        // g_releases[]; run inside ScopedSideArenaGuard so rTexture::~rTexture also releases
        // its owned [rTexture+0xA8] nDraw::Texture synchronously without journaling!
        ScopedSideArenaGuard sideScope;
        g_hkCResRelease.Original<CResReleaseFn>()(mgr, res);
        return;
    } else if (res && ShouldTrack() && !IsCResFailedLoadCleanupRet(retAddr) &&
               DeferRelease(res, mgr, kResCResource, 0U)) {
        return;
    }
    g_hkCResRelease.Original<CResReleaseFn>()(mgr, res);
}

// Pillar 3 monotonic excluded glyph cache quarantine (OutlineFontManager + DistanceFieldManager):
// Check ShouldTrack() BEFORE entering ScopedForceSideArena so tracked Main-Thread GUI glyph
// acquires (isTemporary == 0 -> mRefCount++) and releases (mRefCount--) are conserved across
// rollbacks while worker-thread / update-eviction internal pairs run immediately!
// Same-frame Release -> Request cancellation: orig_Request already incremented mRefCount (+1)
// while the same-frame deferred release had skipped -1; cancelling the deferred release and
// executing orig_Release immediately balances mRefCount cleanly (from >=2 back to >=1) with
// zero journal growth in both g_releases[] and g_exclCResAcquires[] (S4).
void* __fastcall Detour_OutlineFontRequest(void* self, void* font, std::uint32_t a3, std::uint32_t a4,
                                           std::uint32_t a5, std::uint32_t a6, float a7,
                                           std::uint8_t a8, std::uint8_t a9) noexcept {
    const bool track = ShouldTrack() && (a9 == 0U);
    ScopedForceSideArenaGuard forceScope;
    void* glyph = g_hkOutlineFontRequest.Original<OutlineFontReqFn>()(self, font, a3, a4, a5, a6, a7, a8, a9);
    if (track && glyph != nullptr) {
        if (g_hkOutlineFontRelease.IsInstalled() && TryCancelSameFrameRelease(glyph, kResOutlineGlyph)) {
            g_hkOutlineFontRelease.Original<GlyphReleaseFn>()(self, glyph);
        } else {
            RecordExclAcquire(glyph, self, kResOutlineGlyph);
        }
    }
    return glyph;
}

void __fastcall Detour_OutlineFontRelease(void* mgr, void* glyph) noexcept {
    if (glyph && IsInQuarantineOp() && g_batchExecMode.load(std::memory_order_acquire) != kBatchModeNone) {
        CancelPendingRollbackEntry(glyph, kResOutlineGlyph);
    } else if (mgr && glyph && ShouldTrack() && DeferRelease(glyph, mgr, kResOutlineGlyph, 0U)) {
        return;
    }
    ScopedForceSideArenaGuard forceScope;
    g_hkOutlineFontRelease.Original<GlyphReleaseFn>()(mgr, glyph);
}

void* __fastcall Detour_DistanceFieldRequest(void* self, std::uint64_t a2, void* a3,
                                             std::uint8_t a4, std::uint8_t a5) noexcept {
    const bool track = ShouldTrack() && (a5 == 0U);
    ScopedForceSideArenaGuard forceScope;
    void* glyph = g_hkDistanceFieldRequest.Original<DistFieldReqFn>()(self, a2, a3, a4, a5);
    if (track && glyph != nullptr) {
        if (g_hkDistanceFieldRelease.IsInstalled() && TryCancelSameFrameRelease(glyph, kResDistFieldGlyph)) {
            g_hkDistanceFieldRelease.Original<GlyphReleaseFn>()(self, glyph);
        } else {
            RecordExclAcquire(glyph, self, kResDistFieldGlyph);
        }
    }
    return glyph;
}

void __fastcall Detour_DistanceFieldRelease(void* mgr, void* glyph) noexcept {
    if (glyph && IsInQuarantineOp() && g_batchExecMode.load(std::memory_order_acquire) != kBatchModeNone) {
        CancelPendingRollbackEntry(glyph, kResDistFieldGlyph);
    } else if (mgr && glyph && ShouldTrack() && DeferRelease(glyph, mgr, kResDistFieldGlyph, 0U)) {
        return;
    }
    ScopedForceSideArenaGuard forceScope;
    g_hkDistanceFieldRelease.Original<GlyphReleaseFn>()(mgr, glyph);
}

// Strict 5-tier ownership classifier for stratified owner-before-child rollback:
//   Tier 0: kResCResource (owns nDraw::Material / Texture / Buffer) — Births FIFO
//   Tier 1: nDraw::Material (composite owner of nDraw::Resource children) — Births FIFO
//   Tier 2: non-view kResNDrawResource (Texture / SubTexture / Buffer; owns leaf RTV/DSV & nDraw::Base) — Births FIFO
//   Tier 3: leaf views (nDraw::RenderTargetView / DepthStencilView; pure leaves owning only nDraw::Base) — Births FIFO
//   Tier 4: kResNDrawBase (cD3D11Texture2D -> wrapper SRV/RTV/Buffer) — Births LIFO
//   (Tier 5: deduplicated excess excluded-resource/glyph acquires appended after Tiers 0..4)
std::uint16_t ClassifyRollbackTier(const JournalEntry& e) noexcept {
    if (e.kind == kResCResource) return 0U;
    if (e.kind == kResNDrawResource) {
        if (IsCompositeNDrawObjectSEH(e.obj)) return 1U;
        if (IsLeafNDrawViewSEH(e.obj)) return 3U;
        return 2U;
    }
    return 4U;
}

// 4-tier eviction/clear classifier (composite owners + glyphs, non-view nDraw::Resource, leaf RTV/DSV, nDraw::Base)
std::uint16_t ClassifyEvictTier(const JournalEntry& e) noexcept {
    if (e.kind == kResCResource ||
        e.kind == kResOutlineGlyph ||
        e.kind == kResDistFieldGlyph ||
        (e.kind == kResNDrawResource && IsCompositeNDrawObjectSEH(e.obj))) {
        return 0U;
    }
    if (e.kind == kResNDrawResource) {
        return IsLeafNDrawViewSEH(e.obj) ? 2U : 1U;
    }
    return 3U;
}

} // namespace

bool InstallQuarantineHooks(std::uintptr_t exeBase,
                            std::uint32_t& ioHooksMask,
                            char*          errBuf,
                            std::size_t    errCap) noexcept {
    g_exeBase = exeBase;

    const std::size_t totalEntries = static_cast<std::size_t>(kMaxBirths) +
                                     static_cast<std::size_t>(kMaxAddRefs) +
                                     static_cast<std::size_t>(kMaxReleases) +
                                     static_cast<std::size_t>(kMaxExclCResAcq) +
                                     static_cast<std::size_t>(kMaxExclCResOrphans) +
                                     static_cast<std::size_t>(kMaxExecBatch);
    auto* slab = static_cast<JournalEntry*>(
        ::VirtualAlloc(nullptr, totalEntries * sizeof(JournalEntry), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!slab) {
        if (errBuf && errCap > 0U) {
            const char* m = "quarantine journal VirtualAlloc failed";
            std::size_t i = 0U;
            for (; i + 1U < errCap && m[i]; ++i) errBuf[i] = m[i];
            errBuf[i] = '\0';
        }
        return false;
    }
    g_births           = slab;
    g_addRefs          = g_births           + kMaxBirths;
    g_releases         = g_addRefs          + kMaxAddRefs;
    g_exclCResAcquires = g_releases         + kMaxReleases;
    g_exclCResOrphans  = g_exclCResAcquires + kMaxExclCResAcq;
    g_execBatch        = g_exclCResOrphans  + kMaxExclCResOrphans;

    struct HookBind {
        addr::BootHookId id;
        BootDetour*      detour;
        AnyFn            fn;
    };

    const HookBind binds[] = {
        { addr::kBhNDrawResCtor,        &g_hkNDrawResCtor,     &Detour_NDrawResCtor     },
        { addr::kBhNDrawResAddRef,      &g_hkNDrawResAddRef,   &Detour_NDrawResAddRef   },
        { addr::kBhNDrawResReleaseA,    &g_hkNDrawResReleaseA, &Detour_NDrawResReleaseA },
        { addr::kBhNDrawResReleaseB,    &g_hkNDrawResReleaseB, &Detour_NDrawResReleaseB },
        { addr::kBhNDrawBaseInit,       &g_hkNDrawBaseInit,    &Detour_NDrawBaseInit    },
        { addr::kBhNDrawBaseAddRef,     &g_hkNDrawBaseAddRef,  &Detour_NDrawBaseAddRef  },
        { addr::kBhNDrawBaseRelease,    &g_hkNDrawBaseRelease, &Detour_NDrawBaseRelease },
        { addr::kBhCResourceCtor,       &g_hkCResCtor,         &Detour_CResCtor         },
        { addr::kBhCResourceAddRef,     &g_hkCResAddRef,       &Detour_CResAddRef       },
        { addr::kBhCResourceLoadResource,&g_hkCResLoadResource,&Detour_CResLoadResource },
        { addr::kBhCResourceFun2225b0,  &g_hkCResFun2225b0,        &Detour_CResFun2225b0      },
        { addr::kBhCResourceRelease,    &g_hkCResRelease,          &Detour_CResRelease        },
        { addr::kBhOutlineFontRequest,  &g_hkOutlineFontRequest,   &Detour_OutlineFontRequest },
        { addr::kBhOutlineFontRelease,  &g_hkOutlineFontRelease,   &Detour_OutlineFontRelease },
        { addr::kBhDistanceFieldRequest,&g_hkDistanceFieldRequest, &Detour_DistanceFieldRequest },
        { addr::kBhDistanceFieldRelease,&g_hkDistanceFieldRelease, &Detour_DistanceFieldRelease }
    };

    for (const auto& b : binds) {
        const auto& spec = addr::kBootHookSpecs[b.id];
        if (!b.detour->Install(exeBase + spec.rva, spec.prologue, spec.patchLen, b.fn, errBuf, errCap)) {
            return false;
        }
        if (b.id < 32U) {
            ioHooksMask |= (1U << static_cast<std::uint32_t>(b.id));
        } else {
            ioHooksMask |= (1U << 31U); // High bit indicates upper Mechanism 3 hooks installed
        }
    }
    return true;
}

void DisarmQuarantineForD3D12() noexcept {
    g_rewindArmed.store(false, std::memory_order_release);
    Api_ClearAllEpochs();
}

bool __fastcall Api_SetRewindArmed(bool armed, std::uint32_t curFrame) noexcept {
    if (IsD3D12Detected() || !g_births) {
        g_rewindArmed.store(false, std::memory_order_release);
        return false;
    }
    if (!armed) {
        g_curFrame.store(curFrame, std::memory_order_release);
        g_rewindArmed.store(false, std::memory_order_release);
        Api_ClearAllEpochs();
        return true;
    }
    // Overflow hygiene (S4): on fresh arm OR recovery from prior journal/chunk overflow,
    // cleanly flush stale/corrupted journals & VM quarantine before clearing overflow flags!
    // Idempotent re-arm while already cleanly armed preserves live keyframe epochs.
    const bool wasArmed = g_rewindArmed.load(std::memory_order_acquire);
    if (!wasArmed || g_overflowed.load(std::memory_order_acquire) || IsChunkTableOverflowed()) {
        g_rewindArmed.store(false, std::memory_order_release);
        Api_ClearAllEpochs();
    }
    g_curFrame.store(curFrame, std::memory_order_release);
    g_rewindArmed.store(true, std::memory_order_release);
    return true;
}

void __fastcall Api_OnFrameAdvance(std::uint32_t curFrame) noexcept {
    g_curFrame.store(curFrame, std::memory_order_release);
}

bool __fastcall Api_RollbackToEpoch(std::uint32_t targetFrame) noexcept {
    if (!g_births || !g_execBatch) return false;

    std::uint32_t batchCount = 0U;

    ::AcquireSRWLockExclusive(&g_quarLock);

    // Atomic fail-closed pre-check: ZERO journal mutation, ZERO object destruction, ZERO VM release
    // if any quarantine ring or VM chunk table already overflowed before entering rollback!
    if (g_overflowed.load(std::memory_order_acquire) || IsChunkTableOverflowed()) {
        ::ReleaseSRWLockExclusive(&g_quarLock);
        return false;
    }

    // Note on epoch boundary (matches `CommitCaptureEpoch(capturedFrame)` -> `g_curFrame = capturedFrame + 1U`):
    //   - Events during frame `T - 1` (BEFORE `CaptureKF(T)`) are stamped `epoch == T` (`<= T`).
    //   - Events during frame `T` (AFTER `CaptureKF(T)`) are stamped `epoch == T + 1` (`> T`).
    // Therefore: pre-`KF(T)` is `frame <= T`, and post-`KF(T)` is `frame > T`!
    //
    // Stratified Owner-Before-Child Destruction Order (Pillar C / S4):
    //   - Tier 0: `kResCResource` — Births (FIFO), then AddRef undos (LIFO)
    //   - Tier 1: `nDraw::Material` — Births (FIFO), then AddRef undos (LIFO)
    //   - Tier 2: non-view `kResNDrawResource` (`Texture`/`SubTexture`/`ShaderBuffer`/etc.) —
    //             ALL Births (FIFO) + AddRef undos (LIFO) complete BEFORE any leaf RTV/DSV is released!
    //   - Tier 3: leaf views (`nDraw::RenderTargetView` / `DepthStencilView`) —
    //             Births (FIFO), then AddRef undos (LIFO)
    //   - Tier 4: `kResNDrawBase` (`cD3D11Texture2D`/`SRV`/`RTV`/`Buffer`) —
    //             Births (LIFO: wrapper views before underlying texture), then AddRef undos (LIFO)
    //   - Tier 5: Deduplicated excess excluded-resource/glyph acquires (`reserved=1U`) for objects ALREADY
    //             pinned (+1 ref) in `g_exclCResOrphans`, releasing only the duplicate ref (mRefCount >= 2 -> >= 1)
    //             while preserving Pillar 1/3 monotonic liveness & preventing orphan/uint16 refcount overflow!
    //   - Because Tiers 0..5 are laid out sequentially in `g_execBatch[0..batchCount)`, `CancelPendingRollbackEntry`
    //     scans `g_execBatch[g_rollbackBatchCurIdx + 1 .. g_rollbackBatchEnd)` across ALL remaining tiers,
    //     plus newly inserted orphans in `g_exclCResOrphans[g_rollbackNewOrphanStart .. g_exclCResOrphanCount)`.

    // 0. Atomic capacity pre-check & deduplication for new excluded-slot orphans BEFORE mutating
    //    any other journal ring. If `g_exclCResOrphans` lacks capacity for all unique new post-target
    //    orphans, revert the speculative insertions cleanly, set `g_overflowed`, and return `false`
    //    with ZERO live-state destruction!
    const std::uint32_t origOrphanCount = g_exclCResOrphanCount;
    if (g_exclCResAcquires && g_exclCResOrphans) {
        for (std::uint32_t i = 0U; i < g_exclCResAcquireCount; ++i) {
            JournalEntry& e = g_exclCResAcquires[i];
            if (!e.obj || e.frame <= targetFrame) {
                e.reserved = 0U;
            } else if (HasOrphanLocked(e.obj, e.kind)) {
                e.reserved = 2U; // Duplicate orphan acquire -> emit to Tier 5 g_execBatch
            } else if (g_exclCResOrphanCount < kMaxExclCResOrphans) {
                const std::uint32_t idx = g_exclCResOrphanCount++;
                g_exclCResOrphans[idx]          = e;
                g_exclCResOrphans[idx].reserved = 0U;
                InsertOrphanHashLocked(e.obj, e.kind, idx);
                e.reserved = 1U; // Newly inserted orphan pin (in [origOrphanCount .. g_exclCResOrphanCount))
            } else {
                // Insufficient orphan capacity -> roll back speculative orphan inserts atomically!
                g_exclCResOrphanCount = origOrphanCount;
                RebuildOrphanHashLocked();
                for (std::uint32_t j = 0U; j <= i; ++j) {
                    g_exclCResAcquires[j].reserved = 0U;
                }
                g_overflowed.store(true, std::memory_order_release);
                ::ReleaseSRWLockExclusive(&g_quarLock);
                return false;
            }
        }
    }

    // 1. Discard deferred releases with frame > targetFrame (keep <= targetFrame for ring eviction)
    {
        std::uint32_t writeIdx = 0U;
        for (std::uint32_t i = 0U; i < g_releaseCount; ++i) {
            if (g_releases[i].frame <= targetFrame) {
                if (writeIdx != i) g_releases[writeIdx] = g_releases[i];
                ++writeIdx;
            }
        }
        g_releaseCount = writeIdx;
    }

    // 2. Pre-classify post-targetFrame births & addRefs into Tiers 0..4 (caching tier in unused `reserved`)
    for (std::uint32_t i = 0U; i < g_birthCount; ++i) {
        if (g_births[i].frame > targetFrame) {
            g_births[i].reserved = ClassifyRollbackTier(g_births[i]);
        }
    }
    for (std::uint32_t i = 0U; i < g_addRefCount; ++i) {
        if (g_addRefs[i].obj != nullptr && g_addRefs[i].frame > targetFrame) {
            g_addRefs[i].reserved = ClassifyRollbackTier(g_addRefs[i]);
        }
    }

    // 3. Emit Tiers 0..4 strictly in owner-before-child order:
    //    - Tiers 0..3 (`cResource`, `nDraw::Material`, non-view `nDraw::Resource`, leaf RTV/DSV):
    //      Births FIFO, then AddRef undos LIFO.
    //    - Tier 4 (`nDraw::Base`): Births LIFO (`cD3D11SRV`/`RTV` wrapper born after underlying
    //      `cD3D11Texture2D`), then AddRef undos LIFO.
    //    Note: `kMaxExecBatch == kMaxBirths + kMaxAddRefs + kMaxExclCResAcq`, so batch overflow is
    //    structurally impossible!
    for (std::uint16_t tier = 0U; tier < 5U; ++tier) {
        if (tier < 4U) {
            for (std::uint32_t i = 0U; i < g_birthCount; ++i) {
                const JournalEntry& e = g_births[i];
                if (e.frame <= targetFrame || e.reserved != tier) continue;
                JournalEntry copy = e;
                copy.reserved = 0U; // Birth
                g_execBatch[batchCount++] = copy;
            }
        } else {
            for (std::uint32_t i = g_birthCount; i > 0U; --i) {
                const JournalEntry& e = g_births[i - 1U];
                if (e.frame <= targetFrame || e.reserved != tier) continue;
                JournalEntry copy = e;
                copy.reserved = 0U; // Birth
                g_execBatch[batchCount++] = copy;
            }
        }
        for (std::uint32_t i = g_addRefCount; i > 0U; --i) {
            const JournalEntry& e = g_addRefs[i - 1U];
            if (!e.obj || e.frame <= targetFrame || e.reserved != tier) continue;
            JournalEntry copy = e;
            copy.reserved = 1U; // AddRef undo
            g_execBatch[batchCount++] = copy;
        }
    }

    // Compact surviving <= targetFrame births & addRefs
    {
        std::uint32_t writeIdx = 0U;
        for (std::uint32_t i = 0U; i < g_birthCount; ++i) {
            if (g_births[i].frame <= targetFrame) {
                if (writeIdx != i) g_births[writeIdx] = g_births[i];
                ++writeIdx;
            }
        }
        g_birthCount = writeIdx;
    }
    {
        std::uint32_t writeIdx = 0U;
        for (std::uint32_t i = 0U; i < g_addRefCount; ++i) {
            if (g_addRefs[i].obj != nullptr && g_addRefs[i].frame <= targetFrame) {
                if (writeIdx != i) g_addRefs[writeIdx] = g_addRefs[i];
                ++writeIdx;
            }
        }
        g_addRefCount = writeIdx;
    }

    // 4. Emit duplicate post-target excluded-slot acquires into Tier 5 & compact surviving acquires
    if (g_exclCResAcquires && g_exclCResOrphans) {
        std::uint32_t writeIdx = 0U;
        for (std::uint32_t i = 0U; i < g_exclCResAcquireCount; ++i) {
            JournalEntry e = g_exclCResAcquires[i];
            if (e.frame <= targetFrame) {
                e.reserved = 0U;
                if (writeIdx != i) g_exclCResAcquires[writeIdx] = e;
                ++writeIdx;
            } else if (e.reserved == 2U) {
                JournalEntry copy = e;
                copy.reserved = kExecTagExclOrphan; // Speculative Tier-5 orphan release (cancellable + StreamRing floor=2)
                g_execBatch[batchCount++] = copy;
            }
        }
        g_exclCResAcquireCount = writeIdx;
    }

    g_rollbackNewOrphanStart = origOrphanCount;
    g_curFrame.store(targetFrame + 1U, std::memory_order_release);
    ::ReleaseSRWLockExclusive(&g_quarLock);

    // Execute outside lock with transitive child-release & first-time orphan cancellation enabled!
    ExecuteBatchReleases(g_execBatch, batchCount, kBatchModeRollback);
    g_rollbackNewOrphanStart = kInvalidOrphanIdx;

    // Un-quarantine sim VM chunks freed after `targetFrame` (keeping their VAs mapped for Mirror restore!)
    // and release/zombify sim VM chunks newly born after `targetFrame` (zero VM leak!).
    RollbackVmChunksToEpoch(targetFrame);
    return true;
}

std::uint32_t __fastcall Api_EvictEpochsBefore(std::uint32_t oldestFrame) noexcept {
    if (!g_births || !g_execBatch) return 0U;
    std::uint32_t totalExec = 0U;

    // 1. Drop permanently committed births, addRefs, and excluded acquires (frame <= oldestFrame)
    ::AcquireSRWLockExclusive(&g_quarLock);
    {
        std::uint32_t writeIdx = 0U;
        for (std::uint32_t i = 0U; i < g_birthCount; ++i) {
            if (g_births[i].frame > oldestFrame) {
                if (writeIdx != i) g_births[writeIdx] = g_births[i];
                ++writeIdx;
            }
        }
        g_birthCount = writeIdx;
    }
    {
        std::uint32_t writeIdx = 0U;
        for (std::uint32_t i = 0U; i < g_addRefCount; ++i) {
            if (g_addRefs[i].obj != nullptr && g_addRefs[i].frame > oldestFrame) {
                if (writeIdx != i) g_addRefs[writeIdx] = g_addRefs[i];
                ++writeIdx;
            }
        }
        g_addRefCount = writeIdx;
    }
    if (g_exclCResAcquires) {
        std::uint32_t writeIdx = 0U;
        for (std::uint32_t i = 0U; i < g_exclCResAcquireCount; ++i) {
            if (g_exclCResAcquires[i].frame > oldestFrame) {
                if (writeIdx != i) g_exclCResAcquires[writeIdx] = g_exclCResAcquires[i];
                ++writeIdx;
            }
        }
        g_exclCResAcquireCount = writeIdx;
    }
    ::ReleaseSRWLockExclusive(&g_quarLock);

    // 2. Drain ALL deferred releases with frame <= oldestFrame in batches of kMaxExecBatch (never drop!)
    for (;;) {
        std::uint32_t execCount   = 0U;
        bool          morePending = false;

        ::AcquireSRWLockExclusive(&g_quarLock);
        for (std::uint32_t i = 0U; i < g_releaseCount; ++i) {
            if (g_releases[i].obj != nullptr && g_releases[i].frame <= oldestFrame) {
                g_releases[i].reserved = ClassifyEvictTier(g_releases[i]);
            }
        }
        for (std::uint16_t tier = 0U; tier < 4U; ++tier) {
            for (std::uint32_t i = 0U; i < g_releaseCount; ++i) {
                JournalEntry& e = g_releases[i];
                if (!e.obj || e.frame > oldestFrame || e.reserved != tier) continue;
                if (execCount < kMaxExecBatch) {
                    JournalEntry copy = e;
                    copy.reserved = 0U;
                    g_execBatch[execCount++] = copy;
                    e.obj = nullptr;
                } else {
                    morePending = true;
                }
            }
        }
        std::uint32_t writeIdx = 0U;
        for (std::uint32_t i = 0U; i < g_releaseCount; ++i) {
            if (g_releases[i].obj != nullptr) {
                g_releases[i].reserved = 0U;
                if (writeIdx != i) g_releases[writeIdx] = g_releases[i];
                ++writeIdx;
            }
        }
        g_releaseCount = writeIdx;
        ::ReleaseSRWLockExclusive(&g_quarLock);

        if (execCount == 0U) break;
        ExecuteBatchReleases(g_execBatch, execCount, kBatchModeNone);
        totalExec += execCount;
        if (!morePending) break;
    }

    (void)EvictVmChunksBefore(oldestFrame);
    return totalExec;
}

void __fastcall Api_ClearAllEpochs() noexcept {
    if (!g_births || !g_execBatch) return;

    // 1. Clear non-release journals once
    ::AcquireSRWLockExclusive(&g_quarLock);
    g_birthCount           = 0U;
    g_addRefCount          = 0U;
    g_exclCResAcquireCount = 0U;
    ::ReleaseSRWLockExclusive(&g_quarLock);

    // 2. Loop in batches of kMaxExecBatch until BOTH g_releases[] and g_exclCResOrphans[] are 100% drained!
    for (;;) {
        std::uint32_t execCount  = 0U;
        bool          allDrained = false;

        ::AcquireSRWLockExclusive(&g_quarLock);
        for (std::uint32_t i = 0U; i < g_releaseCount; ++i) {
            if (g_releases[i].obj != nullptr) {
                g_releases[i].reserved = ClassifyEvictTier(g_releases[i]);
            }
        }

        // Tier 0 deferred releases (cResource, glyphs, nDraw::Material)
        for (std::uint32_t i = 0U; i < g_releaseCount && execCount < kMaxExecBatch; ++i) {
            JournalEntry& e = g_releases[i];
            if (e.obj != nullptr && e.reserved == 0U) {
                JournalEntry copy = e;
                copy.reserved = kExecTagNormal;
                g_execBatch[execCount++] = copy;
                e.obj = nullptr;
            }
        }

        // Pillar 1/3 deduplicated excluded-slot orphans (tagged kExecTagExclOrphan so parent dtors
        // in Tier 0 g_releases or earlier non-rTexture orphans cancel child rTexture/glyph orphans!):
        // Sub-pass 0: non-rTexture orphans (e.g. rMaterial/rModel in Slot 0x11, glyphs)
        // Sub-pass 1: rTexture orphans (Slot 0x10) after all potential parent owners!
        if (g_exclCResOrphans) {
            for (std::uint32_t i = 0U; i < g_exclCResOrphanCount; ++i) {
                JournalEntry& e = g_exclCResOrphans[i];
                if (e.obj != nullptr) {
                    e.reserved = (e.kind == kResCResource && IsRTextureObjectSEH(e.obj)) ? 1U : 0U;
                }
            }
            for (std::uint16_t sub = 0U; sub < 2U; ++sub) {
                for (std::uint32_t i = 0U; i < g_exclCResOrphanCount && execCount < kMaxExecBatch; ++i) {
                    JournalEntry& e = g_exclCResOrphans[i];
                    if (e.obj != nullptr && e.reserved == sub) {
                        JournalEntry copy = e;
                        copy.reserved = kExecTagExclOrphan;
                        g_execBatch[execCount++] = copy;
                        e.obj = nullptr;
                    }
                }
            }
        }

        // Tier 1 (non-view nDraw::Resource), Tier 2 (leaf RTV/DSV), then Tier 3 (nDraw::Base) deferred releases
        for (std::uint16_t tier = 1U; tier < 4U; ++tier) {
            for (std::uint32_t i = 0U; i < g_releaseCount && execCount < kMaxExecBatch; ++i) {
                JournalEntry& e = g_releases[i];
                if (e.obj != nullptr && e.reserved == tier) {
                    JournalEntry copy = e;
                    copy.reserved = kExecTagNormal;
                    g_execBatch[execCount++] = copy;
                    e.obj = nullptr;
                }
            }
        }

        // Compact unconsumed entries in both arrays (zero silent drops!)
        {
            std::uint32_t writeIdx = 0U;
            for (std::uint32_t i = 0U; i < g_releaseCount; ++i) {
                if (g_releases[i].obj != nullptr) {
                    g_releases[i].reserved = 0U;
                    if (writeIdx != i) g_releases[writeIdx] = g_releases[i];
                    ++writeIdx;
                }
            }
            g_releaseCount = writeIdx;
        }
        if (g_exclCResOrphans) {
            std::uint32_t writeIdx = 0U;
            for (std::uint32_t i = 0U; i < g_exclCResOrphanCount; ++i) {
                if (g_exclCResOrphans[i].obj != nullptr) {
                    g_exclCResOrphans[i].reserved = 0U;
                    if (writeIdx != i) g_exclCResOrphans[writeIdx] = g_exclCResOrphans[i];
                    ++writeIdx;
                }
            }
            g_exclCResOrphanCount = writeIdx;
            if (g_exclCResOrphanCount == 0U) {
                std::memset(g_orphanHash, 0, sizeof(g_orphanHash));
            } else {
                RebuildOrphanHashLocked();
            }
        }

        allDrained = (g_releaseCount == 0U && g_exclCResOrphanCount == 0U);
        if (allDrained) {
            g_overflowed.store(false, std::memory_order_release);
        }
        ::ReleaseSRWLockExclusive(&g_quarLock);

        if (execCount > 0U) {
            ExecuteBatchReleases(g_execBatch, execCount, kBatchModeClearAll);
        }
        if (allDrained || execCount == 0U) break;
    }

    ClearAllQuarantinedVmChunks();
}

bool IsQuarantineArmed() noexcept {
    return g_rewindArmed.load(std::memory_order_acquire) && !IsD3D12Detected();
}

std::uint32_t GetQuarantineFrame() noexcept {
    return g_curFrame.load(std::memory_order_acquire);
}

void SetQuarantineFrame(std::uint32_t curFrame) noexcept {
    g_curFrame.store(curFrame, std::memory_order_release);
}

void FillQuarantineStatus(MhwTasBootStatus& st) noexcept {
    st.rewindArmed        = g_rewindArmed.load(std::memory_order_acquire) ? 1U : 0U;
    st.quarantineOverflow = g_overflowed.load(std::memory_order_acquire) ? 1U : 0U;
    ::AcquireSRWLockShared(&g_quarLock);
    st.quarantinePending  = g_releaseCount;
    st.addRefPending      = g_addRefCount;
    st.birthPending       = g_birthCount;
    ::ReleaseSRWLockShared(&g_quarLock);
}

// Non-blocking variant safe for `StartupCrashVeh` (never deadlocks if faulting thread held `g_quarLock`).
void FillQuarantineStatusTryLock(MhwTasBootStatus& st) noexcept {
    st.rewindArmed        = g_rewindArmed.load(std::memory_order_acquire) ? 1U : 0U;
    st.quarantineOverflow = g_overflowed.load(std::memory_order_acquire) ? 1U : 0U;
    if (::TryAcquireSRWLockShared(&g_quarLock)) {
        st.quarantinePending = g_releaseCount;
        st.addRefPending     = g_addRefCount;
        st.birthPending      = g_birthCount;
        ::ReleaseSRWLockShared(&g_quarLock);
    } else {
        st.quarantinePending = g_releaseCount;
        st.addRefPending     = g_addRefCount;
        st.birthPending      = g_birthCount;
    }
}

} // namespace tas_boot
