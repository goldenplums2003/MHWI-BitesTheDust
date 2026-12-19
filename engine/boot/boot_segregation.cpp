#include "safe_probe.h"
#include "boot_segregation.h"
#include "boot_addresses.h"
#include "boot_hook.h"
#include "boot_quarantine.h"
#include "boot_free_guard.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cstdio>
#include <cstring>

namespace tas_boot {
namespace {

constexpr std::uint32_t kMaxTrackedChunks = 65536U;
constexpr std::uint32_t kChunkHashBuckets = 131072U; // Power of 2 (2x kMaxTrackedChunks, max load <= 0.5)
constexpr std::uint32_t kChunkHashMask    = kChunkHashBuckets - 1U;
constexpr std::uint32_t kInvalidChunkIdx  = 0xFFFFFFFFU;
constexpr std::uint32_t kInvalidSlot      = 0xFFFFFFFFU;
constexpr std::uint32_t kInvalidFrame     = 0xFFFFFFFFU;

// Excluded MT Framework allocator slots (never MEM_WRITE_WATCH, excluded from sim snapshot):
//   0x04 (Collision RO), 0x0E (Sound RO), 0x0F (Motion RO), 0x10 (Texture RO), 0x11 (Model RO),
//   0x12 (Render/nDraw), 0x18 (Network_P4), 0x21 (TAS_SideArena), 0x22 (AK_SDK)
// Note: Slot 0x14 (MT Framework Wwise wrappers) is INCLUDED in sim snapshots because AK SDK
// pools are split into Slot 0x22!
constexpr bool IsExcludedSlotId(std::uint32_t slotId) noexcept {
    switch (slotId) {
        case 0x04U:
        case 0x0EU:
        case 0x0FU:
        case 0x10U:
        case 0x11U:
        case 0x12U:
        case 0x18U:
        case addr::kSlotSideArena: // 0x21
        case addr::kSlotAkSdk:     // 0x22
            return true;
        default:
            return false;
    }
}

// Dedicated gameplay/sim slots that MUST NEVER be redirected into excluded Slot 0x21
// (TAS_SideArena), even if a render/streaming scope has sideArenaDepth > 0!
// Prevents sim objects (e.g. nEffect::EmitterInstance in Slot 0x1A allocated inside
// cGUIObjEffect -> uMhEffect::move) from landing in non-snapshotted Slot 0x21 memory.
//
// Audit (S8): Slots 0x01 (Global/genericAlloc), 0x03 (Array/String), 0x0A (Resource P4),
// and 0x0B (System P4) are INTENTIONALLY NOT in this list: they are interleaved shared
// arenas whose non-sim allocations inside ScopedSideArena (`sMhRender::ctor` 50MB+2MB+4MB
// draw command buffers in 0x0B, `sShader::ctor` m_techniquePool in 0x0B, `sMhResource::ctor`
// in 0x0B, `ResourceQueue1/2Loop` async cResource loads in 0x0A, `RenderingThread`/`StreamLoop`
// MtArrays in 0x03, `cD3DRender`/`sShader` RB-tree nodes in 0x01) MUST route to Slot 0x21!
// Main-Thread `sMhRender::move` already removed `ScopedRewindSideArena`, so only explicit
// non-sim singletons, non-sim background threads, and `sNetwork::move` enter `ScopedSideArena`.
constexpr bool IsProtectedSimSlotId(std::uint32_t slotId) noexcept {
    switch (slotId) {
        case 0x0CU: // Unit_P4 (cUnit)
        case 0x0DU: // Area / sMain
        case 0x13U: // Geometry / dynamic collision
        case 0x14U: // WWISE_P4 (MT Framework Wwise wrappers; AK SDK is split to Slot 0x22)
        case 0x15U: // SpeedTree
        case 0x17U: // Physics_P4
        case 0x19U: // AI (cAIObject)
        case 0x1AU: // Effect (sEffect, uBaseEffect, nEffect::EmitterInstance, nPrim::*)
        case 0x1BU: // GUI (cGUIObject, cGUIInstance, cGUIVariable)
        case 0x1CU: // TEST_UNIT
        case 0x1DU: // PLAYER_UNITS
        case 0x1EU: // ENEMY_UNITS
        case 0x1FU: // OM_UNITS
        case 0x20U: // INSTANCE_UNITS
            return true;
        default:
            return false;
    }
}

constexpr MhwTasBootRegionKind ClassifyExcludedKind(std::uint32_t slotId) noexcept {
    if (slotId == addr::kSlotSideArena) return kBootRegionExcludedSlot21;
    if (slotId == addr::kSlotAkSdk)     return kBootRegionExcludedSlot22;
    if (slotId == 0x12U)                return kBootRegionExcludedSlot12;
    return kBootRegionExcludedOther;
}

// ---- Packed Win32 TLS State (Zero CRT TLS / Loader-Lock Safe) ----
// Bit layout in `g_tlsFlagsSlot`:
//   [0..7]   : sideArenaDepth (uint8_t)
//   [8..15]  : forceSideArenaDepth (uint8_t) — Pillar 3: routes Font/SDF/Atlas allocs (incl. Slot 0x1B) to Slot 0x21
//   [16..23] : allocRecursion (uint8_t)
//   [24..31] : suppressWriteWatch (uint8_t)
//   [32]     : allocBootHeader (1 bit)
//   [33]     : inQuarantineOp (1 bit)
//   [34..41] : barrierDepth (uint8_t)
//   [42..49] : sehProbeDepth (uint8_t) — suppresses false VEH FATAL logs on caught SEH probes
//   [50..57] : akSdkArenaDepth (uint8_t) — routes Wwise Async File I/O layer to Slot 0x22 (`AK_SDK`)
//   [58..63] : inResourceLoadDepth (6-bit, 0..63) — Pillar 1: protects nDraw::* inside cResource loads & routes Slot 0x15 rSpeedTree -> Slot 0x21
DWORD g_tlsFlagsSlot     = TLS_OUT_OF_INDEXES;
DWORD g_tlsCResBirthSlot = TLS_OUT_OF_INDEXES;

inline std::uint64_t LoadTlsFlags() noexcept {
    if (g_tlsFlagsSlot == TLS_OUT_OF_INDEXES) return 0ULL;
    return reinterpret_cast<std::uintptr_t>(::TlsGetValue(g_tlsFlagsSlot));
}

inline void StoreTlsFlags(std::uint64_t v) noexcept {
    if (g_tlsFlagsSlot == TLS_OUT_OF_INDEXES) return;
    ::TlsSetValue(g_tlsFlagsSlot, reinterpret_cast<LPVOID>(static_cast<std::uintptr_t>(v)));
}

inline std::uint8_t GetSideArenaDepth(std::uint64_t f) noexcept      { return static_cast<std::uint8_t>(f & 0xFFULL); }
inline std::uint8_t GetForceSideArenaDepth(std::uint64_t f) noexcept { return static_cast<std::uint8_t>((f >> 8U) & 0xFFULL); }
inline std::uint8_t GetAllocRecursion(std::uint64_t f) noexcept      { return static_cast<std::uint8_t>((f >> 16U) & 0xFFULL); }
inline std::uint8_t GetSuppressWriteWatch(std::uint64_t f) noexcept  { return static_cast<std::uint8_t>((f >> 24U) & 0xFFULL); }
inline bool         GetAllocBootHeader(std::uint64_t f) noexcept     { return ((f >> 32U) & 1ULL) != 0ULL; }
inline std::uint8_t GetBarrierDepth(std::uint64_t f) noexcept        { return static_cast<std::uint8_t>((f >> 34U) & 0xFFULL); }
inline std::uint8_t GetSehProbeDepth(std::uint64_t f) noexcept       { return static_cast<std::uint8_t>((f >> 42U) & 0xFFULL); }
inline std::uint8_t GetAkSdkArenaDepth(std::uint64_t f) noexcept     { return static_cast<std::uint8_t>((f >> 50U) & 0xFFULL); }
inline std::uint8_t GetInResourceLoadDepth(std::uint64_t f) noexcept { return static_cast<std::uint8_t>((f >> 58U) & 0x3FULL); }

// ---- Structural Allocator Restore Barrier ----
// Sharded (32 cache-line-padded buckets) Dekker/SeqCst race-free protocol so 8-16 CPU threads
// never bounce a single shared `inFlight` cache line during 90 FPS gameplay, plus TLS
// `barrierDepth` reentrancy bypass so nested calls always finish and drain cleanly.
constexpr std::uint32_t kInFlightShardCount = 32U;
struct alignas(64) InFlightShard {
    std::atomic<std::int32_t> count{ 0 };
    std::uint8_t              pad[60]{};
};

alignas(64) std::atomic<bool>          g_restoreBarrierArmed{ false };
alignas(64) std::atomic<std::uint32_t> g_restoreBarrierTid{ 0U };
alignas(64) InFlightShard              g_inFlightShards[kInFlightShardCount]{};
alignas(64) std::atomic<std::uint64_t> g_restoreBarrierWaits{ 0ULL };

inline std::uint32_t CurrentInFlightShard() noexcept {
    const std::uint32_t tid = ::GetCurrentThreadId();
    return ((tid >> 2U) ^ (tid >> 7U)) & (kInFlightShardCount - 1U);
}

inline std::int32_t TotalRestoreInFlight() noexcept {
    std::int32_t sum = 0;
    for (std::uint32_t i = 0U; i < kInFlightShardCount; ++i) {
        sum += g_inFlightShards[i].count.load(std::memory_order_seq_cst);
    }
    return sum;
}

struct ScopedAllocBarrier {
    std::uint32_t shardIdx    = 0U;
    bool          tracked     = false;
    bool          pushedDepth = false;

    ScopedAllocBarrier() noexcept {
        std::uint64_t f = LoadTlsFlags();
        const std::uint8_t d = GetBarrierDepth(f);
        if (d > 0U) {
            if (d < 255U) {
                f = (f & ~(0xFFULL << 34U)) | (static_cast<std::uint64_t>(d + 1U) << 34U);
                StoreTlsFlags(f);
                pushedDepth = true;
            }
            return;
        }
        shardIdx = CurrentInFlightShard();
        for (;;) {
            if (g_restoreBarrierArmed.load(std::memory_order_acquire)) {
                if (::GetCurrentThreadId() == g_restoreBarrierTid.load(std::memory_order_acquire)) {
                    return; // Barrier owner (Main Thread) never blocks or increments in-flight count
                }
                g_restoreBarrierWaits.fetch_add(1U, std::memory_order_relaxed);
                while (g_restoreBarrierArmed.load(std::memory_order_acquire)) {
                    ::Sleep(1);
                }
                continue;
            }
            g_inFlightShards[shardIdx].count.fetch_add(1, std::memory_order_seq_cst);
            if (!g_restoreBarrierArmed.load(std::memory_order_seq_cst)) {
                tracked = true;
                f = LoadTlsFlags();
                f = (f & ~(0xFFULL << 34U)) | (1ULL << 34U);
                StoreTlsFlags(f);
                pushedDepth = true;
                return;
            }
            // Lost race as BeginRestoreBarrier armed: back out before waiting
            g_inFlightShards[shardIdx].count.fetch_sub(1, std::memory_order_seq_cst);
            if (::GetCurrentThreadId() == g_restoreBarrierTid.load(std::memory_order_acquire)) {
                return;
            }
            g_restoreBarrierWaits.fetch_add(1U, std::memory_order_relaxed);
            while (g_restoreBarrierArmed.load(std::memory_order_acquire)) {
                ::Sleep(1);
            }
        }
    }

    ~ScopedAllocBarrier() noexcept {
        if (pushedDepth) {
            std::uint64_t f = LoadTlsFlags();
            const std::uint8_t d = GetBarrierDepth(f);
            if (d > 0U) {
                f = (f & ~(0xFFULL << 34U)) | (static_cast<std::uint64_t>(d - 1U) << 34U);
                StoreTlsFlags(f);
            }
        }
        if (tracked) {
            g_inFlightShards[shardIdx].count.fetch_sub(1, std::memory_order_release);
        }
    }

