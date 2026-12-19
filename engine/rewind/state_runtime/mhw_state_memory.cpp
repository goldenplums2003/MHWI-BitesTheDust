#include "safe_probe.h"
#include "mhw_state_memory.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstring>

namespace mhw_state {
namespace {

constexpr std::size_t kMaxSpanBytes = 256ULL * 1024ULL * 1024ULL;

thread_local std::uint32_t t_localSehProbeDepth = 0U;

} // namespace

void EnterLocalSehProbe() noexcept {
    ++t_localSehProbeDepth;
}

void LeaveLocalSehProbe() noexcept {
    if (t_localSehProbeDepth > 0U) {
        --t_localSehProbeDepth;
    }
}

bool IsInLocalSehProbe() noexcept {
    return t_localSehProbeDepth > 0U;
}

bool IsDataBssRvaExcluded(std::uint32_t rva, bool includeWwiseGameObjArr) noexcept {
    for (const auto& r : kDataBssExclusions) {
        if (includeWwiseGameObjArr && r.skipWhenSegregated) continue;
        if (rva >= r.startRva && rva < r.endRva) return true;
    }
    return false;
}

void BuildDataBssRuns(bool includeWwiseGameObjArr, std::vector<ByteRun>& outRuns) noexcept {
    outRuns.clear();
    try {
        struct Range { std::uint32_t s; std::uint32_t e; };
        std::vector<Range> excl;
        excl.reserve(sizeof(kDataBssExclusions) / sizeof(kDataBssExclusions[0]));
        for (const auto& r : kDataBssExclusions) {
            if (includeWwiseGameObjArr && r.skipWhenSegregated) continue;
            if (r.endRva <= kRvaDataBssStart || r.startRva >= kRvaDataBssEnd) continue;
            const std::uint32_t s = (r.startRva > kRvaDataBssStart) ? r.startRva : kRvaDataBssStart;
            const std::uint32_t e = (r.endRva   < kRvaDataBssEnd)   ? r.endRva   : kRvaDataBssEnd;
            if (e > s) excl.push_back(Range{ s, e });
        }
        std::sort(excl.begin(), excl.end(), [](const Range& a, const Range& b) { return a.s < b.s; });

        std::uint32_t cur = kRvaDataBssStart;
        for (const auto& r : excl) {
            if (r.s > cur) {
                outRuns.push_back(ByteRun{
                    static_cast<std::size_t>(cur - kRvaDataBssStart),
                    static_cast<std::size_t>(r.s - cur)
                });
            }
            if (r.e > cur) cur = r.e;
        }
        if (cur < kRvaDataBssEnd) {
            outRuns.push_back(ByteRun{
                static_cast<std::size_t>(cur - kRvaDataBssStart),
                static_cast<std::size_t>(kRvaDataBssEnd - cur)
            });
        }
    } catch (...) {
        outRuns.clear();
    }
}

std::size_t ComputePackedRunSize(const ByteRun* runs, std::size_t count) noexcept {
    std::size_t total = 0U;
    if (!runs) return 0U;
    for (std::size_t i = 0U; i < count; ++i) {
        total += runs[i].length;
    }
    return total;
}

bool IsSpanCommittedAccessible(std::uintptr_t base, std::size_t bytes, bool requireWrite) noexcept {
    if (!IsValidUnalignedUserAddr(base) || bytes == 0U || bytes > kMaxSpanBytes) return false;
    std::uintptr_t cur = base;
    const std::uintptr_t end = base + bytes;
    if (end <= cur) return false;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (::VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0U || mbi.RegionSize == 0U) {
            return false;
        }
        if (mbi.State != MEM_COMMIT) return false;
        const DWORD prot = mbi.Protect & 0xFFU;
        if (prot == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD) != 0U) return false;
        if (requireWrite &&
            prot != PAGE_READWRITE && prot != PAGE_WRITECOPY &&
            prot != PAGE_EXECUTE_READWRITE && prot != PAGE_EXECUTE_WRITECOPY) {
            return false;
        }
        const auto regEnd = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (regEnd <= cur) return false;
        cur = regEnd;
    }
    return true;
}

