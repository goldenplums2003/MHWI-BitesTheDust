#pragma once
// ============================================================================
//  MHW:I 15.23 Engine State Runtime — SEH Memory Primitives & Arena Enumeration
//  - Zero `<windows.h>`, zero `<d3d11.h>`, zero TAS/MIRA dependencies.
// ============================================================================
#include "mhw_state_addr.h"
#include "mhw_state_types.h"
#include "mhw_tas_boot_api.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mhw_state {

// Thread-local guard for intentional `__try/__except` SEH probes (single TLS owner in mhw_state_memory.cpp)
void EnterLocalSehProbe() noexcept;
void LeaveLocalSehProbe() noexcept;
bool IsInLocalSehProbe() noexcept;

struct ScopedLocalSehProbe {
    ScopedLocalSehProbe() noexcept { EnterLocalSehProbe(); }
    ~ScopedLocalSehProbe() noexcept { LeaveLocalSehProbe(); }
    ScopedLocalSehProbe(const ScopedLocalSehProbe&)            = delete;
    ScopedLocalSehProbe& operator=(const ScopedLocalSehProbe&) = delete;
};

inline bool IsValidUserPtr(std::uintptr_t p) noexcept {
    return p >= 0x100000ULL && p <= 0x00007FFFFFFF0000ULL && (p & 0x7ULL) == 0ULL;
}

inline bool IsValidUnalignedUserAddr(std::uintptr_t p) noexcept {
    return p >= 0x10000ULL && p <= 0x00007FFFFFFF0000ULL;
}

inline bool IsExcludedArenaSlot(std::uint32_t slot, bool segregationActive) noexcept {
    // Always exclude RO asset arenas (0x04/0x0E/0x0F/0x10/0x11), GPU DrawResource (0x12),
    // Network_P4 (0x18), TLS Side-Arena (0x21), and AK SDK Pools (0x22).
    if (slot == 0x04U || slot == 0x0EU || slot == 0x0FU || slot == 0x10U || slot == 0x11U ||
        slot == 0x12U || slot == 0x18U || slot == 0x21U || slot == 0x22U) {
        return true;
    }
    // With Slot 0x22 AK SDK split active, Slot 0x14 (WWISE_P4) IS INCLUDED atomically!
    if (slot == 0x14U && !segregationActive) {
        return true;
    }
    return false;
}

inline std::uint32_t GetSimAllocatorHeaderSize(std::uintptr_t exeBase, std::uintptr_t vft) noexcept {
    if (exeBase == 0U) return 0U;
    if (vft == exeBase + kRvaScalableAllocVft) return static_cast<std::uint32_t>(kAllocHeaderSize); // 0x658
    if (vft == exeBase + kRvaHeapAllocVft)     return 0x00D8U; // MtHeapAllocator (nEffect pool @ 0x1426244E0)
    if (vft == exeBase + kRvaPhysHeapAllocVft) return 0x00F0U; // MtPhysicalHeapAllocator
    if (vft == exeBase + kRvaBlockAllocVft)    return 0x00C0U; // MtBlockAllocator
    return 0U; // Excludes MtVramPhysicalHeapAllocator (GPU VRAM), MtDefaultAllocator, etc.
}

bool IsDataBssRvaExcluded(std::uint32_t rva, bool includeWwiseGameObjArr) noexcept;
void BuildDataBssRuns(bool includeWwiseGameObjArr, std::vector<ByteRun>& outRuns) noexcept;
std::size_t ComputePackedRunSize(const ByteRun* runs, std::size_t count) noexcept;

bool IsSpanCommittedAccessible(std::uintptr_t base, std::size_t bytes, bool requireWrite) noexcept;

template <typename EnumFn>
inline void EnumBootRegionsDynamic(EnumFn fn, std::vector<MhwTasBootRegion>& out) noexcept {
    out.clear();
    if (!fn) return;
    try {
        constexpr std::uint32_t kMaxDynamicRegions = 262144U;
        for (int attempt = 0; attempt < 3; ++attempt) {
            const std::uint32_t total = fn(nullptr, 0U);
            if (total == 0U) {
                out.clear();
                return;
            }
            const std::uint32_t cap = (total < kMaxDynamicRegions) ? total : kMaxDynamicRegions;
            out.resize(cap);
            const std::uint32_t got = fn(out.data(), cap);
            if (got <= cap) {
                out.resize(got);
                return;
            }
        }
        const std::uint32_t cap = static_cast<std::uint32_t>(out.size());
        if (cap > 0U) {
            const std::uint32_t got = fn(out.data(), cap);
            out.resize((got < cap) ? got : cap);
        }
    } catch (...) {
        out.clear();
    }
}

// SEH memory access primitives
bool SafeMemcpySEH(void* dst, const void* src, std::size_t bytes) noexcept;
bool SafeReadSpanSEH(void* dst, std::uintptr_t srcAddr, std::size_t bytes) noexcept;
bool SafeWriteSpanSEH(std::uintptr_t dstAddr, const void* src, std::size_t bytes) noexcept;
bool TryReadPtrSEH(std::uintptr_t addr, std::uintptr_t& out) noexcept;
bool TryReadU64SEH(std::uintptr_t addr, std::uint64_t& out) noexcept;
bool TryReadU32SEH(std::uintptr_t addr, std::uint32_t& out) noexcept;
bool TryReadU8SEH(std::uintptr_t addr, std::uint8_t& out) noexcept;
bool TryReadF32SEH(std::uintptr_t addr, float& out) noexcept;
bool TryWriteU8SEH(std::uintptr_t addr, std::uint8_t val) noexcept;
bool TryWriteU32SEH(std::uintptr_t addr, std::uint32_t val) noexcept;
bool TryWriteU64SEH(std::uintptr_t addr, std::uint64_t val) noexcept;
bool TryReadChunkHeaderSEH(std::uintptr_t  cur,
                           std::uint16_t&  outMagic,
                           std::uint32_t&  outSzFld,
                           std::uintptr_t& outNext) noexcept;

bool PackLiveDataBssRunsSEH(std::uintptr_t base,
                            const ByteRun* runs,
                            std::size_t    count,
                            std::uint8_t*  dst,
                            std::size_t    dstSize) noexcept;
bool UnpackMirrorDataBssRunsSEH(std::uintptr_t      base,
                                const ByteRun*      runs,
                                std::size_t         count,
                                const std::uint8_t* src,
                                std::size_t         srcSize) noexcept;

struct ChunkCollectScratch {
    std::vector<MhwTasBootRegion> bootRegs;
    std::vector<std::uintptr_t>   excludedAllocs;
    std::vector<std::uintptr_t>   seenAllocs;
    std::vector<std::uintptr_t>   seenChunkBases;
};

bool CollectLiveChunksAndHeaders(std::uintptr_t              exeBase,
                                 const MhwTasBootApi*        bootApi,
                                 bool                        segregationActive,
                                 ChunkCollectScratch&        scratch,
                                 std::vector<LiveChunkDesc>& outChunks,
                                 std::vector<ArenaHeader>&   outHeaders) noexcept;

bool PreflightValidateArenaHeaders(const std::vector<ArenaHeader>& headers,
                                   PreflightFailure&               outFail) noexcept;

bool RestoreArenaHeadersSEH(const std::vector<ArenaHeader>& headers,
                            std::uint32_t*                  outFailedSlot = nullptr,
                            std::uintptr_t*                 outFailedPtr  = nullptr,
                            std::size_t*                    outFailedSize = nullptr) noexcept;

} // namespace mhw_state