    ScopedAllocBarrier(const ScopedAllocBarrier&)            = delete;
    ScopedAllocBarrier& operator=(const ScopedAllocBarrier&) = delete;
};

struct ScopedSideArena {
    ScopedSideArena() noexcept  { Api_EnterSideArena(); }
    ~ScopedSideArena() noexcept { Api_LeaveSideArena(); }
    ScopedSideArena(const ScopedSideArena&)            = delete;
    ScopedSideArena& operator=(const ScopedSideArena&) = delete;
};

struct ScopedForceSideArena {
    ScopedForceSideArena() noexcept  { EnterForceSideArena(); }
    ~ScopedForceSideArena() noexcept { LeaveForceSideArena(); }
    ScopedForceSideArena(const ScopedForceSideArena&)            = delete;
    ScopedForceSideArena& operator=(const ScopedForceSideArena&) = delete;
};

struct ScopedResourceLoad {
    ScopedResourceLoad() noexcept  { EnterResourceLoad(); }
    ~ScopedResourceLoad() noexcept { LeaveResourceLoad(); }
    ScopedResourceLoad(const ScopedResourceLoad&)            = delete;
    ScopedResourceLoad& operator=(const ScopedResourceLoad&) = delete;
};

struct ScopedAkSdkArena {
    ScopedAkSdkArena() noexcept {
        std::uint64_t f = LoadTlsFlags();
        const std::uint8_t d = GetAkSdkArenaDepth(f);
        if (d < 255U) {
            f = (f & ~(0xFFULL << 50U)) | (static_cast<std::uint64_t>(d + 1U) << 50U);
            StoreTlsFlags(f);
        }
    }
    ~ScopedAkSdkArena() noexcept {
        std::uint64_t f = LoadTlsFlags();
        const std::uint8_t d = GetAkSdkArenaDepth(f);
        if (d > 0U) {
            f = (f & ~(0xFFULL << 50U)) | (static_cast<std::uint64_t>(d - 1U) << 50U);
            StoreTlsFlags(f);
        }
    }
    ScopedAkSdkArena(const ScopedAkSdkArena&)            = delete;
    ScopedAkSdkArena& operator=(const ScopedAkSdkArena&) = delete;
};

struct ScopedAllocRecursion {
    ScopedAllocRecursion() noexcept {
        std::uint64_t f = LoadTlsFlags();
        const std::uint8_t r = GetAllocRecursion(f);
        if (r < 255U) {
            f = (f & ~(0xFFULL << 16U)) | (static_cast<std::uint64_t>(r + 1U) << 16U);
            StoreTlsFlags(f);
        }
    }
    ~ScopedAllocRecursion() noexcept {
        std::uint64_t f = LoadTlsFlags();
        const std::uint8_t r = GetAllocRecursion(f);
        if (r > 0U) {
            f = (f & ~(0xFFULL << 16U)) | (static_cast<std::uint64_t>(r - 1U) << 16U);
            StoreTlsFlags(f);
        }
    }
};

struct ScopedSuppressWriteWatch {
    ScopedSuppressWriteWatch() noexcept {
        std::uint64_t f = LoadTlsFlags();
        const std::uint8_t s = GetSuppressWriteWatch(f);
        if (s < 255U) {
            f = (f & ~(0xFFULL << 24U)) | (static_cast<std::uint64_t>(s + 1U) << 24U);
            StoreTlsFlags(f);
        }
    }
    ~ScopedSuppressWriteWatch() noexcept {
        std::uint64_t f = LoadTlsFlags();
        const std::uint8_t s = GetSuppressWriteWatch(f);
        if (s > 0U) {
            f = (f & ~(0xFFULL << 24U)) | (static_cast<std::uint64_t>(s - 1U) << 24U);
            StoreTlsFlags(f);
        }
    }
};

// ---- Global Segregation State ----
std::uintptr_t             g_exeBase = 0U;
std::atomic<bool>          g_segregationActive{ false };
std::atomic<bool>          g_isD3D12{ false };
std::atomic<void*>         g_slot21Alloc{ nullptr };
std::atomic<void*>         g_slot22Alloc{ nullptr };
std::atomic<std::uint32_t> g_slot21RegId{ kInvalidSlot };
std::atomic<std::uint32_t> g_slot22RegId{ kInvalidSlot };
std::atomic<std::uint32_t> g_slot15RegId{ kInvalidSlot };
std::atomic<std::uint64_t> g_excludedRegIdMask{ 0ULL };
std::atomic<std::uint64_t> g_noSideRedirRegIdMask{ 0ULL };
std::atomic<std::uint32_t> g_regIdToSlot[64]{};

// Protected dedicated VirtualAlloc slab (128 KB, capacity 78 x 0x680 headers) holding ALL
// MtScalableAllocator 0x658-byte headers (Slots 0x00..0x20 + Slot 0x21 + Slot 0x22) completely
// outside all watched MT Framework sim chunks (Slot 0x01) so rollback never clobbers excluded
// allocator headers (`Slot 0x12`, `0x04`, `0x0E..0x11`, `0x18`, `0x21`, `0x22`).
constexpr std::uint32_t    kBootHeaderPageSize = 0x20000U;
void*                      g_bootHeaderPage = nullptr;
std::atomic<std::uint32_t> g_bootHeaderUsed{ 0U };

// Tracked VM chunks lock
SRWLOCK      g_chunkLock = SRWLOCK_INIT;

// Captured live singleton sizes
std::atomic<std::size_t>   g_sMhRenderSize{ 0U };
std::atomic<std::size_t>   g_sMhNetworkSize{ 0U };

// Telemetry counters
std::atomic<std::uint32_t> g_writeWatchOk{ 0U };
std::atomic<std::uint32_t> g_writeWatchFail{ 0U };
std::atomic<std::uint64_t> g_chunkGeneration{ 0U };
std::atomic<std::uint64_t> g_freeRedirects{ 0U };

// 败者食尘：释放前块头检查拦下的无效释放（见 boot_free_guard.h）
std::atomic<std::uint64_t> g_badFreeSeq{ 0U };
struct BadFreeSlot {
    std::atomic<std::uint64_t> seq{ 0U };  // 写完后存 序号 + 1
    BadFreeRecord rec{};
};
BadFreeSlot g_badFreeRing[16];

void RecordBadFree(void* ptr, void* caller, std::uint32_t st, std::uint32_t h28, std::uint32_t h2c) noexcept {
    const std::uint64_t i = g_badFreeSeq.fetch_add(1U, std::memory_order_acq_rel);
    BadFreeSlot& s = g_badFreeRing[i % 16U];
    s.seq.store(0U, std::memory_order_release);
    s.rec.ptr    = reinterpret_cast<std::uintptr_t>(ptr);
    s.rec.caller = reinterpret_cast<std::uintptr_t>(caller);
    s.rec.h28    = h28;
    s.rec.h2c    = h2c;
    s.rec.state  = st;
    s.rec.tid    = ::GetCurrentThreadId();
    s.seq.store(i + 1U, std::memory_order_release);
}
std::atomic<std::uint64_t> g_akAllocsRedirected{ 0U };
std::atomic<std::uint64_t> g_sideAllocsRedirected{ 0U };

// Optional diag callback
SRWLOCK                    g_diagLock = SRWLOCK_INIT;
MhwTasBootDiagFn           g_diagFn   = nullptr;
void*                      g_diagCtx  = nullptr;

constexpr std::uint32_t kInternalKindZombie  = 0xFEU; // Retained post-T unit slab kept mapped for external SPL/C# hooks
constexpr std::size_t   kMaxZombieSlabBytes  = 256ULL * 1024ULL * 1024ULL; // 256 MB FIFO cap (kept mapped across ClearAll for SPL/C# hook safety)
constexpr std::uint32_t kMaxZombieSlabCount  = 1024U;                      // 1024-entry count cap (prevents 64KB table exhaustion)

// Unit/Entity arenas (`cUnit` / `uMonster` / `uPlayer` / `uOM`) whose native pointers are commonly
// cached across frames by external SharpPluginLoader (.NET 8) plugins; ONLY these unit slots are
// retained as zombies on rollback — transient non-unit slabs (e.g. Slot 0x05 Temp, Slot 0x1A Effect)
// are released immediately via VirtualFree(MEM_RELEASE).
constexpr bool IsSplCachedUnitSlot(std::uint32_t slotId) noexcept {
    return slotId == 0x0CU || (slotId >= 0x1CU && slotId <= 0x20U);
}

// Tracked VM chunks table (static .bss inside mhw_tas_boot.dll — zero early-boot VirtualAlloc,
// loads at high 64-bit DLL VA well outside exe +/- 2GB).
struct TrackedChunk {
    std::uintptr_t base;
    std::size_t    size;
    std::uint64_t  birthCaptureSerial;  // Monotonic capture serial at alloc (0 if pre-arm/excluded)
    std::uint64_t  zombieSeq;           // FIFO eviction order when kind == kInternalKindZombie
    std::size_t    accountingBytes;     // Bytes currently counted in sVmTotalBytes / sAllocatorStats[regId]
    std::size_t    freeSubtractedBytes; // Bytes subtracted on quarantined release (reversed on rollback revival)
    std::uint32_t  regId;
    std::uint32_t  slotId;
    std::uint32_t  kind;
    std::uint32_t  flags;
    std::uint32_t  birthFrame;          // 0 if pre-existing before rewind armed, else frame allocated
    std::uint32_t  freeFrame;           // kInvalidFrame while live, else frame quarantined-freed
    std::uint32_t  watchedDensePos;     // Index in g_watchedDense[], or kInvalidChunkIdx
    std::uint8_t   inUse;
    std::uint8_t   pad[3];
};

constexpr std::uint32_t kMaxDecommitRecs = 16384U;
struct DecommitRecord {
    std::uint32_t chunkIdx;
    std::uint32_t regId;
    std::uint32_t frame;
    std::uint32_t pad;
    std::size_t   bytes;
};

TrackedChunk   g_chunks[kMaxTrackedChunks]{};
std::uint32_t  g_chunkHashTable[kChunkHashBuckets]{}; // Open-addressed VA hash: 0=empty, else (chunkIdx + 1)
std::uint32_t  g_watchedDense[kMaxTrackedChunks]{};   // Dense indices of live MEM_WRITE_WATCH sim chunks
std::uint32_t  g_watchedDenseCount = 0U;
std::uint32_t  g_freeStack[kMaxTrackedChunks]{};      // Recycled g_chunks[] slot stack (O(1) alloc/free)
std::uint32_t  g_freeStackTop      = 0U;
std::uint32_t  g_chunkHighWater    = 0U;
DecommitRecord g_decommits[kMaxDecommitRecs]{};       // ~384 KB static .bss: per-epoch partial decommit log
std::uint32_t  g_decommitCount     = 0U;

// Exact O(1) category counts maintained under g_chunkLock (also safe for lock-free VEH read)
std::atomic<std::uint32_t> g_liveSimCount{ 0U };
std::atomic<std::uint32_t> g_quarFreedCount{ 0U };
std::atomic<std::uint32_t> g_excludedCount{ 0U };
std::atomic<std::uint32_t> g_zombieCount{ 0U };
std::size_t                g_zombieVmBytes = 0U;
std::uint64_t              g_zombieSeqGen  = 0U;

// Fail-closed table overflow flag & strictly monotonic 64-bit capture epoch serial (starts at 1)
std::atomic<bool>          g_chunkTableOverflow{ false };
std::atomic<std::uint64_t> g_captureSerial{ 1ULL };
std::atomic<bool>          g_hasUnknownSlotChunks{ false };

inline std::uint32_t HashChunkBase(std::uintptr_t base) noexcept {
    std::uint64_t x = static_cast<std::uint64_t>(base) >> 12U;
    x ^= x >> 33U;
    x *= 0xFF51AFD7ED558CCDULL;
    x ^= x >> 33U;
    x *= 0xC4CEB9FE1A85EC53ULL;
    x ^= x >> 33U;
    return static_cast<std::uint32_t>(x) & kChunkHashMask;
}

std::uint32_t FindChunkByBaseLocked(std::uintptr_t base) noexcept {
    std::uint32_t b = HashChunkBase(base);
    for (std::uint32_t probe = 0U; probe < kChunkHashBuckets; ++probe) {
        const std::uint32_t entry = g_chunkHashTable[b];
        if (entry == 0U) return kInvalidChunkIdx;
        const std::uint32_t idx = entry - 1U;
        if (g_chunks[idx].inUse && g_chunks[idx].base == base) {
            return idx;
        }
        b = (b + 1U) & kChunkHashMask;
    }
    return kInvalidChunkIdx;
}

void HashInsertLocked(std::uintptr_t base, std::uint32_t idx) noexcept {
    std::uint32_t b = HashChunkBase(base);
    for (std::uint32_t probe = 0U; probe < kChunkHashBuckets; ++probe) {
        if (g_chunkHashTable[b] == 0U) {
            g_chunkHashTable[b] = idx + 1U;
            return;
        }
        b = (b + 1U) & kChunkHashMask;
    }
}

// Backward-shift deletion: zero tombstones, constant O(1) probe length across millions of churn cycles.
void HashRemoveLocked(std::uintptr_t base, std::uint32_t idx) noexcept {
    std::uint32_t b   = HashChunkBase(base);
    std::uint32_t pos = kChunkHashBuckets;
    for (std::uint32_t probe = 0U; probe < kChunkHashBuckets; ++probe) {
        const std::uint32_t entry = g_chunkHashTable[b];
        if (entry == 0U) return;
        if (entry == idx + 1U) {
            pos = b;
            break;
        }
        b = (b + 1U) & kChunkHashMask;
    }
    if (pos >= kChunkHashBuckets) return;

    std::uint32_t hole = pos;
    std::uint32_t cur  = (hole + 1U) & kChunkHashMask;
    while (g_chunkHashTable[cur] != 0U) {
        const std::uint32_t curIdx   = g_chunkHashTable[cur] - 1U;
        const std::uint32_t ideal    = HashChunkBase(g_chunks[curIdx].base);
        const std::uint32_t distHole = (hole - ideal) & kChunkHashMask;
        const std::uint32_t distCur  = (cur  - ideal) & kChunkHashMask;
        if (distHole < distCur) {
            g_chunkHashTable[hole] = g_chunkHashTable[cur];
            hole = cur;
        }
        cur = (cur + 1U) & kChunkHashMask;
    }
    g_chunkHashTable[hole] = 0U;
}

inline bool ShouldBeInWatchedDense(const TrackedChunk& c) noexcept {
    return c.inUse != 0U &&
           c.kind == kBootRegionSimChunk &&
           c.freeFrame == kInvalidFrame &&
           (c.flags & kBootRegionFlagWriteWatch) != 0U;
}

void SyncWatchedDenseLocked(std::uint32_t idx) noexcept {
    TrackedChunk& c = g_chunks[idx];
    const bool want = ShouldBeInWatchedDense(c);
    const bool have = (c.watchedDensePos != kInvalidChunkIdx);
    if (want && !have) {
        const std::uint32_t pos = g_watchedDenseCount++;
        g_watchedDense[pos] = idx;
        c.watchedDensePos   = pos;
    } else if (!want && have) {
        const std::uint32_t pos  = c.watchedDensePos;
        const std::uint32_t last = --g_watchedDenseCount;
        if (pos != last) {
            const std::uint32_t movedIdx       = g_watchedDense[last];
            g_watchedDense[pos]                = movedIdx;
            g_chunks[movedIdx].watchedDensePos = pos;
        }
        c.watchedDensePos = kInvalidChunkIdx;
    }
}

enum class ChunkStatBucket : std::uint8_t { None, LiveSim, QuarFreed, Excluded, Zombie };

inline ChunkStatBucket ClassifyStatBucket(const TrackedChunk& c) noexcept {
    if (!c.inUse) return ChunkStatBucket::None;
    if (c.kind == kInternalKindZombie) return ChunkStatBucket::Zombie;
    if (c.kind == kBootRegionSimChunk) {
        return (c.freeFrame == kInvalidFrame) ? ChunkStatBucket::LiveSim : ChunkStatBucket::QuarFreed;
    }
    return ChunkStatBucket::Excluded;
}

void AdjustChunkStatsLocked(const TrackedChunk& c, int delta) noexcept {
    const auto b = ClassifyStatBucket(c);
    if (delta > 0) {
        switch (b) {
            case ChunkStatBucket::LiveSim:
                g_liveSimCount.store(g_liveSimCount.load(std::memory_order_relaxed) + 1U, std::memory_order_relaxed);
                break;
            case ChunkStatBucket::QuarFreed:
                g_quarFreedCount.store(g_quarFreedCount.load(std::memory_order_relaxed) + 1U, std::memory_order_relaxed);
                break;
            case ChunkStatBucket::Excluded:
                g_excludedCount.store(g_excludedCount.load(std::memory_order_relaxed) + 1U, std::memory_order_relaxed);
                break;
            case ChunkStatBucket::Zombie:
                g_zombieCount.store(g_zombieCount.load(std::memory_order_relaxed) + 1U, std::memory_order_relaxed);
                g_zombieVmBytes += c.size;
                break;
            default:
                break;
        }
    } else if (delta < 0) {
        switch (b) {
            case ChunkStatBucket::LiveSim: {
                const std::uint32_t v = g_liveSimCount.load(std::memory_order_relaxed);
                if (v > 0U) g_liveSimCount.store(v - 1U, std::memory_order_relaxed);
                break;
            }
            case ChunkStatBucket::QuarFreed: {
                const std::uint32_t v = g_quarFreedCount.load(std::memory_order_relaxed);
                if (v > 0U) g_quarFreedCount.store(v - 1U, std::memory_order_relaxed);
                break;
            }
            case ChunkStatBucket::Excluded: {
                const std::uint32_t v = g_excludedCount.load(std::memory_order_relaxed);
                if (v > 0U) g_excludedCount.store(v - 1U, std::memory_order_relaxed);
                break;
            }
            case ChunkStatBucket::Zombie: {
                const std::uint32_t v = g_zombieCount.load(std::memory_order_relaxed);
                if (v > 0U) g_zombieCount.store(v - 1U, std::memory_order_relaxed);
                g_zombieVmBytes = (g_zombieVmBytes >= c.size) ? (g_zombieVmBytes - c.size) : 0U;
                break;
            }
            default:
                break;
        }
    }
}

void RemoveChunkDecommitsLocked(std::uint32_t chunkIdx) noexcept {
    if (g_decommitCount == 0U) return;
    std::uint32_t writeIdx = 0U;
    for (std::uint32_t i = 0U; i < g_decommitCount; ++i) {
        if (g_decommits[i].chunkIdx != chunkIdx) {
            if (writeIdx != i) g_decommits[writeIdx] = g_decommits[i];
            ++writeIdx;
        }
    }
    g_decommitCount = writeIdx;
}

void RemoveChunkLocked(std::uint32_t idx) noexcept {
    TrackedChunk& c = g_chunks[idx];
    if (!c.inUse) return;
    AdjustChunkStatsLocked(c, -1);
    HashRemoveLocked(c.base, idx);
    RemoveChunkDecommitsLocked(idx);
    c.inUse = 0U;
    SyncWatchedDenseLocked(idx);
    c.base                = 0U;
    c.size                = 0U;
    c.accountingBytes     = 0U;
    c.freeSubtractedBytes = 0U;
    if (g_freeStackTop < kMaxTrackedChunks) {
        g_freeStack[g_freeStackTop++] = idx;
    }
}

// Ring buffer of recent VirtualFree(MEM_RELEASE) events for crash-time VM forensics.
struct VmReleaseEvent {
    std::uintptr_t base;
    std::size_t    size;
    std::uint32_t  slotId;
    std::uint32_t  regId;
    std::uint32_t  kind;
    std::uint32_t  birthFrame;
    std::uint32_t  freeFrame;
    std::uint32_t  targetFrame;
    std::uint32_t  reason; // 1=RollbackBirth, 2=DirectRelease, 3=Evict, 4=ClearAll, 5=ZombieCapTrim, 6=EphemeralDirectRelease
};
constexpr std::uint32_t kVmReleaseLogCap = 512U;
VmReleaseEvent             g_vmReleaseLog[kVmReleaseLogCap]{};
std::atomic<std::uint32_t> g_vmReleaseLogIdx{ 0U };

void LogVmReleaseEvent(const TrackedChunk& c, std::uint32_t targetFrame, std::uint32_t reason) noexcept {
    const std::uint32_t idx = g_vmReleaseLogIdx.fetch_add(1U, std::memory_order_relaxed) & (kVmReleaseLogCap - 1U);
    VmReleaseEvent& e = g_vmReleaseLog[idx];
    e.base        = c.base;
    e.size        = c.size;
    e.slotId      = c.slotId;
    e.regId       = c.regId;
    e.kind        = c.kind;
    e.birthFrame  = c.birthFrame;
    e.freeFrame   = c.freeFrame;
    e.targetFrame = targetFrame;
    e.reason      = reason;
}

struct VmFreeEntry {
    std::uintptr_t base;
    std::size_t    size;
};

void ZombifyChunkLocked(std::uint32_t idx) noexcept {
    TrackedChunk& c = g_chunks[idx];
    c.accountingBytes     = 0U;
    c.freeSubtractedBytes = 0U;
    RemoveChunkDecommitsLocked(idx);
    AdjustChunkStatsLocked(c, -1);
    c.kind               = kInternalKindZombie;
    c.flags             &= ~kBootRegionFlagWriteWatch;
    c.birthFrame         = 0U;
    c.birthCaptureSerial = 0ULL;
    c.freeFrame          = kInvalidFrame;
    c.zombieSeq          = ++g_zombieSeqGen;
    AdjustChunkStatsLocked(c, +1);
    SyncWatchedDenseLocked(idx);
}

void TrimZombieVmChunksLocked(std::size_t    maxBytes,
                              std::uint32_t  maxCount,
                              std::uint32_t  targetFrame,
                              std::uint32_t  reason,
                              VmFreeEntry*   outToFree,
                              std::uint32_t& ioToFreeCnt,
                              std::uint32_t  toFreeCap) noexcept {
    while ((g_zombieVmBytes > maxBytes || g_zombieCount.load(std::memory_order_relaxed) > maxCount) &&
           ioToFreeCnt < toFreeCap) {
        std::uint32_t oldestNonUnitIdx = kMaxTrackedChunks;
        std::uint64_t oldestNonUnitSeq = UINT64_MAX;
        std::uint32_t oldestAnyIdx     = kMaxTrackedChunks;
        std::uint64_t oldestAnySeq     = UINT64_MAX;
        for (std::uint32_t i = 0U; i < g_chunkHighWater; ++i) {
            const TrackedChunk& c = g_chunks[i];
            if (!c.inUse || c.kind != kInternalKindZombie) continue;
            if (c.zombieSeq < oldestAnySeq) {
                oldestAnySeq = c.zombieSeq;
                oldestAnyIdx = i;
            }
            if ((maxBytes > 0U || maxCount > 0U) && !IsSplCachedUnitSlot(c.slotId) && c.zombieSeq < oldestNonUnitSeq) {
                oldestNonUnitSeq = c.zombieSeq;
                oldestNonUnitIdx = i;
            }
        }
        const std::uint32_t victimIdx = ((maxBytes > 0U || maxCount > 0U) && oldestNonUnitIdx < kMaxTrackedChunks)
                                            ? oldestNonUnitIdx
                                            : oldestAnyIdx;
        if (victimIdx >= kMaxTrackedChunks) {
            g_zombieVmBytes = 0U;
            g_zombieCount.store(0U, std::memory_order_relaxed);
            break;
        }
        TrackedChunk& victim = g_chunks[victimIdx];
        LogVmReleaseEvent(victim, targetFrame, reason);
        outToFree[ioToFreeCnt++] = VmFreeEntry{ victim.base, victim.size };
        RemoveChunkLocked(victimIdx);
    }
}

// Detour objects for Mechanism 2
BootDetour g_hkSetDefaultAppAlloc;
BootDetour g_hkAllocMtHeader;
BootDetour g_hkMtVirtualAlloc;
BootDetour g_hkMtVirtualFreeDecommit;
BootDetour g_hkMtVirtualFreeRelease;
BootDetour g_hkMtScalableFree;
BootDetour g_hkGenericAlloc;
BootDetour g_hkAllocTagged;
BootDetour g_hkAllocFromShard;
BootDetour g_hkAkAlloc;
BootDetour g_hkAkFree;
BootDetour g_hkSRenderInit;
BootDetour g_hkSMhRenderNew;
BootDetour g_hkSMhRenderCtor;
BootDetour g_hkSShaderNew;
BootDetour g_hkSShaderCtor;
BootDetour g_hkSShaderLoadPkg;
BootDetour g_hkSShaderGetTech;
BootDetour g_hkSShaderMap2B00Insert;
BootDetour g_hkSShaderMap2AE8Lookup;
BootDetour g_hkSMhResourceNew;
BootDetour g_hkSMhResourceNewInst;
BootDetour g_hkSMhResourceCtor;
BootDetour g_hkSMhNetworkNew;
BootDetour g_hkSMhNetworkCtor;
BootDetour g_hkSSteamClanCtor;
BootDetour g_hkSSteamInventoryCtor;
BootDetour g_hkCWwiseWorkerNew;
BootDetour g_hkNAsyncReaderInit;
BootDetour g_hkNAsyncReaderWorkerRun;
BootDetour g_hkNAsyncReaderPushRequest;
BootDetour g_hkCAsyncReaderQueueRead;
BootDetour g_hkSWwiseLibInitIO;
BootDetour g_hkWwiseFileListOpen;
BootDetour g_hkCWwiseStreamFileNew;
BootDetour g_hkSWwiseLibNew;
BootDetour g_hkSWwiseDriverNew;
BootDetour g_hkCWwiseUpdateThreadInit;
BootDetour g_hkRenderingThread;
BootDetour g_hkRenderDestroyThread;
BootDetour g_hkStreamThread;
BootDetour g_hkStreamLoop;
BootDetour g_hkResourceMonitorThread;
BootDetour g_hkResourceQueue1Loop;
BootDetour g_hkResourceQueue2Loop;
BootDetour g_hkResourceReloadFile;
BootDetour g_hkOutlineFontThread;
BootDetour g_hkOutlineFontNewInst;
BootDetour g_hkOutlineFontOpNew;
BootDetour g_hkOutlineFontCtor;
BootDetour g_hkOutlineFontUpdate;
BootDetour g_hkOutlineFontElemOpNew;
BootDetour g_hkOutlineFontElemCtor;
BootDetour g_hkDistanceFieldThread;
BootDetour g_hkDistanceFieldNewInst;
BootDetour g_hkDistanceFieldOpNew;
BootDetour g_hkDistanceFieldCtor;
BootDetour g_hkDistanceFieldUpdate;
BootDetour g_hkNGuiTextureAtlasOpNew;
BootDetour g_hkNGuiTextureAtlasCtor;
BootDetour g_hkFontMgrPoolInsert;
BootDetour g_hkFontMgrVecGrow;
BootDetour g_hkFontMgrVecReserve;
BootDetour g_hkSRenderUpdate;
BootDetour g_hkSSceneRebuildRenderTargets;

void FormatSlotTag(char outTag[32], std::uint32_t slotId, std::uint32_t regId) noexcept {
    static constexpr char kHex[] = "0123456789ABCDEF";
    if (slotId == addr::kSlotSideArena) {
        std::memcpy(outTag, "Slot21_SideArena", 17U);
        return;
    }
    if (slotId == addr::kSlotAkSdk) {
        std::memcpy(outTag, "Slot22_AK_SDK", 14U);
        return;
    }
    if (slotId < 0x40U) {
        outTag[0] = 'S'; outTag[1] = 'l'; outTag[2] = 'o'; outTag[3] = 't';
        outTag[4] = kHex[(slotId >> 4U) & 0xFU];
        outTag[5] = kHex[slotId & 0xFU];
        outTag[6] = '\0';
        return;
    }
    outTag[0] = 'R'; outTag[1] = 'e'; outTag[2] = 'g';
    outTag[3] = kHex[(regId >> 4U) & 0xFU];
    outTag[4] = kHex[regId & 0xFU];
    outTag[5] = '\0';
}

// Refresh `g_regIdToSlot[64]`, `g_excludedRegIdMask`, and `g_noSideRedirRegIdMask` from live `sAllocatorTable[0..0x22]`,
// and backfill any early-boot chunks recorded with `slotId == kInvalidSlot` before `sAllocatorTable[]` was populated (S8).
void RefreshAllocatorRegMap() noexcept {
    if (!g_exeBase) return;
    auto** slotTable = reinterpret_cast<void**>(g_exeBase + addr::kRvaAllocatorTable);
    std::uint64_t exclMask    = g_excludedRegIdMask.load(std::memory_order_acquire);
    std::uint64_t noRedirMask = g_noSideRedirRegIdMask.load(std::memory_order_acquire);

    for (std::uint32_t slot = 0U; slot <= addr::kSlotAkSdk; ++slot) {
        void* alloc = slotTable[slot];
        if (!alloc) continue;
        const std::uint32_t regId = *reinterpret_cast<const std::uint32_t*>(
            reinterpret_cast<const std::uint8_t*>(alloc) + addr::kAllocOffRegId);
        if (regId < 64U) {
            // Prefer keeping an excluded slot label if a slot is explicitly excluded; otherwise first writer wins.
            const std::uint32_t prev = g_regIdToSlot[regId].load(std::memory_order_relaxed);
            if (prev == kInvalidSlot || IsExcludedSlotId(slot)) {
                g_regIdToSlot[regId].store(slot, std::memory_order_release);
            }
            if (IsExcludedSlotId(slot)) {
                exclMask    |= (1ULL << regId);
                noRedirMask |= (1ULL << regId);
            } else if (IsProtectedSimSlotId(slot)) {
                noRedirMask |= (1ULL << regId);
            }
            if (slot == 0x15U) {
                g_slot15RegId.store(regId, std::memory_order_release);
            }
        }
    }
    g_excludedRegIdMask.store(exclMask, std::memory_order_release);
    g_noSideRedirRegIdMask.store(noRedirMask, std::memory_order_release);

    // Backfill early-boot chunks whose regId was not yet mapped in sAllocatorTable[] at alloc time.
    if (g_hasUnknownSlotChunks.load(std::memory_order_acquire)) {
        bool anyBackfilled = false;
        bool stillUnknown  = false;
        ::AcquireSRWLockExclusive(&g_chunkLock);
        for (std::uint32_t i = 0U; i < g_chunkHighWater; ++i) {
            TrackedChunk& c = g_chunks[i];
            if (!c.inUse || c.slotId != kInvalidSlot) continue;
            if (c.regId < 64U) {
                const std::uint32_t resolvedSlot = g_regIdToSlot[c.regId].load(std::memory_order_acquire);
                if (resolvedSlot != kInvalidSlot) {
                    AdjustChunkStatsLocked(c, -1);
                    c.slotId = resolvedSlot;
                    if (IsExcludedSlotId(resolvedSlot) && c.kind == kBootRegionSimChunk) {
                        c.kind            = ClassifyExcludedKind(resolvedSlot);
                        c.flags          &= ~kBootRegionFlagWriteWatch;
                        c.accountingBytes = 0U;
                        RemoveChunkDecommitsLocked(i);
                    }
                    AdjustChunkStatsLocked(c, +1);
                    SyncWatchedDenseLocked(i);
                    anyBackfilled = true;
                    continue;
                }
            }
            stillUnknown = true;
        }
        g_hasUnknownSlotChunks.store(stillUnknown, std::memory_order_release);
        ::ReleaseSRWLockExclusive(&g_chunkLock);
        if (anyBackfilled) {
            g_chunkGeneration.fetch_add(1U, std::memory_order_release);
        }
    }
}

std::uint32_t ResolveSlotForRegId(std::uint32_t regId) noexcept {
    if (regId >= 64U) return kInvalidSlot;
    std::uint32_t slot = g_regIdToSlot[regId].load(std::memory_order_acquire);
    if (slot != kInvalidSlot) return slot;
    RefreshAllocatorRegMap();
    return g_regIdToSlot[regId].load(std::memory_order_acquire);
}

void RecordChunkAlloc(std::uintptr_t base,
                      std::size_t    size,
                      std::uint32_t  regId,
                      std::uint32_t  slotId,
                      std::uint32_t  kind,
                      std::uint32_t  flags) noexcept {
    bool overflowTripped = false;
    ::AcquireSRWLockExclusive(&g_chunkLock);
    const bool          armed       = IsQuarantineArmed();
    const bool          isSim       = (kind == kBootRegionSimChunk);
    const std::uint32_t birthFrame  = (isSim && armed) ? GetQuarantineFrame() : 0U;
    const std::uint64_t birthSerial = (isSim && armed) ? g_captureSerial.load(std::memory_order_acquire) : 0ULL;

    std::uint32_t idx = FindChunkByBaseLocked(base);
    if (idx != kInvalidChunkIdx) {
        // Base-match overwrite: cleanly adjust stats (including g_zombieVmBytes / g_zombieCount if overwriting a zombie!)
        TrackedChunk& c = g_chunks[idx];
        AdjustChunkStatsLocked(c, -1);
        RemoveChunkDecommitsLocked(idx);
        c.size                = size;
        c.birthCaptureSerial  = birthSerial;
        c.zombieSeq           = 0ULL;
        c.accountingBytes     = isSim ? size : 0U;
        c.freeSubtractedBytes = 0U;
        c.regId               = regId;
        c.slotId              = slotId;
        c.kind                = kind;
        c.flags               = flags;
        c.birthFrame          = birthFrame;
        c.freeFrame           = kInvalidFrame;
        c.inUse               = 1U;
        AdjustChunkStatsLocked(c, +1);
        SyncWatchedDenseLocked(idx);
        if (slotId == kInvalidSlot) {
            g_hasUnknownSlotChunks.store(true, std::memory_order_release);
        }
        ::ReleaseSRWLockExclusive(&g_chunkLock);
        g_chunkGeneration.fetch_add(1U, std::memory_order_release);
        return;
    }

    if (g_freeStackTop > 0U) {
        idx = g_freeStack[--g_freeStackTop];
    } else if (g_chunkHighWater < kMaxTrackedChunks) {
        idx = g_chunkHighWater++;
    } else {
        // Fail-closed: NEVER silently drop a chunk!
        overflowTripped = !g_chunkTableOverflow.exchange(true, std::memory_order_acq_rel);
        ::ReleaseSRWLockExclusive(&g_chunkLock);
        g_chunkGeneration.fetch_add(1U, std::memory_order_release);
        if (overflowTripped) {
            EmitBootDiag(kBootDiagError, "CRITICAL: g_chunks[65536] table overflowed! Fail-closed chunkTableOverflow=1");
        }
        return;
    }

    TrackedChunk& c = g_chunks[idx];
    c.base                = base;
    c.size                = size;
    c.birthCaptureSerial  = birthSerial;
    c.zombieSeq           = 0ULL;
    c.accountingBytes     = isSim ? size : 0U;
    c.freeSubtractedBytes = 0U;
    c.regId               = regId;
    c.slotId              = slotId;
    c.kind                = kind;
    c.flags               = flags;
    c.birthFrame          = birthFrame;
    c.freeFrame           = kInvalidFrame;
    c.watchedDensePos     = kInvalidChunkIdx;
    c.inUse               = 1U;
    HashInsertLocked(base, idx);
    AdjustChunkStatsLocked(c, +1);
    SyncWatchedDenseLocked(idx);
    if (slotId == kInvalidSlot) {
        g_hasUnknownSlotChunks.store(true, std::memory_order_release);
    }
    ::ReleaseSRWLockExclusive(&g_chunkLock);
    g_chunkGeneration.fetch_add(1U, std::memory_order_release);
}

// Atomically checks sim-chunk decommit quarantine OR updates decommit flags under ONE
// g_chunkLock critical section BEFORE VirtualFree(MEM_DECOMMIT) runs.
// If `c.birthCaptureSerial == g_captureSerial`, the chunk has mathematically never been
// observed by any keyframe or savestate slot -> let real VirtualFree(MEM_DECOMMIT) run!
bool PrepareChunkDecommit(std::uintptr_t ptr, std::size_t alignedSize, std::uint32_t regId) noexcept {
    bool quarantined     = false;
    bool changed         = false;
    bool overflowTripped = false;
    ::AcquireSRWLockExclusive(&g_chunkLock);
    std::uint32_t idx = FindChunkByBaseLocked(ptr);
    if (idx == kInvalidChunkIdx) {
        for (std::uint32_t i = 0U; i < g_chunkHighWater; ++i) {
            const TrackedChunk& c = g_chunks[i];
            if (c.inUse && ptr >= c.base && ptr < c.base + c.size) {
                idx = i;
                break;
            }
        }
    }
    if (idx != kInvalidChunkIdx) {
        TrackedChunk& c = g_chunks[idx];
        const bool          armed     = IsQuarantineArmed();
        const std::uint64_t curSerial = g_captureSerial.load(std::memory_order_acquire);
        const std::uint32_t curFrame  = GetQuarantineFrame();
        if (armed && c.kind == kBootRegionSimChunk && c.birthCaptureSerial < curSerial) {
            const std::uint32_t recRegId = (regId < 64U) ? regId : c.regId;
            bool coalesced = false;
            for (std::uint32_t j = g_decommitCount; j > 0U; --j) {
                DecommitRecord& r = g_decommits[j - 1U];
                if (r.frame != curFrame) break; // monotonic in frame
                if (r.chunkIdx == idx && r.regId == recRegId) {
                    r.bytes  += alignedSize;
                    coalesced = true;
                    break;
                }
            }
            if (!coalesced) {
                if (g_decommitCount < kMaxDecommitRecs) {
                    DecommitRecord& r = g_decommits[g_decommitCount++];
                    r.chunkIdx = idx;
                    r.regId    = recRegId;
                    r.frame    = curFrame;
                    r.pad      = 0U;
                    r.bytes    = alignedSize;
                } else {
                    overflowTripped = !g_chunkTableOverflow.exchange(true, std::memory_order_acq_rel);
                }
            }
            c.accountingBytes = (c.accountingBytes >= alignedSize) ? (c.accountingBytes - alignedSize) : 0U;
            quarantined       = true;
        } else {
            c.flags |= kBootRegionFlagDecommit;
            if (ptr == c.base && alignedSize >= c.size) {
                c.flags &= ~kBootRegionFlagCommitted;
            }
            if (c.kind == kBootRegionSimChunk) {
                c.accountingBytes = (c.accountingBytes >= alignedSize) ? (c.accountingBytes - alignedSize) : 0U;
            }
            changed = true;
        }
    }
    ::ReleaseSRWLockExclusive(&g_chunkLock);
    if (changed) {
        g_chunkGeneration.fetch_add(1U, std::memory_order_release);
    }
    if (overflowTripped) {
        EmitBootDiag(kBootDiagError, "CRITICAL: g_decommits[16384] table overflowed! Fail-closed chunkTableOverflow=1");
    }
    return quarantined;
}

// Atomically checks epoch quarantine OR removes the chunk under ONE g_chunkLock critical
// section BEFORE VirtualFree(MEM_RELEASE) returns the VA to the OS, eliminating the VA-reuse
// ABA race against concurrent Detour_MtVirtualAlloc -> RecordChunkAlloc.
//
// Exact Capture-Serial VM Conservation (Pillar A):
//   - Only quarantine when `armed && c.kind == kBootRegionSimChunk && c.birthCaptureSerial < g_captureSerial`.
//   - If `c.birthCaptureSerial == g_captureSerial` (and live), the chunk was allocated strictly AFTER the
//     most recent `CommitCaptureEpoch` (KF or Savestate Slot) and has mathematically NEVER been observed
//     by any snapshot -> remove from `g_chunks` and let real `VirtualFree(MEM_RELEASE)` run immediately
//     with ZERO quarantine (eliminates ~99% of `Slot 0x05 Temp` table & VA churn)!
bool PrepareChunkRelease(std::uintptr_t base, std::size_t alignedSize, bool& outSubtractAccounting) noexcept {
    bool          quarantined = false;
    bool          changed     = false;
    bool          trimZombies = false;
    std::uint32_t trimFrame   = 0U;
    VmFreeEntry   toFree[128]{};
    std::uint32_t toFreeCnt   = 0U;
    outSubtractAccounting     = false;

    ::AcquireSRWLockExclusive(&g_chunkLock);
    const std::uint32_t idx = FindChunkByBaseLocked(base);
    if (idx != kInvalidChunkIdx) {
        TrackedChunk& c = g_chunks[idx];
        const bool          armed     = IsQuarantineArmed();
        const std::uint32_t curFrame  = GetQuarantineFrame();
        const std::uint64_t curSerial = g_captureSerial.load(std::memory_order_acquire);
        if (armed && c.kind == kBootRegionSimChunk && c.birthCaptureSerial < curSerial) {
            if (c.freeFrame == kInvalidFrame) {
                AdjustChunkStatsLocked(c, -1);
                c.freeFrame           = curFrame;
                c.freeSubtractedBytes = alignedSize;
                c.accountingBytes     = (c.accountingBytes >= alignedSize) ? (c.accountingBytes - alignedSize) : 0U;
                AdjustChunkStatsLocked(c, +1);
                SyncWatchedDenseLocked(idx);
                outSubtractAccounting = true;
                changed               = true;
            }
            quarantined = true;
        } else if (c.kind == kBootRegionSimChunk && IsSplCachedUnitSlot(c.slotId) && c.size <= kMaxZombieSlabBytes) {
            // Crash C defensive shield (21004.dmp / 19512.dmp):
            // Route SPL-cached unit slabs (`Slot 0x0C, 0x1C..0x20`) through the bounded 256MB / 1024-slab
            // FIFO Zombie pool on DirectRelease (`rsn=2`) and EphemeralDirectRelease (`rsn=6`) too!
            // Committed memory stays readable (never PAGE_NOACCESS) so external SPL/.NET plugins
            // caching raw unit pointers (e.g. WorldTuningTool uLight* in Slot 0x0C across BetterINQ
            // `reset only`) never fault on MEM_FREE, while oldest zombies evict FIFO under the strict cap.
            outSubtractAccounting = (c.freeFrame == kInvalidFrame);
            ZombifyChunkLocked(idx);
            TrimZombieVmChunksLocked(kMaxZombieSlabBytes, kMaxZombieSlabCount, curFrame, 5U, toFree, toFreeCnt, 128U);
            trimZombies = (toFreeCnt == 128U);
            trimFrame   = curFrame;
            quarantined = true;
            changed     = true;
        } else {
            // Reason 6 = EphemeralDirectRelease (never observed by any KF/Slot), 2 = DirectRelease
            const std::uint32_t reason = (armed && c.kind == kBootRegionSimChunk) ? 6U : 2U;
            LogVmReleaseEvent(c, curFrame, reason);
            RemoveChunkLocked(idx);
            changed = true;
        }
    }
    ::ReleaseSRWLockExclusive(&g_chunkLock);

    for (std::uint32_t i = 0U; i < toFreeCnt; ++i) {
        ::VirtualFree(reinterpret_cast<LPVOID>(toFree[i].base), 0U, MEM_RELEASE);
    }
    while (trimZombies) {
        toFreeCnt = 0U;
        ::AcquireSRWLockExclusive(&g_chunkLock);
        TrimZombieVmChunksLocked(kMaxZombieSlabBytes, kMaxZombieSlabCount, trimFrame, 5U, toFree, toFreeCnt, 128U);
        trimZombies = (toFreeCnt == 128U);
        ::ReleaseSRWLockExclusive(&g_chunkLock);
        for (std::uint32_t i = 0U; i < toFreeCnt; ++i) {
            ::VirtualFree(reinterpret_cast<LPVOID>(toFree[i].base), 0U, MEM_RELEASE);
        }
    }

    if (changed) {
        g_chunkGeneration.fetch_add(1U, std::memory_order_release);
    }
    return quarantined;
}

// Note (S2 VM Accounting Conservation):
// Both `sAllocatorStats` (RVA 0x050ECB50..0x050ED550) and `sVmTotalBytes` (RVA 0x050ED600) reside
// inside `Seg6_AllocatorTable_Telemetry_Bootstrap` (`0x050EC580..0x050F9620`), which is EXCLUDED
// from `.data/.bss` snapshot/restore (`tas_rewind_engine.cpp:126`). Therefore RewindRing does NOT
// restore them on rollback — boot_segregation.cpp MUST conserve them explicitly across quarantined
// free/decommit, rollback revival (+AddMtVmAccounting), and post-target birth discard/zombification
// (-SubtractMtVmAccounting)!
void AddMtVmAccounting(std::size_t alignedSize, std::uint32_t regId) noexcept {
    if (alignedSize == 0U || !g_exeBase) return;
    const LONG64 pos = static_cast<LONG64>(alignedSize);
    auto* totalBytes = reinterpret_cast<volatile LONG64*>(g_exeBase + addr::kRvaVmTotalBytes);
    _InterlockedExchangeAdd64(totalBytes, pos);
    if (regId < 64U) {
        auto* statBytes = reinterpret_cast<volatile LONG64*>(
            g_exeBase + addr::kRvaAllocatorStats + static_cast<std::size_t>(regId) * 0x28U);
        _InterlockedExchangeAdd64(statBytes, pos);
    }
}

void SubtractMtVmAccounting(std::size_t alignedSize, std::uint32_t regId) noexcept {
    if (alignedSize == 0U || !g_exeBase) return;
    const LONG64 neg = -static_cast<LONG64>(alignedSize);
    auto* totalBytes = reinterpret_cast<volatile LONG64*>(g_exeBase + addr::kRvaVmTotalBytes);
    _InterlockedExchangeAdd64(totalBytes, neg);
    if (regId < 64U) {
        auto* statBytes = reinterpret_cast<volatile LONG64*>(
            g_exeBase + addr::kRvaAllocatorStats + static_cast<std::size_t>(regId) * 0x28U);
        _InterlockedExchangeAdd64(statBytes, neg);
    }
}

// Safely reads true owning MtScalableAllocator* from a live block pointer via chunk header:
//   block = ptr - *(uint32_t*)(ptr - 4)
//   chunk = *(uintptr_t*)(block + 0x08)
//   *(uint16_t*)chunk == 0xCEED -> regId = (*(uint32_t*)(chunk + 0x2C)) >> 26
//   owner = sAllAllocators[regId]
void* ResolveTrueOwnerSEH(void* ptr) noexcept {
    void* owner = nullptr;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        const auto pAddr = reinterpret_cast<std::uintptr_t>(ptr);
        const std::uint32_t hdrOff = *reinterpret_cast<const std::uint32_t*>(pAddr - 4U);
        if (hdrOff >= 0x10U && hdrOff <= 0x100000U && (hdrOff & 0xFU) == 0U) {
            const auto blockAddr = pAddr - static_cast<std::uintptr_t>(hdrOff);
            const auto chunkAddr = *reinterpret_cast<const std::uintptr_t*>(blockAddr + 0x08U);
            if (chunkAddr >= 0x10000ULL && (chunkAddr & 0xFFFULL) == 0U &&
                *reinterpret_cast<const std::uint16_t*>(chunkAddr) == addr::kMtChunkMagic) {
                const std::uint32_t regId = (*reinterpret_cast<const std::uint32_t*>(chunkAddr + 0x2CU)) >> 26U;
                if (regId < 64U) {
                    auto** allAllocs = reinterpret_cast<void**>(g_exeBase + addr::kRvaAllAllocators);
                    owner = allAllocs[regId];
                }
            }
        }
    })) {
        owner = nullptr;
    }
    LeaveBootSehProbe();
    return owner;
}