bool SafeMemcpySEH(void* dst, const void* src, std::size_t bytes) noexcept {
    if (!dst || !src || bytes == 0U) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        std::memcpy(dst, src, bytes);
        ok = true;
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool SafeReadSpanSEH(void* dst, std::uintptr_t srcAddr, std::size_t bytes) noexcept {
    if (!dst || !IsValidUnalignedUserAddr(srcAddr) || bytes == 0U || bytes > kMaxSpanBytes) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        std::memcpy(dst, reinterpret_cast<const void*>(srcAddr), bytes);
        ok = true;
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool SafeWriteSpanSEH(std::uintptr_t dstAddr, const void* src, std::size_t bytes) noexcept {
    if (!src || !IsValidUnalignedUserAddr(dstAddr) || bytes == 0U || bytes > kMaxSpanBytes) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        std::memcpy(reinterpret_cast<void*>(dstAddr), src, bytes);
        ok = true;
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool TryReadPtrSEH(std::uintptr_t addr, std::uintptr_t& out) noexcept {
    out = 0U;
    if (!IsValidUserPtr(addr)) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        out = *reinterpret_cast<const volatile std::uintptr_t*>(addr);
        ok = true;
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool TryReadU64SEH(std::uintptr_t addr, std::uint64_t& out) noexcept {
    out = 0ULL;
    if (!IsValidUserPtr(addr)) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        out = *reinterpret_cast<const volatile std::uint64_t*>(addr);
        ok = true;
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool TryReadU32SEH(std::uintptr_t addr, std::uint32_t& out) noexcept {
    out = 0U;
    if (!IsValidUserPtr(addr & ~7ULL)) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        out = *reinterpret_cast<const volatile std::uint32_t*>(addr);
        ok = true;
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool TryReadU8SEH(std::uintptr_t addr, std::uint8_t& out) noexcept {
    out = 0U;
    if (!IsValidUserPtr(addr & ~7ULL)) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        out = *reinterpret_cast<const volatile std::uint8_t*>(addr);
        ok = true;
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool TryReadF32SEH(std::uintptr_t addr, float& out) noexcept {
    out = 0.0f;
    if (!IsValidUserPtr(addr & ~7ULL)) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        out = *reinterpret_cast<const volatile float*>(addr);
        ok = true;
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool TryWriteU8SEH(std::uintptr_t addr, std::uint8_t val) noexcept {
    if (!IsValidUserPtr(addr & ~7ULL)) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        *reinterpret_cast<volatile std::uint8_t*>(addr) = val;
        ok = true;
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool TryWriteU32SEH(std::uintptr_t addr, std::uint32_t val) noexcept {
    if (!IsValidUserPtr(addr & ~7ULL)) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        *reinterpret_cast<volatile std::uint32_t*>(addr) = val;
        ok = true;
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool TryWriteU64SEH(std::uintptr_t addr, std::uint64_t val) noexcept {
    if (!IsValidUserPtr(addr)) return false;
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        *reinterpret_cast<volatile std::uint64_t*>(addr) = val;
        ok = true;
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool TryReadChunkHeaderSEH(std::uintptr_t  cur,
                           std::uint16_t&  outMagic,
                           std::uint32_t&  outSzFld,
                           std::uintptr_t& outNext) noexcept {
    bool ok = false;
    EnterLocalSehProbe();
    if (!probe::Try([&]() {
        outMagic = *reinterpret_cast<const volatile std::uint16_t*>(cur);
        outSzFld = *reinterpret_cast<const volatile std::uint32_t*>(cur + kOffChunkSizeField);
        outNext  = *reinterpret_cast<const volatile std::uintptr_t*>(cur + kOffChunkNext);
        ok = true;
    })) {
        ok = false;
    }
    LeaveLocalSehProbe();
    return ok;
}

bool PackLiveDataBssRunsSEH(std::uintptr_t base,
                            const ByteRun* runs,
                            std::size_t    count,
                            std::uint8_t*  dst,
                            std::size_t    dstSize) noexcept {
    if (!IsValidUnalignedUserAddr(base) || !runs || count == 0U || !dst) return false;
    std::size_t off = 0U;
    for (std::size_t i = 0U; i < count; ++i) {
        if (runs[i].length == 0U) continue;
        if (off + runs[i].length > dstSize) return false;
        if (!SafeReadSpanSEH(dst + off, base + runs[i].offset, runs[i].length)) return false;
        off += runs[i].length;
    }
    return (off == dstSize);
}

bool UnpackMirrorDataBssRunsSEH(std::uintptr_t      base,
                                const ByteRun*      runs,
                                std::size_t         count,
                                const std::uint8_t* src,
                                std::size_t         srcSize) noexcept {
    if (!IsValidUnalignedUserAddr(base) || !runs || count == 0U || !src) return false;
    std::size_t off = 0U;
    for (std::size_t i = 0U; i < count; ++i) {
        if (runs[i].length == 0U) continue;
        if (off + runs[i].length > srcSize) return false;
        if (!SafeWriteSpanSEH(base + runs[i].offset, src + off, runs[i].length)) return false;
        off += runs[i].length;
    }
    return (off == srcSize);
}

bool CollectLiveChunksAndHeaders(std::uintptr_t              exeBase,
                                 const MhwTasBootApi*        bootApi,
                                 bool                        segregationActive,
                                 ChunkCollectScratch&        scratch,
                                 std::vector<LiveChunkDesc>& outChunks,
                                 std::vector<ArenaHeader>&   outHeaders) noexcept {
    outChunks.clear();
    outHeaders.clear();
    if (!exeBase) return false;

    try {
        // 1. Collect watched regions from mhw_tas_boot.dll (primary source of truth for MEM_WRITE_WATCH!)
        //    Pillar A (S1): Dynamically size buffer (NO 8192U silent drop cap!).
        auto& bootRegs = scratch.bootRegs;
        bootRegs.clear();
        if (bootApi && bootApi->EnumWatchedRegions) {
            EnumBootRegionsDynamic(bootApi->EnumWatchedRegions, bootRegs);
            std::sort(bootRegs.begin(), bootRegs.end(),
                      [](const MhwTasBootRegion& a, const MhwTasBootRegion& b) noexcept {
                          return a.base < b.base;
                      });
        }

        auto isWriteWatched = [&](std::uintptr_t base) noexcept -> bool {
            auto it = std::lower_bound(bootRegs.begin(), bootRegs.end(), base,
                                       [](const MhwTasBootRegion& r, std::uintptr_t val) noexcept {
                                           return r.base < val;
                                       });
            return (it != bootRegs.end() && it->base == base && (it->flags & kBootRegionFlagWriteWatch) != 0U);
        };

        // 2. Collect excluded allocator pointers from sAllocatorTable[0..0x22] so private-allocator
        //    walk over sAllAllocators[0..63] never touches excluded arenas (Slot 0x04/0x0E..0x12/0x18/0x21/0x22).
        const std::uintptr_t wantVft = exeBase + kRvaScalableAllocVft;
        const auto* tbl    = reinterpret_cast<const volatile std::uintptr_t*>(exeBase + kRvaAllocatorTable);
        const auto* allTbl = reinterpret_cast<const volatile std::uintptr_t*>(exeBase + kRvaAllAllocTable);

        auto& excludedAllocs = scratch.excludedAllocs;
        excludedAllocs.clear();
        if (excludedAllocs.capacity() < 16U) excludedAllocs.reserve(16U);
        for (std::uint32_t slot = 0U; slot <= 0x22U; ++slot) {
            if (!IsExcludedArenaSlot(slot, segregationActive)) continue;
            std::uintptr_t alloc = 0U;
            if (TryReadPtrSEH(reinterpret_cast<std::uintptr_t>(&tbl[slot]), alloc) && IsValidUserPtr(alloc)) {
                excludedAllocs.push_back(alloc);
            }
        }
        auto isExcludedAllocPtr = [&](std::uintptr_t alloc) noexcept -> bool {
            for (std::uintptr_t ex : excludedAllocs) {
                if (ex == alloc) return true;
            }
            return false;
        };

        auto& seenAllocs = scratch.seenAllocs;
        seenAllocs.clear();
        if (seenAllocs.capacity() < 64U) seenAllocs.reserve(64U);
        auto& seenChunkBases = scratch.seenChunkBases;
        seenChunkBases.clear();
        if (seenChunkBases.capacity() < bootRegs.size() + 256U) seenChunkBases.reserve(bootRegs.size() + 256U);
        if (outChunks.capacity() < bootRegs.size() + 256U) outChunks.reserve(bootRegs.size() + 256U);

        auto alreadySeenAlloc = [&](std::uintptr_t alloc) noexcept -> bool {
            for (std::uintptr_t a : seenAllocs) {
                if (a == alloc) return true;
            }
            return false;
        };

        auto walkSimAlloc = [&](std::uint32_t slotLabel, std::uintptr_t alloc) {
            if (!IsValidUserPtr(alloc) || isExcludedAllocPtr(alloc) || alreadySeenAlloc(alloc)) return;
            std::uintptr_t vft = 0U;
            if (!TryReadPtrSEH(alloc, vft)) return;
            const std::uint32_t hdrSz = GetSimAllocatorHeaderSize(exeBase, vft);
            if (hdrSz == 0U || hdrSz > kAllocHeaderSize) return;
            seenAllocs.push_back(alloc);

            ArenaHeader hdr{};
            hdr.slot       = slotLabel;
            hdr.headerSize = hdrSz;
            hdr.allocPtr   = alloc;
            if (SafeMemcpySEH(hdr.header, reinterpret_cast<const void*>(alloc), hdrSz)) {
                outHeaders.push_back(hdr);
            }

            // Only MtScalableAllocator owns a 0xCEED chunk linked list at +0xB0;
            // MtHeapAllocator/MtPhysicalHeapAllocator/MtBlockAllocator backing pools are unioned via bootRegs below.
            if (vft != wantVft) return;

            std::uintptr_t cur = 0U;
            if (!TryReadPtrSEH(alloc + kOffAllocChunkHead, cur)) return;
            for (std::size_t step = 0U; step < 4096U && IsValidUserPtr(cur); ++step) {
                std::uint16_t magic = 0U;
                std::uint32_t szFld = 0U;
                std::uintptr_t next = 0U;
                if (!TryReadChunkHeaderSEH(cur, magic, szFld, next)) break;
                if (magic != kChunkMagic) break;
                const std::size_t cBytes = static_cast<std::size_t>((szFld >> 1U) << 4U);
                if (cBytes < kPageSize || cBytes > kMaxSpanBytes) break;
                seenChunkBases.push_back(cur);
                outChunks.push_back(LiveChunkDesc{ slotLabel, cur, cBytes, isWriteWatched(cur) });
                if (next == cur) break;
                cur = next;
            }
        };

        // 2a. Walk every non-excluded allocator in sAllocatorTable[0..0x20]
        for (std::uint32_t slot = 0U; slot < 0x21U; ++slot) {
            if (IsExcludedArenaSlot(slot, segregationActive)) continue;
            std::uintptr_t alloc = 0U;
            if (TryReadPtrSEH(reinterpret_cast<std::uintptr_t>(&tbl[slot]), alloc)) {
                walkSimAlloc(slot, alloc);
            }
        }
        // 2b. Walk any private non-excluded allocator in sAllAllocators[0..63]
        for (std::uint32_t regId = 0U; regId < 64U; ++regId) {
            std::uintptr_t alloc = 0U;
            if (TryReadPtrSEH(reinterpret_cast<std::uintptr_t>(&allTbl[regId]), alloc)) {
                walkSimAlloc(0x40U + regId, alloc);
            }
        }
        // 2c. Belt-and-suspenders: explicitly snapshot nEffect's MtHeapAllocator* at exe+0x051D21F0
        {
            std::uintptr_t nEffHeap = 0U;
            if (TryReadPtrSEH(exeBase + kRvaNEffectHeapAllocPtr, nEffHeap)) {
                walkSimAlloc(0x80U, nEffHeap);
            }
        }

        // Deduplicate allocator-walked chunks in O(N log N) before unioning bootRegs!
        std::sort(seenChunkBases.begin(), seenChunkBases.end());
        if (outChunks.size() > 1U) {
            std::sort(outChunks.begin(), outChunks.end(),
                      [](const LiveChunkDesc& a, const LiveChunkDesc& b) noexcept {
                          return a.liveBase < b.liveBase;
                      });
            outChunks.erase(
                std::unique(outChunks.begin(), outChunks.end(),
                            [](const LiveChunkDesc& a, const LiveChunkDesc& b) noexcept {
                                return a.liveBase == b.liveBase;
                            }),
                outChunks.end());
        }

        // 3. Union live non-0xCEED direct MT_VirtualAlloc sim chunks reported by mhw_tas_boot.dll
        for (const auto& r : bootRegs) {
            if (r.kind != kBootRegionSimChunk) continue;
            if (!IsValidUserPtr(r.base) || r.size < kPageSize || r.size > kMaxSpanBytes) continue;
            // S8: Do NOT permanently skip chunks with pre-arm `kBootRegionFlagDecommit` (or unset
            // committed flag) if the OS reports the full span is currently committed & readable!
            if ((r.flags & kBootRegionFlagCommitted) == 0U || (r.flags & kBootRegionFlagDecommit) != 0U) {
                if (!IsSpanCommittedAccessible(r.base, r.size, /*requireWrite=*/false)) continue;
            }
            // S8: Safely filter excluded arena slots (both known `slotId < kMaxArenaSlots` AND
            // unbackfilled early-boot `slotId >= 0x40U` via 0xCEED header owner regId probe).
            if (r.slotId < kMaxArenaSlots && IsExcludedArenaSlot(r.slotId, segregationActive)) continue;
            if (r.slotId >= 0x40U) {
                std::uint16_t hdrMagic = 0U;
                std::uint32_t hdrSzFld = 0U;
                std::uintptr_t hdrNext = 0U;
                if (TryReadChunkHeaderSEH(r.base, hdrMagic, hdrSzFld, hdrNext) && hdrMagic == kChunkMagic) {
                    std::uint32_t regWord = 0U;
                    if (TryReadU32SEH(r.base + 0x2CU, regWord)) {
                        const std::uint32_t regId = regWord >> 26U;
                        std::uintptr_t ownerAlloc = 0U;
                        if (regId < 64U &&
                            TryReadPtrSEH(reinterpret_cast<std::uintptr_t>(&allTbl[regId]), ownerAlloc) &&
                            isExcludedAllocPtr(ownerAlloc)) {
                            continue;
                        }
                    }
                }
            }
            if (std::binary_search(seenChunkBases.begin(), seenChunkBases.end(), r.base)) continue;
            const std::uint32_t slotLabel = (r.slotId < 0x40U) ? r.slotId : 0xFFU;
            outChunks.push_back(LiveChunkDesc{
                slotLabel, r.base, r.size, (r.flags & kBootRegionFlagWriteWatch) != 0U
            });
        }
        return !outChunks.empty();
    } catch (...) {
        return false;
    }
}

bool PreflightValidateArenaHeaders(const std::vector<ArenaHeader>& headers,
                                   PreflightFailure&               outFail) noexcept {
    for (const auto& hdr : headers) {
        const std::size_t cpSz = (hdr.headerSize > 0U && hdr.headerSize <= kAllocHeaderSize)
                                     ? static_cast<std::size_t>(hdr.headerSize)
                                     : kAllocHeaderSize;
        if (!IsValidUserPtr(hdr.allocPtr) ||
            !IsSpanCommittedAccessible(hdr.allocPtr, cpSz, /*requireWrite=*/true)) {
            outFail.kind  = "arena_header";
            outFail.slot  = hdr.slot;
            outFail.base  = hdr.allocPtr;
            outFail.bytes = cpSz;
            return false;
        }
    }
    return true;
}

bool RestoreArenaHeadersSEH(const std::vector<ArenaHeader>& headers,
                            std::uint32_t*                  outFailedSlot,
                            std::uintptr_t*                 outFailedPtr,
                            std::size_t*                    outFailedSize) noexcept {
    for (const auto& hdr : headers) {
        const std::size_t cpSz = (hdr.headerSize > 0U && hdr.headerSize <= kAllocHeaderSize)
                                     ? static_cast<std::size_t>(hdr.headerSize)
                                     : kAllocHeaderSize;
        if (!IsValidUserPtr(hdr.allocPtr) ||
            !SafeMemcpySEH(reinterpret_cast<void*>(hdr.allocPtr), hdr.header, cpSz)) {
            if (outFailedSlot) *outFailedSlot = hdr.slot;
            if (outFailedPtr)  *outFailedPtr  = hdr.allocPtr;
            if (outFailedSize) *outFailedSize = cpSz;
            return false;
        }
    }
    return true;
}

} // namespace mhw_state