// ---- Detour Implementations ----

using SetDefaultAppAllocFn = void (__fastcall *)(std::uint8_t arg1);
using CreateScalableAllocFn = void* (__fastcall *)(
    const char* name, std::uint32_t flags, std::size_t maxSize,
    std::uint16_t memFlags, std::uint32_t shardFlags, std::uint32_t unk6);
using AllocMtHeaderFn = void* (__fastcall *)(std::size_t size, std::uint32_t align);
using MtVirtualAllocFn = void* (__fastcall *)(
    std::uint64_t a1, std::size_t size, std::uint32_t a3, std::uint32_t a4, std::uint32_t regId, std::uint64_t a6);
using MtVirtualFreeFn = void (__fastcall *)(
    std::uint64_t a1, void* ptr, std::size_t size, std::uint32_t a4, std::uint32_t regId);
using MtScalableFreeFn = void (__fastcall *)(void* self, void* ptr);
using GenericAllocFn = void* (__fastcall *)(std::size_t size);
using MtScalableAlloc7Fn = void* (__fastcall *)(
    void* self, std::size_t size, std::uint32_t align,
    std::uint64_t a4, std::uint64_t a5, std::uint64_t a6, std::uint64_t a7);
using AkAllocFn = void* (__fastcall *)(std::size_t size);
using AkFreeFn  = void (__fastcall *)(void* ptr);

void* __fastcall Detour_AllocMtHeader(std::size_t size, std::uint32_t align) noexcept {
    ScopedAllocBarrier barrier;
    if (size <= 0x800U && g_bootHeaderPage != nullptr) {
        const std::uint32_t alignedSz = static_cast<std::uint32_t>((size + 0x3FU) & ~0x3FULL);
        const std::uint32_t off = g_bootHeaderUsed.fetch_add(alignedSz, std::memory_order_acq_rel);
        if (off + alignedSz <= kBootHeaderPageSize) {
            return reinterpret_cast<std::uint8_t*>(g_bootHeaderPage) + off;
        }
    }
    return g_hkAllocMtHeader.Original<AllocMtHeaderFn>()(size, align);
}

void __fastcall Detour_SetDefaultAppAllocator(std::uint8_t arg1) noexcept {
    g_hkSetDefaultAppAlloc.Original<SetDefaultAppAllocFn>()(arg1);

    // Map all vanilla allocators (Slots 0x00..0x20) -> regId immediately
    RefreshAllocatorRegMap();

    // Ensure isolated 128KB non-watched OS slab exists for Slot 0x21 + Slot 0x22 headers too
    if (!g_bootHeaderPage) {
        g_bootHeaderPage = ::VirtualAlloc(nullptr, kBootHeaderPageSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }

    const auto createAlloc = reinterpret_cast<CreateScalableAllocFn>(g_exeBase + addr::kRvaCreateScalableAlloc);
    const std::uint16_t memFlags = *reinterpret_cast<const std::uint16_t*>(g_exeBase + addr::kRvaAllocatorMemFlags);
    auto** slotTable = reinterpret_cast<void**>(g_exeBase + addr::kRvaAllocatorTable);

    ScopedSuppressWriteWatch sup;
    std::uint64_t tlsBefore = LoadTlsFlags();
    StoreTlsFlags(tlsBefore | (1ULL << 32U)); // allocBootHeader = true

    void* slot21 = createAlloc("TAS_SideArena", 0U, 0x40000000ULL, memFlags, 3U, 2U);
    void* slot22 = createAlloc("AK_SDK",        0U, 0x10000000ULL, memFlags, 3U, 2U);

    StoreTlsFlags(tlsBefore); // allocBootHeader = false

    if (slot21 != nullptr) {
        slotTable[addr::kSlotSideArena] = slot21;
        const std::uint32_t reg21 = *reinterpret_cast<const std::uint32_t*>(
            reinterpret_cast<const std::uint8_t*>(slot21) + addr::kAllocOffRegId);
        g_slot21Alloc.store(slot21, std::memory_order_release);
        g_slot21RegId.store(reg21, std::memory_order_release);
        if (reg21 < 64U) {
            g_regIdToSlot[reg21].store(addr::kSlotSideArena, std::memory_order_release);
            g_excludedRegIdMask.fetch_or(1ULL << reg21, std::memory_order_acq_rel);
            g_noSideRedirRegIdMask.fetch_or(1ULL << reg21, std::memory_order_acq_rel);
        }
    }

    if (slot22 != nullptr) {
        slotTable[addr::kSlotAkSdk] = slot22;
        const std::uint32_t reg22 = *reinterpret_cast<const std::uint32_t*>(
            reinterpret_cast<const std::uint8_t*>(slot22) + addr::kAllocOffRegId);
        g_slot22Alloc.store(slot22, std::memory_order_release);
        g_slot22RegId.store(reg22, std::memory_order_release);
        if (reg22 < 64U) {
            g_regIdToSlot[reg22].store(addr::kSlotAkSdk, std::memory_order_release);
            g_excludedRegIdMask.fetch_or(1ULL << reg22, std::memory_order_acq_rel);
            g_noSideRedirRegIdMask.fetch_or(1ULL << reg22, std::memory_order_acq_rel);
        }
    }

    if (slot21 != nullptr && slot22 != nullptr) {
        g_segregationActive.store(true, std::memory_order_release);
        RefreshAllocatorRegMap(); // Backfill any chunks allocated during Slot 0x21/0x22 creation
        EmitBootDiag(kBootDiagInfo, "Slot 0x21 (TAS_SideArena) & Slot 0x22 (AK_SDK) created with protected headers");
    } else {
        EmitBootDiag(kBootDiagError, "Failed to create Slot 0x21 or Slot 0x22 allocator");
    }
}

void* __fastcall Detour_MtVirtualAlloc(std::uint64_t a1,
                                       std::size_t   size,
                                       std::uint32_t a3,
                                       std::uint32_t a4,
                                       std::uint32_t regId,
                                       std::uint64_t a6) noexcept {
    ScopedAllocBarrier barrier;
    const std::size_t alignedSize = (size + 0xFFFULL) & ~0xFFFULL;
    const std::uint32_t slotId = ResolveSlotForRegId(regId);
    const std::uint64_t exclMask = g_excludedRegIdMask.load(std::memory_order_acquire);
    const bool suppressed = (GetSuppressWriteWatch(LoadTlsFlags()) > 0U);
    const bool isExcluded = suppressed ||
                            IsExcludedSlotId(slotId) ||
                            (regId < 64U && (exclMask & (1ULL << regId)) != 0ULL);

    if (!isExcluded && alignedSize > 0U) {
        void* p = ::VirtualAlloc(nullptr, alignedSize, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE);
        bool hasWW = (p != nullptr);
        if (!p) {
            g_writeWatchFail.fetch_add(1U, std::memory_order_relaxed);
            p = ::VirtualAlloc(nullptr, alignedSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        }
        if (p) {
            // Exact MT_VirtualAlloc accounting (0x1421754BB..0x1421754E4)
            auto* totalBytes = reinterpret_cast<volatile LONG64*>(g_exeBase + addr::kRvaVmTotalBytes);
            _InterlockedExchangeAdd64(totalBytes, static_cast<LONG64>(alignedSize));
            if (regId < 64U) {
                auto* statBytes = reinterpret_cast<volatile LONG64*>(
                    g_exeBase + addr::kRvaAllocatorStats + static_cast<std::size_t>(regId) * 0x28U);
                _InterlockedExchangeAdd64(statBytes, static_cast<LONG64>(alignedSize));
            }
            if (hasWW) g_writeWatchOk.fetch_add(1U, std::memory_order_relaxed);
            const std::uint32_t flags = kBootRegionFlagCommitted | (hasWW ? kBootRegionFlagWriteWatch : 0U);
            RecordChunkAlloc(reinterpret_cast<std::uintptr_t>(p), alignedSize, regId, slotId,
                             kBootRegionSimChunk, flags);
        }
        return p;
    }

    void* p = g_hkMtVirtualAlloc.Original<MtVirtualAllocFn>()(a1, size, a3, a4, regId, a6);
    if (p && alignedSize > 0U) {
        RecordChunkAlloc(reinterpret_cast<std::uintptr_t>(p), alignedSize, regId, slotId,
                         ClassifyExcludedKind(slotId), kBootRegionFlagCommitted);
    }
    return p;
}

void __fastcall Detour_MtVirtualFreeDecommit(std::uint64_t a1,
                                             void*         ptr,
                                             std::size_t   size,
                                             std::uint32_t a4,
                                             std::uint32_t regId) noexcept {
    ScopedAllocBarrier barrier;
    const std::size_t alignedSize = (size + 0xFFFULL) & ~0xFFFULL;
    if (ptr && PrepareChunkDecommit(reinterpret_cast<std::uintptr_t>(ptr), alignedSize, regId)) {
        // Keep watched sim pages committed & restorable across rollbacks; preserve exact MT stats!
        SubtractMtVmAccounting(alignedSize, regId);
        return;
    }
    g_hkMtVirtualFreeDecommit.Original<MtVirtualFreeFn>()(a1, ptr, size, a4, regId);
}

void __fastcall Detour_MtVirtualFreeRelease(std::uint64_t a1,
                                            void*         ptr,
                                            std::size_t   size,
                                            std::uint32_t a4,
                                            std::uint32_t regId) noexcept {
    ScopedAllocBarrier barrier;
    const std::size_t alignedSize = (size + 0xFFFULL) & ~0xFFFULL;
    bool subtractAccounting = false;
    if (ptr && PrepareChunkRelease(reinterpret_cast<std::uintptr_t>(ptr), alignedSize, subtractAccounting)) {
        // Defer VirtualFree(MEM_RELEASE) until EvictEpochsBefore / ClearAllEpochs so rollback can restore this VA!
        if (subtractAccounting) {
            SubtractMtVmAccounting(alignedSize, regId);
        }
        return;
    }
    g_hkMtVirtualFreeRelease.Original<MtVirtualFreeFn>()(a1, ptr, size, a4, regId);
}

void __fastcall Detour_MtScalableFree(void* self, void* ptr) noexcept {
    if (ptr != nullptr && g_bootHeaderPage != nullptr) {
        const auto pAddr = reinterpret_cast<std::uintptr_t>(ptr);
        const auto hBase = reinterpret_cast<std::uintptr_t>(g_bootHeaderPage);
        if (pAddr >= hBase && pAddr < hBase + kBootHeaderPageSize) {
            return; // Isolated allocator header slab; never freed back to Slot 0x01
        }
    }
    if (ptr != nullptr && g_exeBase != 0U) {
        // 败者食尘：二次释放 / 块头无效时不交给游戏（游戏的 Free 会用无效分片号算锁地址，直接崩）
        const auto pAddr = reinterpret_cast<std::uintptr_t>(ptr);
        const std::uintptr_t sentinel = g_exeBase + addr::kRvaZeroSizeSentinel;
        const std::uintptr_t earlyLo  = g_exeBase + addr::kRvaEarlyStaticBuf;
        const std::uintptr_t earlyHi  = earlyLo + addr::kEarlyStaticBufSize;
        if (pAddr >= 0x10000ULL && pAddr != sentinel && (pAddr < earlyLo || pAddr >= earlyHi)) {
            std::uint32_t h28 = 0U, h2c = 0U, st = kFreeBlockOk;
            EnterBootSehProbe();
            if (!probe::Try([&]() { st = ClassifyFreeBlock(ptr, &h28, &h2c); })) st = kFreeBlockUnread;
            LeaveBootSehProbe();
            if (st != kFreeBlockOk) {
                RecordBadFree(ptr, __builtin_return_address(0), st, h28, h2c);
                return;
            }
        }
    }
    ScopedAllocBarrier barrier;
    if (ptr != nullptr && g_segregationActive.load(std::memory_order_acquire)) {
        const auto pAddr = reinterpret_cast<std::uintptr_t>(ptr);
        const std::uintptr_t sentinel = g_exeBase + addr::kRvaZeroSizeSentinel;
        const std::uintptr_t earlyLo  = g_exeBase + addr::kRvaEarlyStaticBuf;
        const std::uintptr_t earlyHi  = earlyLo + addr::kEarlyStaticBufSize;
        if (pAddr >= 0x10000ULL && pAddr != sentinel && (pAddr < earlyLo || pAddr >= earlyHi)) {
            void* trueOwner = ResolveTrueOwnerSEH(ptr);
            if (trueOwner != nullptr && trueOwner != self) {
                self = trueOwner;
                g_freeRedirects.fetch_add(1U, std::memory_order_relaxed);
            }
        }
    }
    g_hkMtScalableFree.Original<MtScalableFreeFn>()(self, ptr);
}

void* __fastcall Detour_GenericAlloc(std::size_t size) noexcept {
    ScopedAllocBarrier barrier;
    const std::uint64_t f = LoadTlsFlags();
    if (GetAllocRecursion(f) == 0U) {
        if (GetAkSdkArenaDepth(f) > 0U) {
            void* slot22 = g_slot22Alloc.load(std::memory_order_acquire);
            if (slot22 != nullptr) {
                ScopedAllocRecursion rec;
                g_akAllocsRedirected.fetch_add(1U, std::memory_order_relaxed);
                return g_hkAllocTagged.Original<MtScalableAlloc7Fn>()(slot22, size, 0x10U, 0U, 0U, 0U, 0U);
            }
        }
        if (GetForceSideArenaDepth(f) > 0U || GetSideArenaDepth(f) > 0U) {
            void* slot21 = g_slot21Alloc.load(std::memory_order_acquire);
            if (slot21 != nullptr) {
                ScopedAllocRecursion rec;
                g_sideAllocsRedirected.fetch_add(1U, std::memory_order_relaxed);
                // Call vft+0x38 (AllocTagged @ 0x1421F2BB0) directly on Slot 0x21 — identical to vft+0x48 (0x1413A6B60)!
                return g_hkAllocTagged.Original<MtScalableAlloc7Fn>()(slot21, size, 0x10U, 0U, 0U, 0U, 0U);
            }
        }
    }
    return g_hkGenericAlloc.Original<GenericAllocFn>()(size);
}

void* __fastcall Detour_AllocTagged(void*         self,
                                    std::size_t   size,
                                    std::uint32_t align,
                                    std::uint64_t a4,
                                    std::uint64_t a5,
                                    std::uint64_t a6,
                                    std::uint64_t a7) noexcept {
    ScopedAllocBarrier barrier;
    const std::uint64_t f = LoadTlsFlags();
    if (GetAllocRecursion(f) == 0U && self != nullptr) {
        if (GetAkSdkArenaDepth(f) > 0U) {
            void* slot22 = g_slot22Alloc.load(std::memory_order_acquire);
            if (slot22 != nullptr && self != slot22) {
                self = slot22;
                g_akAllocsRedirected.fetch_add(1U, std::memory_order_relaxed);
            }
        } else if (GetForceSideArenaDepth(f) > 0U) {
            // Pillar 3: route Font/SDF manager & atlas allocations out of watched Slot 0x1B/0x01 into
            // Slot 0x21 while keeping already-excluded slots (e.g. Slot 0x12 nDraw::Texture) in place.
            void* slot21 = g_slot21Alloc.load(std::memory_order_acquire);
            if (slot21 != nullptr && self != slot21) {
                const std::uint32_t regId = *reinterpret_cast<const std::uint32_t*>(
                    reinterpret_cast<const std::uint8_t*>(self) + addr::kAllocOffRegId);
                const std::uint64_t exclMask = g_excludedRegIdMask.load(std::memory_order_acquire);
                if (regId < 64U && (exclMask & (1ULL << regId)) == 0ULL) {
                    self = slot21;
                    g_sideAllocsRedirected.fetch_add(1U, std::memory_order_relaxed);
                }
            }
        } else if (GetInResourceLoadDepth(f) > 0U || GetSideArenaDepth(f) > 0U) {
            void* slot21 = g_slot21Alloc.load(std::memory_order_acquire);
            if (slot21 != nullptr && self != slot21) {
                const std::uint32_t regId = *reinterpret_cast<const std::uint32_t*>(
                    reinterpret_cast<const std::uint8_t*>(self) + addr::kAllocOffRegId);
                // Pillar 1: route rSpeedTree cResource loads out of watched Slot 0x15 into Slot 0x21,
                // keeping runtime uSpeedTree sim allocations in watched Slot 0x15!
                const std::uint32_t slot15Reg = g_slot15RegId.load(std::memory_order_acquire);
                const bool redirSpeedTreeRes  = (GetInResourceLoadDepth(f) > 0U && regId == slot15Reg);
                const std::uint64_t noRedirMask = g_noSideRedirRegIdMask.load(std::memory_order_acquire);
                const bool redirSide = (GetSideArenaDepth(f) > 0U && regId < 64U && (noRedirMask & (1ULL << regId)) == 0ULL);
                if (redirSpeedTreeRes || redirSide) {
                    self = slot21;
                    g_sideAllocsRedirected.fetch_add(1U, std::memory_order_relaxed);
                }
            }
        }
    }
    ScopedAllocRecursion rec;
    return g_hkAllocTagged.Original<MtScalableAlloc7Fn>()(self, size, align, a4, a5, a6, a7);
}

void* __fastcall Detour_AllocFromShard(void*         self,
                                       std::size_t   size,
                                       std::uint32_t shardIdx,
                                       std::uint64_t a4,
                                       std::uint64_t a5,
                                       std::uint64_t a6,
                                       std::uint64_t a7) noexcept {
    ScopedAllocBarrier barrier;
    const std::uint64_t f = LoadTlsFlags();
    if (GetAllocRecursion(f) == 0U && self != nullptr) {
        if (GetAkSdkArenaDepth(f) > 0U) {
            void* slot22 = g_slot22Alloc.load(std::memory_order_acquire);
            if (slot22 != nullptr && self != slot22) {
                self = slot22;
                g_akAllocsRedirected.fetch_add(1U, std::memory_order_relaxed);
            }
        } else if (GetForceSideArenaDepth(f) > 0U) {
            void* slot21 = g_slot21Alloc.load(std::memory_order_acquire);
            if (slot21 != nullptr && self != slot21) {
                const std::uint32_t regId = *reinterpret_cast<const std::uint32_t*>(
                    reinterpret_cast<const std::uint8_t*>(self) + addr::kAllocOffRegId);
                const std::uint64_t exclMask = g_excludedRegIdMask.load(std::memory_order_acquire);
                if (regId < 64U && (exclMask & (1ULL << regId)) == 0ULL) {
                    self = slot21;
                    g_sideAllocsRedirected.fetch_add(1U, std::memory_order_relaxed);
                }
            }
        } else if (GetInResourceLoadDepth(f) > 0U || GetSideArenaDepth(f) > 0U) {
            void* slot21 = g_slot21Alloc.load(std::memory_order_acquire);
            if (slot21 != nullptr && self != slot21) {
                const std::uint32_t regId = *reinterpret_cast<const std::uint32_t*>(
                    reinterpret_cast<const std::uint8_t*>(self) + addr::kAllocOffRegId);
                const std::uint32_t slot15Reg = g_slot15RegId.load(std::memory_order_acquire);
                const bool redirSpeedTreeRes  = (GetInResourceLoadDepth(f) > 0U && regId == slot15Reg);
                const std::uint64_t noRedirMask = g_noSideRedirRegIdMask.load(std::memory_order_acquire);
                const bool redirSide = (GetSideArenaDepth(f) > 0U && regId < 64U && (noRedirMask & (1ULL << regId)) == 0ULL);
                if (redirSpeedTreeRes || redirSide) {
                    self = slot21;
                    g_sideAllocsRedirected.fetch_add(1U, std::memory_order_relaxed);
                }
            }
        }
    }
    ScopedAllocRecursion rec;
    return g_hkAllocFromShard.Original<MtScalableAlloc7Fn>()(self, size, shardIdx, a4, a5, a6, a7);
}

void* __fastcall Detour_AkAllocHook(std::size_t size) noexcept {
    ScopedAllocBarrier barrier;
    void* slot22 = g_slot22Alloc.load(std::memory_order_acquire);
    if (slot22 != nullptr) {
        ScopedAllocRecursion rec;
        g_akAllocsRedirected.fetch_add(1U, std::memory_order_relaxed);
        // Call vft+0x38 (AllocTagged @ 0x1421F2BB0) directly on Slot 0x22 — identical to vft+0x48 (0x1413A6B60)!
        return g_hkAllocTagged.Original<MtScalableAlloc7Fn>()(slot22, size, 0x10U, 0U, 0U, 0U, 0U);
    }
    return g_hkAkAlloc.Original<AkAllocFn>()(size);
}

void __fastcall Detour_AkFreeHook(void* ptr) noexcept {
    if (!ptr) return;
    ScopedAllocBarrier barrier;
    void* slot22 = g_slot22Alloc.load(std::memory_order_acquire);
    if (slot22 != nullptr) {
        // Detour_MtScalableFree still verifies chunk header true owner in O(1).
        Detour_MtScalableFree(slot22, ptr);
        return;
    }
    g_hkAkFree.Original<AkFreeFn>()(ptr);
}

// ---- Boot Singleton & Non-Sim Thread Scopes -> Slot 0x21 ----

using SRenderInitFn = void (__fastcall *)(
    void* self, std::uint64_t a2, std::uint64_t a3, float a4, std::uint8_t a5, std::uint8_t a6);
void __fastcall Detour_SRenderInit(void* self, std::uint64_t a2, std::uint64_t a3, float a4, std::uint8_t a5, std::uint8_t a6) noexcept {
    ScopedSideArena scope;
    // Check canonical DX12 flag (same byte read by sRender::IsD3D12 @ 0x1424E9630)
    const std::uint8_t d3d12Byte = *reinterpret_cast<const std::uint8_t*>(g_exeBase + addr::kRvaIsD3D12Byte);
    if (d3d12Byte != 0U) {
        g_isD3D12.store(true, std::memory_order_release);
        DisarmQuarantineForD3D12();
        EmitBootDiag(kBootDiagWarn, "DX12 detected at sRender::init: quarantine disarmed (pass-through)");
    }
    g_hkSRenderInit.Original<SRenderInitFn>()(self, a2, a3, a4, a5, a6);
    // Re-check post-init in case sRender::init updated IsD3D12
    if (*reinterpret_cast<const std::uint8_t*>(g_exeBase + addr::kRvaIsD3D12Byte) != 0U) {
        g_isD3D12.store(true, std::memory_order_release);
        DisarmQuarantineForD3D12();
    }
}

using OperatorNew2Fn = void* (__fastcall *)(std::size_t size, std::uint32_t align);
void* __fastcall Detour_SMhRenderNew(std::size_t size, std::uint32_t align) noexcept {
    g_sMhRenderSize.store(size, std::memory_order_release);
    ScopedSideArena scope;
    return g_hkSMhRenderNew.Original<OperatorNew2Fn>()(size, align);
}

using SMhRenderCtorFn = void* (__fastcall *)(
    void* self, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4,
    std::uint64_t a5, std::uint64_t a6, std::uint64_t a7, std::uint64_t a8,
    std::uint64_t a9, std::uint64_t a10, std::uint64_t a11);
void* __fastcall Detour_SMhRenderCtor(void* self, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4,
                                      std::uint64_t a5, std::uint64_t a6, std::uint64_t a7, std::uint64_t a8,
                                      std::uint64_t a9, std::uint64_t a10, std::uint64_t a11) noexcept {
    // Routes sMhRender's 50MB+2MB+4MB draw command buffers cleanly into Slot 0x21 (prevents Slot 0x0B rollback corruption!)
    ScopedSideArena scope;
    return g_hkSMhRenderCtor.Original<SMhRenderCtorFn>()(self, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11);
}

void* __fastcall Detour_SShaderNew(std::size_t size, std::uint32_t align) noexcept {
    ScopedSideArena scope;
    return g_hkSShaderNew.Original<OperatorNew2Fn>()(size, align);
}

using SShaderCtorFn = void* (__fastcall *)(void* self, std::uint64_t a2, std::uint64_t a3);
void* __fastcall Detour_SShaderCtor(void* self, std::uint64_t a2, std::uint64_t a3) noexcept {
    // Routes sShader's m_techniquePool ([+0x2508]) & internal buffers into Slot 0x21 so
    // rolling back Slot 0x0B never zeroes cached shader technique entries referenced by Slot 0x12 Materials!
    ScopedSideArena scope;
    return g_hkSShaderCtor.Original<SShaderCtorFn>()(self, a2, a3);
}

using SShaderLoadPkgFn = void (__fastcall *)(void* self, void* path, std::uint32_t mode);
void __fastcall Detour_SShaderLoadPkg(void* self, void* path, std::uint32_t mode) noexcept {
    ScopedSideArena scope;
    g_hkSShaderLoadPkg.Original<SShaderLoadPkgFn>()(self, path, mode);
}

using SShaderGetTechFn = void* (__fastcall *)(void* self, std::uint32_t shaderIdx, std::uint16_t layoutIdx);
void* __fastcall Detour_SShaderGetTech(void* self, std::uint32_t shaderIdx, std::uint16_t layoutIdx) noexcept {
    // Keeps lazy CreateInputLayoutD3D11 + technique cache permanent across rollbacks (Slot 0x21 + skips quarantine)
    ScopedSideArena scope;
    return g_hkSShaderGetTech.Original<SShaderGetTechFn>()(self, shaderIdx, layoutIdx);
}

using SShaderMap2B00InsertFn = void* (__fastcall *)(void* mapPtr, void* outPair, const void* keyVal);
void* __fastcall Detour_SShaderMap2B00Insert(void* mapPtr, void* outPair, const void* keyVal) noexcept {
    // Routes sShader+0x2B00 lazy std::map<uint32_t,uint32_t> RB-tree node allocs (genericAlloc(0x28))
    // into Slot 0x21 so rewinding Slot 0x01 never zeroes live nodes linked into sShader+0x2B00 (0x1423D5AE2).
    ScopedSideArena scope;
    return g_hkSShaderMap2B00Insert.Original<SShaderMap2B00InsertFn>()(mapPtr, outPair, keyVal);
}

using SShaderMap2AE8LookupFn = void* (__fastcall *)(void* outDesc, const void* shaderObj, std::uint32_t paramIdx);
void* __fastcall Detour_SShaderMap2AE8Lookup(void* outDesc, const void* shaderObj, std::uint32_t paramIdx) noexcept {
    // Routes sShader+0x2AE8 lazy std::map<uint64_t,ShaderParamDesc> RB-tree node allocs (genericAlloc(0x38))
    // into Slot 0x21 so rewinding Slot 0x01 never zeroes live nodes linked into sShader+0x2AE8.
    ScopedSideArena scope;
    return g_hkSShaderMap2AE8Lookup.Original<SShaderMap2AE8LookupFn>()(outDesc, shaderObj, paramIdx);
}

void* __fastcall Detour_SMhResourceNew(std::size_t size, std::uint32_t align) noexcept {
    ScopedSideArena scope;
    return g_hkSMhResourceNew.Original<OperatorNew2Fn>()(size, align);
}

using NewInstance0Fn = void* (__fastcall *)(void* dti);
void* __fastcall Detour_SMhResourceNewInstance(void* dti) noexcept {
    ScopedSideArena scope;
    return g_hkSMhResourceNewInst.Original<NewInstance0Fn>()(dti);
}

using SMhResourceCtorFn = void* (__fastcall *)(
    void* self, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4, std::uint32_t a5);
void* __fastcall Detour_SMhResourceCtor(void* self, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4, std::uint32_t a5) noexcept {
    ScopedSideArena scope;
    return g_hkSMhResourceCtor.Original<SMhResourceCtorFn>()(self, a2, a3, a4, a5);
}

void* __fastcall Detour_SMhNetworkNew(std::size_t size, std::uint32_t align) noexcept {
    g_sMhNetworkSize.store(size, std::memory_order_release);
    ScopedSideArena scope;
    return g_hkSMhNetworkNew.Original<OperatorNew2Fn>()(size, align);
}

using Ctor2Fn = void* (__fastcall *)(void* self, void* cfg);
void* __fastcall Detour_SMhNetworkCtor(void* self, void* cfg) noexcept {
    ScopedSideArena scope;
    return g_hkSMhNetworkCtor.Original<Ctor2Fn>()(self, cfg);
}

using Ctor1Fn = void* (__fastcall *)(void* self);
void* __fastcall Detour_SSteamClanCtor(void* self) noexcept {
    ScopedSideArena scope;
    return g_hkSSteamClanCtor.Original<Ctor1Fn>()(self);
}

void* __fastcall Detour_SSteamInventoryCtor(void* self) noexcept {
    ScopedSideArena scope;
    return g_hkSSteamInventoryCtor.Original<Ctor1Fn>()(self);
}

void* __fastcall Detour_CWwiseWorkerNew(std::size_t size, std::uint32_t align) noexcept {
    // ONLY the cWwiseUpdateThread::WorkerThread object itself goes to Slot 0x21;
    // cWwiseUpdateThread's runtime Slot 0x03 MtArray allocs remain in Slot 0x03!
    ScopedSideArena scope;
    return g_hkCWwiseWorkerNew.Original<OperatorNew2Fn>()(size, align);
}

using Void0Fn = void (__fastcall *)();
void __fastcall Detour_NAsyncReaderInit() noexcept {
    ScopedAkSdkArena scope;
    g_hkNAsyncReaderInit.Original<Void0Fn>()();
}

using AsyncReaderWorkerFn = std::uint32_t (__fastcall *)(void* worker, void* mgr);
std::uint32_t __fastcall Detour_NAsyncReaderWorkerRun(void* worker, void* mgr) noexcept {
    ScopedAkSdkArena scope;
    return g_hkNAsyncReaderWorkerRun.Original<AsyncReaderWorkerFn>()(worker, mgr);
}

using AsyncReaderPushReqFn = void (__fastcall *)(void* mgr, void* req);
void __fastcall Detour_NAsyncReaderPushRequest(void* mgr, void* req) noexcept {
    // Covers BOTH cAsyncReader::QueueRead overloads (`0x1424FDDA0` and `0x1424FDEC0`) so
    // `MtArray::grow @ 0x140249B70` inside `nAsyncReader::Manager::pushRequest` ALWAYS allocates
    // in Slot 0x22 (`AK_SDK`) rather than watched sim RAM.
    ScopedAkSdkArena scope;
    g_hkNAsyncReaderPushRequest.Original<AsyncReaderPushReqFn>()(mgr, req);
}

using AsyncReaderQueueFn = std::uint64_t (__fastcall *)(void* reader, std::uint64_t a2, std::uint32_t a3, void* a4);
std::uint64_t __fastcall Detour_CAsyncReaderQueueRead(void* reader, std::uint64_t a2, std::uint32_t a3, void* a4) noexcept {
    ScopedAkSdkArena scope;
    return g_hkCAsyncReaderQueueRead.Original<AsyncReaderQueueFn>()(reader, a2, a3, a4);
}

using WwiseLibInitIoFn = std::uint32_t (__fastcall *)(void* self, void* cfg, void* a3);
std::uint32_t __fastcall Detour_SWwiseLibInitIO(void* self, void* cfg, void* a3) noexcept {
    ScopedAkSdkArena scope;
    return g_hkSWwiseLibInitIO.Original<WwiseLibInitIoFn>()(self, cfg, a3);
}

using WwiseFileOpenFn = std::uint32_t (__fastcall *)(void* self, void* name, std::uint64_t mode, void* flags, void* outSync, void* outDesc);
std::uint32_t __fastcall Detour_WwiseFileListOpen(void* self, void* name, std::uint64_t mode, void* flags, void* outSync, void* outDesc) noexcept {
    ScopedAkSdkArena scope;
    return g_hkWwiseFileListOpen.Original<WwiseFileOpenFn>()(self, name, mode, flags, outSync, outDesc);
}

using Ptr0Fn = void* (__fastcall *)();
void* __fastcall Detour_CWwiseStreamFileNew() noexcept {
    ScopedAkSdkArena scope;
    return g_hkCWwiseStreamFileNew.Original<Ptr0Fn>()();
}

void* __fastcall Detour_SWwiseLibNew(std::size_t size, std::uint32_t align) noexcept {
    // Pure AK callback/IO wrapper (0xB0 B): isolate out of watched Slot 0x14 into Slot 0x22.
    ScopedAkSdkArena scope;
    return g_hkSWwiseLibNew.Original<OperatorNew2Fn>()(size, align);
}

void* __fastcall Detour_SWwiseDriverNew(std::size_t size, std::uint32_t align) noexcept {
    // Embeds `cWwiseUpdateThread` (+0x38..+0x69, live CS + mPendingWake/mWorkerRunning) + 5 bank/pkg CSs:
    // isolate out of watched Slot 0x14 into Slot 0x22 so ungated WwiseUpdateThread writes never dirty
    // Slot 0x14 Chunk 0 Page 0 and rollbacks can never clobber its live CS or mWorkerRunning flag.
    ScopedAkSdkArena scope;
    return g_hkSWwiseDriverNew.Original<OperatorNew2Fn>()(size, align);
}

using CWwiseUpdateThreadInitFn = std::uint64_t (__fastcall *)(
    void* self, std::uint64_t a2, std::uint64_t a3, std::uint64_t a4,
    std::uint64_t a5, std::uint64_t a6, std::uint8_t a7);
std::uint64_t __fastcall Detour_CWwiseUpdateThreadInit(void*         self,
                                                       std::uint64_t a2,
                                                       std::uint64_t a3,
                                                       std::uint64_t a4,
                                                       std::uint64_t a5,
                                                       std::uint64_t a6,
                                                       std::uint8_t  a7) noexcept {
    // Isolates Queue1..4 backing arrays (`genericAlloc`), WwiseWorkerThread, and WwiseUpdateThread MtThread
    // into Slot 0x22 so ungated AK::EventMgrThread/WwiseUpdateThread writes never touch watched Slot 0x01.
    ScopedAkSdkArena scope;
    return g_hkCWwiseUpdateThreadInit.Original<CWwiseUpdateThreadInitFn>()(self, a2, a3, a4, a5, a6, a7);
}

using ThreadProc1Fn = std::uint32_t (__fastcall *)(void* param);
std::uint32_t __fastcall Detour_RenderingThread(void* param) noexcept {
    ScopedSideArena scope;
    return g_hkRenderingThread.Original<ThreadProc1Fn>()(param);
}

std::uint32_t __fastcall Detour_RenderDestroyThread(void* param) noexcept {
    // Dedicated sMhRender async mDestroyQueue worker (`0x142298560`): must stay in SideArena so
    // async destructors (`~Material` -> child releases) never re-enter `g_releases[]` or watched RAM!
    ScopedSideArena scope;
    return g_hkRenderDestroyThread.Original<ThreadProc1Fn>()(param);
}

std::uint32_t __fastcall Detour_StreamThread(void* param) noexcept {
    ScopedSideArena scope;
    return g_hkStreamThread.Original<ThreadProc1Fn>()(param);
}

using StreamLoopFn = std::uint64_t (__fastcall *)(void* a1, std::uint8_t a2, std::uint8_t a3, std::uint64_t a4);
std::uint64_t __fastcall Detour_StreamLoop(void* a1, std::uint8_t a2, std::uint8_t a3, std::uint64_t a4) noexcept {
    ScopedSideArena scope;
    return g_hkStreamLoop.Original<StreamLoopFn>()(a1, a2, a3, a4);
}

using MonitorThreadFn = std::uint64_t (__fastcall *)(void* sMhResource);
std::uint64_t __fastcall Detour_ResourceMonitorThread(void* sMhResource) noexcept {
    // Periodic 1s sMhResource background worker calling genericAlloc -> must stay in Slot 0x21 (never touch Slot 0x01!)
    ScopedSideArena scope;
    return g_hkResourceMonitorThread.Original<MonitorThreadFn>()(sMhResource);
}

using AsyncLoaderLoopFn = std::uint32_t (__fastcall *)(void* sMhResource, std::uint32_t threadIdx);
std::uint32_t __fastcall Detour_ResourceQueue1Loop(void* sMhResource, std::uint32_t threadIdx) noexcept {
    // Pillar 1: Async Resource Loader Queue 1 worker (0x1422255F0) -> ScopedSideArena ensures
    // ShouldTrack()==false so cleanup cResource::release @ 0x142225850 balances TryLoadFile2's inline inc 1:1!
    ScopedSideArena scope;
    return g_hkResourceQueue1Loop.Original<AsyncLoaderLoopFn>()(sMhResource, threadIdx);
}

std::uint32_t __fastcall Detour_ResourceQueue2Loop(void* sMhResource, std::uint32_t threadIdx) noexcept {
    // Pillar 1: Async Resource Loader Queue 2 worker (0x142220F40, sTicketManager flags & 0x4000) -> ScopedSideArena!
    ScopedSideArena scope;
    return g_hkResourceQueue2Loop.Original<AsyncLoaderLoopFn>()(sMhResource, threadIdx);
}

using ReloadFileFn = std::uint64_t (__fastcall *)(void* a1, void* a2, void* a3, std::uint8_t a4, std::uint8_t a5);
std::uint64_t __fastcall Detour_ResourceReloadFile(void* a1, void* a2, void* a3, std::uint8_t a4, std::uint8_t a5) noexcept {
    // Pillar 1: Protect all nDraw::* constructed inside sMhResource::ReloadFile from Pass 2 teardown
    // and route Slot 0x15 rSpeedTree allocations to Slot 0x21!
    ScopedResourceLoad scope;
    return g_hkResourceReloadFile.Original<ReloadFileFn>()(a1, a2, a3, a4, a5);
}

std::uint32_t __fastcall Detour_OutlineFontThread(void* param) noexcept {
    ScopedForceSideArena scope;
    return g_hkOutlineFontThread.Original<ThreadProc1Fn>()(param);
}

void* __fastcall Detour_OutlineFontNewInst(void* dti) noexcept {
    ScopedForceSideArena scope;
    return g_hkOutlineFontNewInst.Original<NewInstance0Fn>()(dti);
}

void* __fastcall Detour_OutlineFontOpNew(std::size_t size, std::uint32_t align) noexcept {
    ScopedForceSideArena scope;
    return g_hkOutlineFontOpNew.Original<OperatorNew2Fn>()(size, align);
}

void* __fastcall Detour_OutlineFontCtor(void* self) noexcept {
    ScopedForceSideArena scope;
    return g_hkOutlineFontCtor.Original<Ctor1Fn>()(self);
}

using Void1Fn = void (__fastcall *)(void* self);
void __fastcall Detour_OutlineFontUpdate(void* self) noexcept {
    ScopedForceSideArena scope;
    g_hkOutlineFontUpdate.Original<Void1Fn>()(self);
}

void* __fastcall Detour_OutlineFontElemOpNew(std::size_t size, std::uint32_t align) noexcept {
    ScopedForceSideArena scope;
    return g_hkOutlineFontElemOpNew.Original<OperatorNew2Fn>()(size, align);
}

using OutlineFontElemCtorFn = void* (__fastcall *)(
    void* self, void* a2, void* a3, std::uint32_t a4, std::uint32_t a5);
void* __fastcall Detour_OutlineFontElemCtor(void* self, void* a2, void* a3, std::uint32_t a4, std::uint32_t a5) noexcept {
    ScopedForceSideArena scope;
    return g_hkOutlineFontElemCtor.Original<OutlineFontElemCtorFn>()(self, a2, a3, a4, a5);
}

std::uint32_t __fastcall Detour_DistanceFieldThread(void* param) noexcept {
    ScopedForceSideArena scope;
    return g_hkDistanceFieldThread.Original<ThreadProc1Fn>()(param);
}

void* __fastcall Detour_DistanceFieldNewInst(void* dti) noexcept {
    ScopedForceSideArena scope;
    return g_hkDistanceFieldNewInst.Original<NewInstance0Fn>()(dti);
}

void* __fastcall Detour_DistanceFieldOpNew(std::size_t size, std::uint32_t align) noexcept {
    ScopedForceSideArena scope;
    return g_hkDistanceFieldOpNew.Original<OperatorNew2Fn>()(size, align);
}

void* __fastcall Detour_DistanceFieldCtor(void* self) noexcept {
    ScopedForceSideArena scope;
    return g_hkDistanceFieldCtor.Original<Ctor1Fn>()(self);
}

void __fastcall Detour_DistanceFieldUpdate(void* self) noexcept {
    ScopedForceSideArena scope;
    g_hkDistanceFieldUpdate.Original<Void1Fn>()(self);
}

void* __fastcall Detour_NGuiTextureAtlasOpNew(std::size_t size, std::uint32_t align) noexcept {
    ScopedForceSideArena scope;
    return g_hkNGuiTextureAtlasOpNew.Original<OperatorNew2Fn>()(size, align);
}

using TextureAtlasCtorFn = void* (__fastcall *)(
    void* self, std::uint32_t w, std::uint32_t h, std::uint32_t fmt, std::uint32_t pad);
void* __fastcall Detour_NGuiTextureAtlasCtor(void* self, std::uint32_t w, std::uint32_t h,
                                             std::uint32_t fmt, std::uint32_t pad) noexcept {
    ScopedForceSideArena scope;
    return g_hkNGuiTextureAtlasCtor.Original<TextureAtlasCtorFn>()(self, w, h, fmt, pad);
}

using FontMgrPoolInsertFn = void (__fastcall *)(void* vec, void* pos, const void* val);
void __fastcall Detour_FontMgrPoolInsert(void* vec, void* pos, const void* val) noexcept {
    ScopedForceSideArena scope;
    g_hkFontMgrPoolInsert.Original<FontMgrPoolInsertFn>()(vec, pos, val);
}

using FontMgrVecGrowFn = void* (__fastcall *)(void* vec, void* pos, const void* val);
void* __fastcall Detour_FontMgrVecGrow(void* vec, void* pos, const void* val) noexcept {
    ScopedForceSideArena scope;
    return g_hkFontMgrVecGrow.Original<FontMgrVecGrowFn>()(vec, pos, val);
}

using FontMgrVecReserveFn = void (__fastcall *)(void* vec, std::size_t cap);
void __fastcall Detour_FontMgrVecReserve(void* vec, std::size_t cap) noexcept {
    ScopedForceSideArena scope;
    g_hkFontMgrVecReserve.Original<FontMgrVecReserveFn>()(vec, cap);
}

// R4: Runtime cRenderScene / SwapChain / nDraw::Texture rebuilds.
// Wrapping both with ScopedSideArena + ScopedResourceLoad guarantees:
//   1. Any cRenderScene / sub-filter / monitor-info helper allocs route into excluded Slot 0x21
//      (matching Detour_SRenderInit), while nDraw::Texture/Base stay in excluded Slot 0x12.
//   2. ShouldTrack()==false AND IsInResourceLoad()==true so newly recreated RTs/TSAO textures
//      NEVER enter g_births (preventing rollback teardown while excluded cRenderScene still
//      holds live pointers to them).
//   3. On normal frames of sRender::update (all trigger flags 0), zero allocations occur and
//      unconditional wrapping avoids any TOCTOU window if flags flip concurrently or mid-function.
void __fastcall Detour_SRenderUpdate(void* self) noexcept {
    ScopedSideArena    sideScope;
    ScopedResourceLoad resScope;
    g_hkSRenderUpdate.Original<Void1Fn>()(self);
}

using SSceneRebuildRTsFn = void (__fastcall *)(void* self, std::uint8_t value);
void __fastcall Detour_SSceneRebuildRenderTargets(void* self, std::uint8_t value) noexcept {
    ScopedSideArena    sideScope;
    ScopedResourceLoad resScope;
    g_hkSSceneRebuildRenderTargets.Original<SSceneRebuildRTsFn>()(self, value);
}

void AppendLiveSingleton(MhwTasBootRegion* outRegions,
                         std::uint32_t     cap,
                         std::uint32_t&    ioCount,
                         std::uintptr_t    ptrGlobalRva,
                         std::size_t       byteSize,
                         const char*       label) noexcept {
    if (!g_exeBase || byteSize == 0U) return;
    const auto instPtr = *reinterpret_cast<const std::uintptr_t*>(g_exeBase + ptrGlobalRva);
    if (instPtr < 0x10000ULL) return;
    if (outRegions && ioCount < cap) {
        MhwTasBootRegion& r = outRegions[ioCount];
        r.base     = instPtr;
        r.size     = byteSize;
        r.slotId   = kInvalidSlot;
        r.kind     = kBootRegionLiveSingleton;
        r.flags    = kBootRegionFlagCommitted;
        r.reserved = 0U;
        std::memset(r.tag, 0, sizeof(r.tag));
        std::size_t i = 0U;
        for (; i + 1U < sizeof(r.tag) && label[i] != '\0'; ++i) r.tag[i] = label[i];
        r.tag[i] = '\0';
    }
    ++ioCount;
}

} // namespace

bool InitSegregationTls() noexcept {
    for (std::uint32_t i = 0U; i < 64U; ++i) {
        g_regIdToSlot[i].store(kInvalidSlot, std::memory_order_relaxed);
    }
    if (g_tlsFlagsSlot == TLS_OUT_OF_INDEXES) {
        g_tlsFlagsSlot = ::TlsAlloc();
    }
    if (g_tlsCResBirthSlot == TLS_OUT_OF_INDEXES) {
        g_tlsCResBirthSlot = ::TlsAlloc();
    }
    return g_tlsFlagsSlot != TLS_OUT_OF_INDEXES && g_tlsCResBirthSlot != TLS_OUT_OF_INDEXES;
}

bool InstallSegregationHooks(std::uintptr_t exeBase,
                             std::uint32_t& ioHooksMask,
                             char*          errBuf,
                             std::size_t    errCap) noexcept {
    g_exeBase = exeBase;

    // Pre-allocate isolated 128 KB non-watched OS slab BEFORE setDefaultAppAllocator runs
    // so ALL allocator headers sit outside Slot 0x01.
    if (!g_bootHeaderPage) {
        g_bootHeaderPage = ::VirtualAlloc(nullptr, kBootHeaderPageSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }

    struct HookBind {
        addr::BootHookId id;
        BootDetour*      detour;
        AnyFn            fn;
        bool             required;
    };

    const HookBind binds[] = {
        { addr::kBhSetDefaultAppAllocator,  &g_hkSetDefaultAppAlloc,  &Detour_SetDefaultAppAllocator,  true  },
        { addr::kBhAllocMtHeader,           &g_hkAllocMtHeader,       &Detour_AllocMtHeader,           true  },
        { addr::kBhMtVirtualAlloc,          &g_hkMtVirtualAlloc,      &Detour_MtVirtualAlloc,          true  },
        { addr::kBhMtVirtualFreeDecommit,   &g_hkMtVirtualFreeDecommit,&Detour_MtVirtualFreeDecommit,  true  },
        { addr::kBhMtVirtualFreeRelease,    &g_hkMtVirtualFreeRelease,&Detour_MtVirtualFreeRelease,    true  },
        { addr::kBhMtScalableFree,          &g_hkMtScalableFree,      &Detour_MtScalableFree,          true  },
        { addr::kBhGenericAlloc,            &g_hkGenericAlloc,        &Detour_GenericAlloc,            true  },
        { addr::kBhMtScalableAllocTagged,   &g_hkAllocTagged,         &Detour_AllocTagged,             true  },
        { addr::kBhMtScalableAllocFromShard,&g_hkAllocFromShard,      &Detour_AllocFromShard,          true  },
        { addr::kBhAkAllocHook,             &g_hkAkAlloc,             &Detour_AkAllocHook,             true  },
        { addr::kBhAkFreeHook,              &g_hkAkFree,              &Detour_AkFreeHook,              true  },
        { addr::kBhSRenderInit,             &g_hkSRenderInit,         &Detour_SRenderInit,             true  },
        { addr::kBhSMhRenderNew,            &g_hkSMhRenderNew,        &Detour_SMhRenderNew,            false },
        { addr::kBhSMhRenderCtor,           &g_hkSMhRenderCtor,       &Detour_SMhRenderCtor,           true  },
        { addr::kBhSShaderNew,              &g_hkSShaderNew,          &Detour_SShaderNew,              true  },
        { addr::kBhSShaderCtor,             &g_hkSShaderCtor,         &Detour_SShaderCtor,             true  },
        { addr::kBhSShaderLoadPkg,          &g_hkSShaderLoadPkg,      &Detour_SShaderLoadPkg,          true  },
        { addr::kBhSShaderGetTech,          &g_hkSShaderGetTech,      &Detour_SShaderGetTech,          true  },
        { addr::kBhSShaderMap2B00Insert,    &g_hkSShaderMap2B00Insert,&Detour_SShaderMap2B00Insert,    true  },
        { addr::kBhSShaderMap2AE8Lookup,    &g_hkSShaderMap2AE8Lookup,&Detour_SShaderMap2AE8Lookup,    true  },
        { addr::kBhSMhResourceNew,          &g_hkSMhResourceNew,      &Detour_SMhResourceNew,          false },
        { addr::kBhSMhResourceNewInstance,  &g_hkSMhResourceNewInst,  &Detour_SMhResourceNewInstance,  false },
        { addr::kBhSMhResourceCtor,         &g_hkSMhResourceCtor,     &Detour_SMhResourceCtor,         false },
        { addr::kBhSMhNetworkNew,           &g_hkSMhNetworkNew,       &Detour_SMhNetworkNew,           false },
        { addr::kBhSMhNetworkCtor,          &g_hkSMhNetworkCtor,      &Detour_SMhNetworkCtor,          false },
        { addr::kBhSSteamClanCtor,          &g_hkSSteamClanCtor,      &Detour_SSteamClanCtor,          false },
        { addr::kBhSSteamInventoryCtor,     &g_hkSSteamInventoryCtor, &Detour_SSteamInventoryCtor,     false },
        { addr::kBhCWwiseWorkerNew,         &g_hkCWwiseWorkerNew,     &Detour_CWwiseWorkerNew,         false },
        { addr::kBhNAsyncReaderInit,        &g_hkNAsyncReaderInit,    &Detour_NAsyncReaderInit,        true  },
        { addr::kBhNAsyncReaderWorkerRun,   &g_hkNAsyncReaderWorkerRun,&Detour_NAsyncReaderWorkerRun,  true  },
        { addr::kBhNAsyncReaderPushRequest, &g_hkNAsyncReaderPushRequest,&Detour_NAsyncReaderPushRequest,true },
        { addr::kBhCAsyncReaderQueueRead,   &g_hkCAsyncReaderQueueRead,&Detour_CAsyncReaderQueueRead,  true  },
        { addr::kBhSWwiseLibInitIO,         &g_hkSWwiseLibInitIO,     &Detour_SWwiseLibInitIO,         true  },
        { addr::kBhWwiseFileListOpen,       &g_hkWwiseFileListOpen,   &Detour_WwiseFileListOpen,       true  },
        { addr::kBhCWwiseStreamFileNew,     &g_hkCWwiseStreamFileNew, &Detour_CWwiseStreamFileNew,     false },
        { addr::kBhSWwiseLibNew,            &g_hkSWwiseLibNew,        &Detour_SWwiseLibNew,            true  },
        { addr::kBhSWwiseDriverNew,         &g_hkSWwiseDriverNew,     &Detour_SWwiseDriverNew,         true  },
        { addr::kBhCWwiseUpdateThreadInit,  &g_hkCWwiseUpdateThreadInit, &Detour_CWwiseUpdateThreadInit, true },
        { addr::kBhRenderingThread,         &g_hkRenderingThread,     &Detour_RenderingThread,         false },
        { addr::kBhRenderDestroyThread,     &g_hkRenderDestroyThread, &Detour_RenderDestroyThread,     false },
        { addr::kBhSMhResourceStreamThread,  &g_hkStreamThread,          &Detour_StreamThread,          false },
        { addr::kBhSMhResourceStreamLoop,    &g_hkStreamLoop,            &Detour_StreamLoop,            false },
        { addr::kBhSMhResourceMonitorThread, &g_hkResourceMonitorThread, &Detour_ResourceMonitorThread, true  },
        { addr::kBhSMhResourceQueue1Loop,    &g_hkResourceQueue1Loop,    &Detour_ResourceQueue1Loop,    true  },
        { addr::kBhSMhResourceQueue2Loop,    &g_hkResourceQueue2Loop,    &Detour_ResourceQueue2Loop,    true  },
        { addr::kBhSMhResourceReloadFile,    &g_hkResourceReloadFile,    &Detour_ResourceReloadFile,    true  },
        { addr::kBhOutlineFontThread,        &g_hkOutlineFontThread,     &Detour_OutlineFontThread,     true  },
        { addr::kBhOutlineFontNewInst,       &g_hkOutlineFontNewInst,    &Detour_OutlineFontNewInst,    true  },
        { addr::kBhOutlineFontOpNew,         &g_hkOutlineFontOpNew,      &Detour_OutlineFontOpNew,      true  },
        { addr::kBhOutlineFontCtor,          &g_hkOutlineFontCtor,       &Detour_OutlineFontCtor,       true  },
        { addr::kBhOutlineFontUpdate,        &g_hkOutlineFontUpdate,     &Detour_OutlineFontUpdate,     true  },
        { addr::kBhOutlineFontElemOpNew,     &g_hkOutlineFontElemOpNew,  &Detour_OutlineFontElemOpNew,  true  },
        { addr::kBhOutlineFontElemCtor,      &g_hkOutlineFontElemCtor,   &Detour_OutlineFontElemCtor,   true  },
        { addr::kBhDistanceFieldThread,      &g_hkDistanceFieldThread,   &Detour_DistanceFieldThread,   true  },
        { addr::kBhDistanceFieldNewInst,     &g_hkDistanceFieldNewInst,  &Detour_DistanceFieldNewInst,  true  },
        { addr::kBhDistanceFieldOpNew,       &g_hkDistanceFieldOpNew,    &Detour_DistanceFieldOpNew,    true  },
        { addr::kBhDistanceFieldCtor,        &g_hkDistanceFieldCtor,     &Detour_DistanceFieldCtor,     true  },
        { addr::kBhDistanceFieldUpdate,      &g_hkDistanceFieldUpdate,   &Detour_DistanceFieldUpdate,   true  },
        { addr::kBhNGuiTextureAtlasOpNew,    &g_hkNGuiTextureAtlasOpNew, &Detour_NGuiTextureAtlasOpNew, true  },
        { addr::kBhNGuiTextureAtlasCtor,     &g_hkNGuiTextureAtlasCtor,  &Detour_NGuiTextureAtlasCtor,  true  },
        { addr::kBhFontMgrPoolInsert,        &g_hkFontMgrPoolInsert,     &Detour_FontMgrPoolInsert,     true  },
        { addr::kBhFontMgrVecGrow,           &g_hkFontMgrVecGrow,        &Detour_FontMgrVecGrow,        true  },
        { addr::kBhFontMgrVecReserve,        &g_hkFontMgrVecReserve,     &Detour_FontMgrVecReserve,     true  },
        { addr::kBhSRenderUpdate,            &g_hkSRenderUpdate,         &Detour_SRenderUpdate,         true  },
        { addr::kBhSSceneRebuildRenderTargets,&g_hkSSceneRebuildRenderTargets,&Detour_SSceneRebuildRenderTargets, true }
    };

    for (const auto& b : binds) {
        const auto& spec = addr::kBootHookSpecs[b.id];
        if (!b.detour->Install(exeBase + spec.rva, spec.prologue, spec.patchLen, b.fn, errBuf, errCap)) {
            if (b.required) return false;
            continue;
        }
        if (b.id < 32U) {
            ioHooksMask |= (1U << static_cast<std::uint32_t>(b.id));
        }
    }
    return true;
}

void __fastcall Api_EnterSideArena() noexcept {
    std::uint64_t f = LoadTlsFlags();
    const std::uint8_t d = GetSideArenaDepth(f);
    if (d < 255U) {
        f = (f & ~0xFFULL) | static_cast<std::uint64_t>(d + 1U);
        StoreTlsFlags(f);
    }
}

void __fastcall Api_LeaveSideArena() noexcept {
    std::uint64_t f = LoadTlsFlags();
    const std::uint8_t d = GetSideArenaDepth(f);
    if (d > 0U) {
        f = (f & ~0xFFULL) | static_cast<std::uint64_t>(d - 1U);
        StoreTlsFlags(f);
    }
}

bool __fastcall Api_BeginRestoreBarrier(std::uint32_t timeoutMs) noexcept {
    const std::uint32_t tid = ::GetCurrentThreadId();
    g_restoreBarrierTid.store(tid, std::memory_order_release);
    g_restoreBarrierArmed.store(true, std::memory_order_seq_cst);
    const std::uint64_t deadline = ::GetTickCount64() + static_cast<std::uint64_t>(timeoutMs);
    while (TotalRestoreInFlight() > 0) {
        if (::GetTickCount64() >= deadline) {
            g_restoreBarrierArmed.store(false, std::memory_order_release);
            g_restoreBarrierTid.store(0U, std::memory_order_release);
            return false;
        }
        ::Sleep(0);
    }
    return true;
}

void __fastcall Api_EndRestoreBarrier() noexcept {
    g_restoreBarrierArmed.store(false, std::memory_order_release);
    g_restoreBarrierTid.store(0U, std::memory_order_release);
}

void __fastcall Api_CommitCaptureEpoch(std::uint32_t capturedFrame) noexcept {
    ::AcquireSRWLockExclusive(&g_chunkLock);
    g_captureSerial.fetch_add(1ULL, std::memory_order_acq_rel);
    SetQuarantineFrame(capturedFrame + 1U);
    ::ReleaseSRWLockExclusive(&g_chunkLock);
}

std::uint32_t __fastcall Api_EnumWatchedRegions(MhwTasBootRegion* outRegions, std::uint32_t cap) noexcept {
    std::uint32_t count = 0U;
    ::AcquireSRWLockShared(&g_chunkLock);
    for (std::uint32_t i = 0U; i < g_chunkHighWater; ++i) {
        const TrackedChunk& c = g_chunks[i];
        if (!c.inUse || c.kind != kBootRegionSimChunk || c.freeFrame != kInvalidFrame) continue;
        if (outRegions && count < cap) {
            MhwTasBootRegion& r = outRegions[count];
            r.base     = c.base;
            r.size     = c.size;
            r.slotId   = c.slotId;
            r.kind     = c.kind;
            r.flags    = c.flags;
            r.reserved = 0U;
            FormatSlotTag(r.tag, c.slotId, c.regId);
        }
        ++count;
    }
    ::ReleaseSRWLockShared(&g_chunkLock);
    return count;
}

std::uint32_t __fastcall Api_PollDirtyPages(void** outAddrs, std::uint32_t cap, bool reset) noexcept {
    ::AcquireSRWLockShared(&g_chunkLock);

    // Fast reset-only mode (`outAddrs == nullptr && cap == 0 && reset == true`):
    // Iterates ONLY `g_watchedDense[0..g_watchedDenseCount)` (~700-1500 live watched sim chunks)!
    if (outAddrs == nullptr && cap == 0U && reset) {
        for (std::uint32_t d = 0U; d < g_watchedDenseCount; ++d) {
            const TrackedChunk& c = g_chunks[g_watchedDense[d]];
            ::ResetWriteWatch(reinterpret_cast<LPVOID>(c.base), c.size);
        }
        ::ReleaseSRWLockShared(&g_chunkLock);
        return 0U;
    }

    if (outAddrs == nullptr) {
        ::ReleaseSRWLockShared(&g_chunkLock);
        return 0xFFFFFFFFU;
    }

    std::uint32_t total    = 0U;
    bool          overflow = false;
    const DWORD   wwFlags  = reset ? WRITE_WATCH_FLAG_RESET : 0U;

    // Poll ONLY live MEM_WRITE_WATCH sim chunks via dense index list (~700-1500 entries instead of 65,536!)
    for (std::uint32_t d = 0U; d < g_watchedDenseCount; ++d) {
        const TrackedChunk& c = g_chunks[g_watchedDense[d]];

        if (total >= cap) {
            void*     probeAddr = nullptr;
            ULONG_PTR probeCnt  = 1U;
            DWORD     gran      = 0U;
            if (::GetWriteWatch(0U, reinterpret_cast<PVOID>(c.base), c.size, &probeAddr, &probeCnt, &gran) == 0 &&
                probeCnt > 0U) {
                overflow = true;
                break;
            }
            continue;
        }

        const std::uint32_t remaining = cap - total;
        ULONG_PTR           chunkCnt  = remaining;
        DWORD               gran      = 0U;
        if (::GetWriteWatch(wwFlags, reinterpret_cast<PVOID>(c.base), c.size,
                            outAddrs + total, &chunkCnt, &gran) != 0) {
            continue;
        }
        total += static_cast<std::uint32_t>(chunkCnt);

        if (chunkCnt == remaining && remaining > 0U) {
            if (reset) {
                void*     probeAddr = nullptr;
                ULONG_PTR probeCnt  = 1U;
                if (::GetWriteWatch(0U, reinterpret_cast<PVOID>(c.base), c.size, &probeAddr, &probeCnt, &gran) == 0 &&
                    probeCnt > 0U) {
                    overflow = true;
                    break;
                }
            } else {
                // Non-reset mode: `GetWriteWatch` returns dirty pages in ascending order, so probe
                // `[lastPage + pageSize, chunkEnd)` to detect any remaining dirty page in this chunk.
                const std::uintptr_t lastPage = reinterpret_cast<std::uintptr_t>(outAddrs[total - 1U]);
                const std::size_t    pageSize = (gran != 0U) ? static_cast<std::size_t>(gran) : 0x1000U;
                const std::uintptr_t chunkEnd = c.base + c.size;
                if (lastPage < c.base || lastPage >= chunkEnd) {
                    overflow = true;
                    break;
                }
                const std::uintptr_t nextBase = lastPage + pageSize;
                if (nextBase > lastPage && nextBase < chunkEnd) {
                    void*     probeAddr = nullptr;
                    ULONG_PTR probeCnt  = 1U;
                    DWORD     probeGran = 0U;
                    if (::GetWriteWatch(0U, reinterpret_cast<PVOID>(nextBase), chunkEnd - nextBase,
                                        &probeAddr, &probeCnt, &probeGran) == 0 &&
                        probeCnt > 0U) {
                        overflow = true;
                        break;
                    }
                }
            }
        }
    }

    if (overflow && reset) {
        for (std::uint32_t d = 0U; d < g_watchedDenseCount; ++d) {
            const TrackedChunk& c = g_chunks[g_watchedDense[d]];
            ::ResetWriteWatch(reinterpret_cast<LPVOID>(c.base), c.size);
        }
    }

    ::ReleaseSRWLockShared(&g_chunkLock);
    return overflow ? 0xFFFFFFFFU : total;
}

std::uint32_t __fastcall Api_EnumExcludedRegions(MhwTasBootRegion* outRegions, std::uint32_t cap) noexcept {
    std::uint32_t count = 0U;
    ::AcquireSRWLockShared(&g_chunkLock);
    for (std::uint32_t i = 0U; i < g_chunkHighWater; ++i) {
        const TrackedChunk& c = g_chunks[i];
        if (!c.inUse || c.kind == kBootRegionSimChunk || c.kind == kInternalKindZombie) continue;
        if (outRegions && count < cap) {
            MhwTasBootRegion& r = outRegions[count];
            r.base     = c.base;
            r.size     = c.size;
            r.slotId   = c.slotId;
            r.kind     = c.kind;
            r.flags    = c.flags;
            r.reserved = 0U;
            FormatSlotTag(r.tag, c.slotId, c.regId);
        }
        ++count;
    }
    ::ReleaseSRWLockShared(&g_chunkLock);

    // Append live excluded singleton spans for Mechanism 4B Dangling-Pointer Scanner
    AppendLiveSingleton(outRegions, cap, count, addr::kRvaCD3DRenderInstance, addr::kSizeCD3DRender, "cD3DRender");
    AppendLiveSingleton(outRegions, cap, count, addr::kRvaSShaderInstance, addr::kSizeSShader, "sShader");
    const std::size_t mhRenderSz = g_sMhRenderSize.load(std::memory_order_acquire);
    AppendLiveSingleton(outRegions, cap, count, addr::kRvaSMhRenderInstance,
                        mhRenderSz ? mhRenderSz : addr::kFallbackSizeSMhRender, "sMhRender");
    AppendLiveSingleton(outRegions, cap, count, addr::kRvaSMhResourceInstance, addr::kSizeSMhResource, "sMhResource");
    const std::size_t mhNetSz = g_sMhNetworkSize.load(std::memory_order_acquire);
    AppendLiveSingleton(outRegions, cap, count, addr::kRvaSMhNetworkInstance,
                        mhNetSz ? mhNetSz : addr::kFallbackSizeSMhNetwork, "sMhNetwork");

    return count;
}

void FillSegregationStatus(MhwTasBootStatus& st) noexcept {
    st.isD3D12               = g_isD3D12.load(std::memory_order_acquire) ? 1U : 0U;
    st.segregationActive     = g_segregationActive.load(std::memory_order_acquire) ? 1U : 0U;
    st.chunkTableOverflow    = g_chunkTableOverflow.load(std::memory_order_acquire) ? 1U : 0U;
    st.slot21Id              = (g_slot21Alloc.load(std::memory_order_acquire) != nullptr) ? addr::kSlotSideArena : kInvalidSlot;
    st.slot21RegId           = g_slot21RegId.load(std::memory_order_acquire);
    st.slot22Id              = (g_slot22Alloc.load(std::memory_order_acquire) != nullptr) ? addr::kSlotAkSdk : kInvalidSlot;
    st.slot22RegId           = g_slot22RegId.load(std::memory_order_acquire);
    st.writeWatchOk          = g_writeWatchOk.load(std::memory_order_relaxed);
    st.writeWatchFail        = g_writeWatchFail.load(std::memory_order_relaxed);
    st.chunkGeneration       = g_chunkGeneration.load(std::memory_order_acquire);
    st.freeRedirects         = g_freeRedirects.load(std::memory_order_relaxed);
    st.akAllocsRedirected    = g_akAllocsRedirected.load(std::memory_order_relaxed);
    st.sideAllocsRedirected  = g_sideAllocsRedirected.load(std::memory_order_relaxed);
    st.trackedChunkCap       = kMaxTrackedChunks;
    st.captureSerial         = g_captureSerial.load(std::memory_order_acquire);

    ::AcquireSRWLockShared(&g_chunkLock);
    st.trackedChunkCount     = g_liveSimCount.load(std::memory_order_relaxed);
    st.excludedChunkCount    = g_excludedCount.load(std::memory_order_relaxed);
    st.zombieChunkCount      = g_zombieCount.load(std::memory_order_relaxed);
    st.quarantinedFreedCount = g_quarFreedCount.load(std::memory_order_relaxed);
    ::ReleaseSRWLockShared(&g_chunkLock);
}

// VEH-safe variant: O(1) lock-free atomic reads so a faulting thread holding `g_chunkLock`
// exclusive can never self-deadlock inside StartupCrashVeh.
void FillSegregationStatusTryLock(MhwTasBootStatus& st) noexcept {
    st.isD3D12               = g_isD3D12.load(std::memory_order_acquire) ? 1U : 0U;
    st.segregationActive     = g_segregationActive.load(std::memory_order_acquire) ? 1U : 0U;
    st.chunkTableOverflow    = g_chunkTableOverflow.load(std::memory_order_acquire) ? 1U : 0U;
    st.slot21Id              = (g_slot21Alloc.load(std::memory_order_acquire) != nullptr) ? addr::kSlotSideArena : kInvalidSlot;
    st.slot21RegId           = g_slot21RegId.load(std::memory_order_acquire);
    st.slot22Id              = (g_slot22Alloc.load(std::memory_order_acquire) != nullptr) ? addr::kSlotAkSdk : kInvalidSlot;
    st.slot22RegId           = g_slot22RegId.load(std::memory_order_acquire);
    st.writeWatchOk          = g_writeWatchOk.load(std::memory_order_relaxed);
    st.writeWatchFail        = g_writeWatchFail.load(std::memory_order_relaxed);
    st.chunkGeneration       = g_chunkGeneration.load(std::memory_order_acquire);
    st.freeRedirects         = g_freeRedirects.load(std::memory_order_relaxed);
    st.akAllocsRedirected    = g_akAllocsRedirected.load(std::memory_order_relaxed);
    st.sideAllocsRedirected  = g_sideAllocsRedirected.load(std::memory_order_relaxed);
    st.trackedChunkCap       = kMaxTrackedChunks;
    st.captureSerial         = g_captureSerial.load(std::memory_order_acquire);
    st.trackedChunkCount     = g_liveSimCount.load(std::memory_order_relaxed);
    st.excludedChunkCount    = g_excludedCount.load(std::memory_order_relaxed);
    st.zombieChunkCount      = g_zombieCount.load(std::memory_order_relaxed);
    st.quarantinedFreedCount = g_quarFreedCount.load(std::memory_order_relaxed);
}

bool IsD3D12Detected() noexcept {
    return g_isD3D12.load(std::memory_order_acquire);
}

bool IsSideArenaActive() noexcept {
    const std::uint64_t f = LoadTlsFlags();
    return GetSideArenaDepth(f) > 0U || GetForceSideArenaDepth(f) > 0U;
}

void EnterForceSideArena() noexcept {
    std::uint64_t f = LoadTlsFlags();
    const std::uint8_t d = GetForceSideArenaDepth(f);
    if (d < 255U) {
        f = (f & ~(0xFFULL << 8U)) | (static_cast<std::uint64_t>(d + 1U) << 8U);
        StoreTlsFlags(f);
    }
}

void LeaveForceSideArena() noexcept {
    std::uint64_t f = LoadTlsFlags();
    const std::uint8_t d = GetForceSideArenaDepth(f);
    if (d > 0U) {
        f = (f & ~(0xFFULL << 8U)) | (static_cast<std::uint64_t>(d - 1U) << 8U);
        StoreTlsFlags(f);
    }
}

bool IsForceSideArenaActive() noexcept {
    return GetForceSideArenaDepth(LoadTlsFlags()) > 0U;
}

bool IsAkSdkArenaActive() noexcept {
    return GetAkSdkArenaDepth(LoadTlsFlags()) > 0U;
}

void EnterResourceLoad() noexcept {
    std::uint64_t f = LoadTlsFlags();
    const std::uint8_t d = GetInResourceLoadDepth(f);
    if (d < 63U) {
        f = (f & ~(0x3FULL << 58U)) | (static_cast<std::uint64_t>(d + 1U) << 58U);
        StoreTlsFlags(f);
    }
}

void LeaveResourceLoad() noexcept {
    std::uint64_t f = LoadTlsFlags();
    const std::uint8_t d = GetInResourceLoadDepth(f);
    if (d > 0U) {
        f = (f & ~(0x3FULL << 58U)) | (static_cast<std::uint64_t>(d - 1U) << 58U);
        StoreTlsFlags(f);
    }
}

bool IsInResourceLoad() noexcept {
    return GetInResourceLoadDepth(LoadTlsFlags()) > 0U;
}

bool IsExcludedObjectSEH(const void* obj) noexcept {
    if (!obj || !g_exeBase) return false;
    const auto pAddr = reinterpret_cast<std::uintptr_t>(obj);
    if (pAddr < 0x10000ULL) return false;
    std::uint32_t regId = kInvalidSlot;
    EnterBootSehProbe();
    if (!probe::Try([&]() {
        const std::uint32_t hdrOff = *reinterpret_cast<const std::uint32_t*>(pAddr - 4U);
        if (hdrOff >= 0x10U && hdrOff <= 0x100000U && (hdrOff & 0xFU) == 0U) {
            const auto blockAddr = pAddr - static_cast<std::uintptr_t>(hdrOff);
            const auto chunkAddr = *reinterpret_cast<const std::uintptr_t*>(blockAddr + 0x08U);
            if (chunkAddr >= 0x10000ULL && (chunkAddr & 0xFFFULL) == 0U &&
                *reinterpret_cast<const std::uint16_t*>(chunkAddr) == addr::kMtChunkMagic) {
                regId = (*reinterpret_cast<const std::uint32_t*>(chunkAddr + 0x2CU)) >> 26U;
            }
        }
    })) {
        regId = kInvalidSlot;
    }
    LeaveBootSehProbe();
    if (regId >= 64U) return false;
    const std::uint64_t exclMask = g_excludedRegIdMask.load(std::memory_order_acquire);
    if ((exclMask & (1ULL << regId)) != 0ULL) return true;
    return IsExcludedSlotId(ResolveSlotForRegId(regId));
}

bool IsInQuarantineOp() noexcept {
    return ((LoadTlsFlags() >> 33U) & 1ULL) != 0ULL;
}

void SetInQuarantineOp(bool active) noexcept {
    std::uint64_t f = LoadTlsFlags();
    if (active) f |= (1ULL << 33U);
    else        f &= ~(1ULL << 33U);
    StoreTlsFlags(f);
}

void EnterBootSehProbe() noexcept {
    std::uint64_t f = LoadTlsFlags();
    const std::uint8_t d = GetSehProbeDepth(f);
    if (d < 255U) {
        f = (f & ~(0xFFULL << 42U)) | (static_cast<std::uint64_t>(d + 1U) << 42U);
        StoreTlsFlags(f);
    }
}

void LeaveBootSehProbe() noexcept {
    std::uint64_t f = LoadTlsFlags();
    const std::uint8_t d = GetSehProbeDepth(f);
    if (d > 0U) {
        f = (f & ~(0xFFULL << 42U)) | (static_cast<std::uint64_t>(d - 1U) << 42U);
        StoreTlsFlags(f);
    }
}

bool IsInBootSehProbe() noexcept {
    // BTD 移植：probe::Try 里（引擎那边的探测）出的访问违例也是预期内的
    return probe::Active() || GetSehProbeDepth(LoadTlsFlags()) > 0U;
}

void* GetTlsLastCResBirth() noexcept {
    if (g_tlsCResBirthSlot == TLS_OUT_OF_INDEXES) return nullptr;
    return ::TlsGetValue(g_tlsCResBirthSlot);
}

void SetTlsLastCResBirth(void* obj) noexcept {
    if (g_tlsCResBirthSlot == TLS_OUT_OF_INDEXES) return;
    ::TlsSetValue(g_tlsCResBirthSlot, obj);
}

void EmitBootDiag(int level, const char* msg) noexcept {
    if (!msg) return;
    ::AcquireSRWLockShared(&g_diagLock);
    const MhwTasBootDiagFn fn = g_diagFn;
    void* const ctx           = g_diagCtx;
    ::ReleaseSRWLockShared(&g_diagLock);
    if (fn) fn(level, msg, ctx);
}

void SetBootDiagCallback(MhwTasBootDiagFn fn, void* ctx) noexcept {
    ::AcquireSRWLockExclusive(&g_diagLock);
    g_diagFn  = fn;
    g_diagCtx = ctx;
    ::ReleaseSRWLockExclusive(&g_diagLock);
}

void RollbackVmChunksToEpoch(std::uint32_t targetFrame) noexcept {
    bool          anyChanged = false;
    std::uint32_t totalFreed = 0U;

    for (bool firstPass = true;; firstPass = false) {
        VmFreeEntry   toFree[256]{};
        std::uint32_t toFreeCnt        = 0U;
        bool          moreBirthsToFree = false;

        ::AcquireSRWLockExclusive(&g_chunkLock);
        if (firstPass) {
            // Advance capture serial on rollback so post-rewind chunks get a fresh serial strictly
            // greater than every surviving pre-rewind chunk.
            g_captureSerial.fetch_add(1ULL, std::memory_order_acq_rel);
        }
        for (std::uint32_t i = 0U; i < g_chunkHighWater; ++i) {
            TrackedChunk& c = g_chunks[i];
            if (!c.inUse || c.kind != kBootRegionSimChunk) continue;

            if (c.birthFrame != 0U && c.birthFrame > targetFrame) {
                if (IsSplCachedUnitSlot(c.slotId) && c.size <= kMaxZombieSlabBytes) {
                    // Retain post-target SPL-cached unit slabs (0x0C, 0x1C..0x20) in a bounded FIFO
                    // zombie pool so external SPL/.NET hooks that cached a unit pointer never fault
                    // on MEM_FREE (`#319`/`#321`). Conserve excluded sVmTotalBytes / sAllocatorStats!
                    if (c.accountingBytes > 0U) {
                        SubtractMtVmAccounting(c.accountingBytes, c.regId);
                    }
                    ZombifyChunkLocked(i);
                    anyChanged = true;
                } else {
                    // Transient non-unit slabs (e.g. Slot 0x05 Temp, Slot 0x1A Effect) are released
                    // immediately via VirtualFree(MEM_RELEASE), NEVER zombified!
                    if (toFreeCnt < 256U) {
                        if (c.accountingBytes > 0U) {
                            SubtractMtVmAccounting(c.accountingBytes, c.regId);
                            c.accountingBytes = 0U;
                        }
                        LogVmReleaseEvent(c, targetFrame, 1U);
                        toFree[toFreeCnt++] = VmFreeEntry{ c.base, c.size };
                        RemoveChunkLocked(i);
                        anyChanged = true;
                    } else {
                        moreBirthsToFree = true;
                    }
                }
            } else if (firstPass) {
                if (c.freeFrame != kInvalidFrame && c.freeFrame > targetFrame) {
                    // Revive pre-target chunk freed after targetFrame; restore MT VM accounting (S2)!
                    AdjustChunkStatsLocked(c, -1);
                    c.freeFrame = kInvalidFrame;
                    if (c.freeSubtractedBytes > 0U) {
                        AddMtVmAccounting(c.freeSubtractedBytes, c.regId);
                        c.accountingBytes    += c.freeSubtractedBytes;
                        c.freeSubtractedBytes = 0U;
                    }
                    AdjustChunkStatsLocked(c, +1);
                    SyncWatchedDenseLocked(i);
                    anyChanged = true;
                }
            }
        }
        if (firstPass && g_decommitCount > 0U) {
            std::uint32_t writeIdx = 0U;
            for (std::uint32_t i = 0U; i < g_decommitCount; ++i) {
                const DecommitRecord& r = g_decommits[i];
                if (r.chunkIdx >= g_chunkHighWater) continue;
                TrackedChunk& c = g_chunks[r.chunkIdx];
                if (!c.inUse || c.kind != kBootRegionSimChunk) continue;
                if (c.birthFrame != 0U && c.birthFrame > targetFrame) {
                    // Post-target birth chunk pending pass-2 VirtualFree: drop without crediting.
                    continue;
                }
                if (r.frame > targetFrame) {
                    AddMtVmAccounting(r.bytes, r.regId);
                    c.accountingBytes += r.bytes;
                    continue;
                }
                if (writeIdx != i) g_decommits[writeIdx] = r;
                ++writeIdx;
            }
            g_decommitCount = writeIdx;
        }
        TrimZombieVmChunksLocked(kMaxZombieSlabBytes, kMaxZombieSlabCount, targetFrame, 5U, toFree, toFreeCnt, 256U);
        ::ReleaseSRWLockExclusive(&g_chunkLock);

        for (std::uint32_t i = 0U; i < toFreeCnt; ++i) {
            ::VirtualFree(reinterpret_cast<LPVOID>(toFree[i].base), 0U, MEM_RELEASE);
        }
        totalFreed += toFreeCnt;
        if (!moreBirthsToFree && toFreeCnt < 256U) break;
    }

    if (anyChanged || totalFreed > 0U) {
        g_chunkGeneration.fetch_add(1U, std::memory_order_release);
    }
}

std::uint32_t EvictVmChunksBefore(std::uint32_t oldestFrame) noexcept {
    std::uint32_t totalFreed = 0U;
    bool          anyChanged = false;
    for (;;) {
        VmFreeEntry    toFree[1024]{};
        std::uint32_t  toFreeCnt = 0U;

        ::AcquireSRWLockExclusive(&g_chunkLock);
        for (std::uint32_t i = 0U; i < g_chunkHighWater; ++i) {
            TrackedChunk& c = g_chunks[i];
            if (!c.inUse || c.kind != kBootRegionSimChunk) continue;

            if (c.freeFrame != kInvalidFrame && c.freeFrame <= oldestFrame) {
                if (IsSplCachedUnitSlot(c.slotId) && c.size <= kMaxZombieSlabBytes) {
                    ZombifyChunkLocked(i);
                    anyChanged = true;
                } else if (toFreeCnt < 1024U) {
                    LogVmReleaseEvent(c, oldestFrame, 3U);
                    toFree[toFreeCnt++] = VmFreeEntry{ c.base, c.size };
                    RemoveChunkLocked(i);
                }
            } else {
                if (c.birthFrame != 0U && c.birthFrame <= oldestFrame) {
                    c.birthFrame = 0U;
                }
            }
        }
        if (g_decommitCount > 0U) {
            std::uint32_t writeIdx = 0U;
            for (std::uint32_t i = 0U; i < g_decommitCount; ++i) {
                const DecommitRecord& r = g_decommits[i];
                if (r.frame <= oldestFrame) continue;
                if (r.chunkIdx >= g_chunkHighWater || !g_chunks[r.chunkIdx].inUse ||
                    g_chunks[r.chunkIdx].kind != kBootRegionSimChunk) {
                    continue;
                }
                if (writeIdx != i) g_decommits[writeIdx] = r;
                ++writeIdx;
            }
            g_decommitCount = writeIdx;
        }
        TrimZombieVmChunksLocked(kMaxZombieSlabBytes, kMaxZombieSlabCount, oldestFrame, 5U, toFree, toFreeCnt, 1024U);
        ::ReleaseSRWLockExclusive(&g_chunkLock);

        for (std::uint32_t i = 0U; i < toFreeCnt; ++i) {
            ::VirtualFree(reinterpret_cast<LPVOID>(toFree[i].base), 0U, MEM_RELEASE);
        }
        totalFreed += toFreeCnt;
        if (toFreeCnt < 1024U) break;
    }
    if (anyChanged || totalFreed > 0U) {
        g_chunkGeneration.fetch_add(1U, std::memory_order_release);
    }
    return totalFreed;
}

void ClearAllQuarantinedVmChunks() noexcept {
    std::uint32_t totalFreed = 0U;
    bool          anyChanged = false;
    for (;;) {
        VmFreeEntry    toFree[1024]{};
        std::uint32_t  toFreeCnt = 0U;

        ::AcquireSRWLockExclusive(&g_chunkLock);
        for (std::uint32_t i = 0U; i < g_chunkHighWater; ++i) {
            TrackedChunk& c = g_chunks[i];
            if (!c.inUse || c.kind != kBootRegionSimChunk) continue;
            if (c.freeFrame != kInvalidFrame) {
                if (IsSplCachedUnitSlot(c.slotId) && c.size <= kMaxZombieSlabBytes) {
                    ZombifyChunkLocked(i);
                    anyChanged = true;
                } else if (toFreeCnt < 1024U) {
                    LogVmReleaseEvent(c, 0U, 4U);
                    toFree[toFreeCnt++] = VmFreeEntry{ c.base, c.size };
                    RemoveChunkLocked(i);
                }
            } else {
                c.birthFrame         = 0U;
                c.birthCaptureSerial = 0ULL;
            }
        }
        g_decommitCount = 0U;
        // Retain `kInternalKindZombie` unit slabs (Slot 0x0C, 0x1C..0x20) across mid-quest
        // ClearAll (RerunTo/Restart/Stop/Resume->Idle/LoadTape/RewindClear) so external
        // SPL/C# plugins caching raw unit pointers (e.g. WorldTuningTool uLight* in Slot 0x0C)
        // never fault on MEM_FREE before stage unload; strictly enforce the bounded FIFO cap
        // (256 MB / 1024 slabs <= 1.6% of g_chunks[65536] so zombies cannot starve overflow recovery).
        TrimZombieVmChunksLocked(kMaxZombieSlabBytes, kMaxZombieSlabCount, 0U, 5U, toFree, toFreeCnt, 1024U);
        if (toFreeCnt < 1024U) {
            g_chunkTableOverflow.store(false, std::memory_order_release);
        }
        ::ReleaseSRWLockExclusive(&g_chunkLock);

        for (std::uint32_t i = 0U; i < toFreeCnt; ++i) {
            ::VirtualFree(reinterpret_cast<LPVOID>(toFree[i].base), 0U, MEM_RELEASE);
        }
        totalFreed += toFreeCnt;
        if (toFreeCnt < 1024U) break;
    }
    if (anyChanged || totalFreed > 0U) {
        g_chunkGeneration.fetch_add(1U, std::memory_order_release);
    }
}

bool IsChunkTableOverflowed() noexcept {
    return g_chunkTableOverflow.load(std::memory_order_acquire);
}

int FormatAddrVmDiag(std::uintptr_t addr, char* outBuf, std::size_t outCap) noexcept {
    if (!outBuf || outCap == 0U) return 0;
    if (addr < 0x10000ULL || addr > 0x00007FFFFFFFFFFFULL) {
        return std::snprintf(outBuf, outCap, "non-user");
    }

    MEMORY_BASIC_INFORMATION mbi{};
    const bool vqOk = (::VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == sizeof(mbi));
    int pos = std::snprintf(
        outBuf, outCap, "vq[st=0x%lX prot=0x%lX base=0x%llX sz=0x%llX]",
        vqOk ? mbi.State : 0UL,
        vqOk ? mbi.Protect : 0UL,
        vqOk ? static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(mbi.AllocationBase)) : 0ULL,
        vqOk ? static_cast<unsigned long long>(mbi.RegionSize) : 0ULL);

    // Search live/quarantined g_chunks[] using non-blocking TryAcquireSRWLockShared
    bool foundLive = false;
    if (::TryAcquireSRWLockShared(&g_chunkLock)) {
        for (std::uint32_t i = 0U; i < g_chunkHighWater; ++i) {
            const TrackedChunk& c = g_chunks[i];
            if (!c.inUse) continue;
            if (addr >= c.base && addr < c.base + c.size) {
                foundLive = true;
                if (pos > 0 && static_cast<std::size_t>(pos) < outCap) {
                    pos += std::snprintf(
                        outBuf + pos, outCap - static_cast<std::size_t>(pos),
                        " live[base=0x%llX sz=0x%llX slot=0x%X reg=%u kind=%u flg=0x%X bF=%u fF=%u bSer=%llu]",
                        static_cast<unsigned long long>(c.base),
                        static_cast<unsigned long long>(c.size),
                        c.slotId, c.regId, c.kind, c.flags, c.birthFrame, c.freeFrame,
                        static_cast<unsigned long long>(c.birthCaptureSerial));
                }
                break;
            }
        }
        ::ReleaseSRWLockShared(&g_chunkLock);
    }

    if (!foundLive) {
        // Scan release ring backwards from most recent entry
        const std::uint32_t head = g_vmReleaseLogIdx.load(std::memory_order_acquire);
        const std::uint32_t lim  = (head < kVmReleaseLogCap) ? head : kVmReleaseLogCap;
        for (std::uint32_t k = 0U; k < lim; ++k) {
            const VmReleaseEvent& e = g_vmReleaseLog[(head - 1U - k) & (kVmReleaseLogCap - 1U)];
            if (e.base != 0U && addr >= e.base && addr < e.base + e.size) {
                if (pos > 0 && static_cast<std::size_t>(pos) < outCap) {
                    pos += std::snprintf(
                        outBuf + pos, outCap - static_cast<std::size_t>(pos),
                        " FREED[base=0x%llX sz=0x%llX slot=0x%X reg=%u kind=%u bF=%u fF=%u tgtF=%u rsn=%u]",
                        static_cast<unsigned long long>(e.base),
                        static_cast<unsigned long long>(e.size),
                        e.slotId, e.regId, e.kind, e.birthFrame, e.freeFrame, e.targetFrame, e.reason);
                }
                break;
            }
        }
    }
    return pos;
}

std::uint32_t TakeBadFrees(BadFreeRecord* out, std::uint32_t cap, std::uint64_t* ioSeen, std::uint64_t* outTotal) noexcept {
    const std::uint64_t total = g_badFreeSeq.load(std::memory_order_acquire);
    if (outTotal) *outTotal = total;
    if (!ioSeen) return 0U;
    std::uint64_t i = *ioSeen;
    if (total > i + 16U) i = total - 16U;
    std::uint32_t n = 0U;
    for (; i < total && n < cap; ++i) {
        const BadFreeSlot& s = g_badFreeRing[i % 16U];
        if (s.seq.load(std::memory_order_acquire) != i + 1U) continue;  // 还没写完或已被覆盖
        if (out) out[n] = s.rec;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (s.seq.load(std::memory_order_relaxed) == i + 1U) ++n;
    }
    *ioSeen = i;
    return n;
}

} // namespace tas_boot
